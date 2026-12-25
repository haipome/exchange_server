/*
 * The queries. Every one is of one user, on an index that begins with the
 * user and ends with the id of the rows, read from the newest on: a page
 * costs the same however deep it is. The index is named, as it is known
 * here which one fits.
 *
 * A range of time is a range of ids, as ids grow with time: id_by_minute has
 * an id of each minute (historywriter). Ids that are given at once by several
 * threads of the engine can be out of the order of time by some milliseconds.
 * So the bounds are ids of a whole minute or more before the range, and after
 * it, and the time of the rows is compared as well.
 */

# include <inttypes.h>
# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "hr_query.h"

# define MINUTE     UINT64_C(60000000)    /* in microseconds */

/* what the text of a column is in the reply */
typedef enum column_kind {
    COLUMN_NUMBER,                  /* an integer, as it is */
    COLUMN_DEC,                     /* a string, without the zeros at its end */
    COLUMN_TIME,                    /* microseconds, as seconds with decimals */
    COLUMN_STRING,
    COLUMN_JSON,                    /* as it is, null if empty */
} column_kind;

typedef struct column_t {
    const char  *column;            /* in the table */
    const char  *name;              /* in the reply */
    column_kind  kind;
} column_t;

/* a table; the first column is the id of its rows */
typedef struct table_t {
    const char     *name;
    const char     *time;           /* the column of the time its ids were given */
    int             minute_kind;    /* id_by_minute.kind */
    const column_t *columns;
    uint32_t        column_count;
} table_t;

static const column_t order_columns[] = {
    { "order_id",     "id",           COLUMN_NUMBER },
    { "market_id",    "market_id",    COLUMN_NUMBER },
    { "type",         "type",         COLUMN_NUMBER },
    { "side",         "side",         COLUMN_NUMBER },
    { "finish",       "finish",       COLUMN_NUMBER },
    { "create_time",  "ctime",        COLUMN_TIME },
    { "finish_time",  "mtime",        COLUMN_TIME },
    { "price",        "price",        COLUMN_DEC },
    { "amount",       "amount",       COLUMN_DEC },
    { "filled_stock", "filled_stock", COLUMN_DEC },
    { "filled_money", "filled_money", COLUMN_DEC },
    { "money_fee",    "money_fee",    COLUMN_DEC },
    { "stock_fee",    "stock_fee",    COLUMN_DEC },
    { "source",       "source",       COLUMN_STRING },
};

/* not the other user and order: they are not this user's to know */
static const column_t trade_columns[] = {
    { "trade_id",     "id",           COLUMN_NUMBER },
    { "time",         "time",         COLUMN_TIME },
    { "market_id",    "market_id",    COLUMN_NUMBER },
    { "side",         "side",         COLUMN_NUMBER },
    { "role",         "role",         COLUMN_NUMBER },
    { "order_id",     "order_id",     COLUMN_NUMBER },
    { "price",        "price",        COLUMN_DEC },
    { "amount",       "amount",       COLUMN_DEC },
    { "money",        "money",        COLUMN_DEC },
    { "fee",          "fee",          COLUMN_DEC },
    { "fee_asset_id", "fee_asset_id", COLUMN_NUMBER },
};

static const column_t balance_columns[] = {
    { "balance_id",   "id",           COLUMN_NUMBER },
    { "time",         "time",         COLUMN_TIME },
    { "asset_id",     "asset_id",     COLUMN_NUMBER },
    { "business",     "business",     COLUMN_STRING },
    { "business_id",  "business_id",  COLUMN_NUMBER },
    { "`change`",     "change",       COLUMN_DEC },
    { "balance",      "balance",      COLUMN_DEC },
    { "detail",       "detail",       COLUMN_JSON },
};

# define COLUMN_COUNT(columns) (sizeof(columns) / sizeof(columns[0]))

static const table_t order_table = {
    "order_history", "create_time", ID_KIND_ORDER, order_columns, COLUMN_COUNT(order_columns),
};
static const table_t trade_table = {
    "trade_history", "time", ID_KIND_TRADE, trade_columns, COLUMN_COUNT(trade_columns),
};
static const table_t balance_table = {
    "balance_history", "time", ID_KIND_BALANCE, balance_columns, COLUMN_COUNT(balance_columns),
};

static const table_t *query_table(const history_query *query)
{
    switch (query->command) {
    case CMD_HISTORY_ORDERS:
    case CMD_HISTORY_ORDER_DETAIL:
        return &order_table;
    case CMD_HISTORY_TRADES:
    case CMD_HISTORY_ORDER_TRADES:
        return &trade_table;
    default:
        return &balance_table;
    }
}

static const char *query_index(const history_query *query)
{
    if (query->command == CMD_HISTORY_ORDER_TRADES)
        return "idx_user_order";
    if (query->market_id != 0)
        return "idx_user_market";
    /* before the asset, if both are given: the deposits of a user are few,
     * the changes of an asset it trades are many */
    if (query->business[0] != '\0')
        return "idx_user_business";
    if (query->asset_id != 0)
        return "idx_user_asset";
    return "PRIMARY";
}

/*
 * The statement.
 */

/* rows from a time on. The bound is an id of the last minute there is one of
 * that ended a minute before, or more; with none before, there is no bound */
static void put_start_time(FILE *out, const table_t *table, uint64_t start_time)
{
    int64_t minute = (int64_t)(start_time / MINUTE) - 2;
    fprintf(out, " AND %s >= %"PRIu64, table->time, start_time);
    fprintf(out, " AND %s > IFNULL((SELECT id FROM id_by_minute WHERE kind = %d AND minute <= %"PRId64
            " ORDER BY minute DESC LIMIT 1), 0)", table->columns[0].column, table->minute_kind, minute);
}

/* rows before a time. The bound is an id of the first minute there is one of
 * that began a minute after, or more */
static void put_end_time(FILE *out, const table_t *table, uint64_t end_time)
{
    uint64_t minute = end_time / MINUTE + 2;
    fprintf(out, " AND %s < %"PRIu64, table->time, end_time);
    fprintf(out, " AND %s < IFNULL((SELECT id FROM id_by_minute WHERE kind = %d AND minute >= %"PRIu64
            " ORDER BY minute LIMIT 1), %"PRIu64")", table->columns[0].column, table->minute_kind, minute, UINT64_MAX);
}

void query_sql(const history_query *query, char *sql, size_t size)
{
    const table_t *table = query_table(query);
    const char *id = table->columns[0].column;
    FILE *out = fmemopen(sql, size, "w");

    fprintf(out, "SELECT ");
    for (uint32_t i = 0; i < table->column_count; i++) {
        if (i > 0)
            fprintf(out, ", ");
        fprintf(out, "%s", table->columns[i].column);
    }
    fprintf(out, " FROM %s FORCE INDEX (%s) WHERE user_id = %u", table->name, query_index(query), query->user_id);
    if (query->order_id != 0)
        fprintf(out, " AND order_id = %"PRIu64, query->order_id);
    if (query->market_id != 0)
        fprintf(out, " AND market_id = %u", query->market_id);
    if (query->asset_id != 0)
        fprintf(out, " AND asset_id = %u", query->asset_id);
    if (query->business[0] != '\0')
        fprintf(out, " AND business = ?");
    if (query->side != 0)
        fprintf(out, " AND side = %u", query->side);
    if (query->before_id != 0)
        fprintf(out, " AND %s < %"PRIu64, id, query->before_id);
    if (query->start_time != 0)
        put_start_time(out, table, query->start_time);
    if (query->end_time != 0)
        put_end_time(out, table, query->end_time);
    /* two more than the page: see put_page */
    fprintf(out, " ORDER BY %s DESC LIMIT %u", id, query->limit + 2);
    fclose(out);
}

/*
 * The rows.
 */

/* DECIMAL(38,18) has always 18 decimals: 0.500000000000000000 as 0.5 */
static void put_dec(json_writer *json, const char *text, size_t len)
{
    if (memchr(text, '.', len) != NULL) {
        while (text[len - 1] == '0')
            len--;
        if (text[len - 1] == '.')
            len--;
    }
    json_put_strn(json, text, len);
}

static void put_column(json_writer *json, const column_t *column, const char *text, size_t len)
{
    json_put_key(json, column->name);
    switch (column->kind) {
    case COLUMN_NUMBER:
        json_put_raw(json, text, len);
        break;
    case COLUMN_DEC:
        put_dec(json, text, len);
        break;
    case COLUMN_TIME:
        json_put_real(json, strtoull(text, NULL, 10) / 1e6);
        break;
    case COLUMN_STRING:
        json_put_strn(json, text, len);
        break;
    case COLUMN_JSON:
        if (len > 0)
            json_put_raw(json, text, len);
        else
            json_put_null(json);
        break;
    }
}

static void put_row(json_writer *json, const table_t *table, MYSQL_ROW row, const unsigned long *lens)
{
    json_begin_obj(json);
    for (uint32_t i = 0; i < table->column_count; i++)
        put_column(json, &table->columns[i], row[i], lens[i]);
    json_end_obj(json);
}

/* {"records": [...], "next": the before_id of the next page, 0 after the last} */
static void put_page(const history_query *query, const table_t *table, MYSQL_RES *res, json_writer *json)
{
    json_begin_obj(json);
    json_add_arr(json, "records");
    uint64_t last_id = 0;
    uint64_t next = 0;
    uint32_t count = 0;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res)) != NULL) {
        uint64_t id = strtoull(row[0], NULL, 10);
        /* a page ends between two ids. A user who trades with itself has two
         * rows of one trade: the second is on the page of the first, which
         * then has a row more, as the next page begins below the id */
        if (count >= query->limit && id != last_id) {
            next = last_id;
            break;
        }
        put_row(json, table, row, mysql_fetch_lengths(res));
        last_id = id;
        count++;
    }
    json_end_arr(json);
    json_add_uint(json, "next", next);
    json_end_obj(json);
}

void query_result(const history_query *query, MYSQL_RES *res, json_writer *json)
{
    const table_t *table = query_table(query);
    if (query->command != CMD_HISTORY_ORDER_DETAIL) {
        put_page(query, table, res, json);
        return;
    }
    MYSQL_ROW row = mysql_fetch_row(res);
    if (row != NULL)
        put_row(json, table, row, mysql_fetch_lengths(res));
    else
        json_put_null(json);
}
