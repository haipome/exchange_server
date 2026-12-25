/*
 * A batch: messages of the engine into the rows of an INSERT. The fields of
 * the messages are in matchengine/README.md, "Reply and output fields".
 *
 * Numbers go into the statement as they came, once they are seen to be
 * numbers. Strings come from requests of users: they are parameters (?),
 * which as_mysql escapes.
 */

# include <ctype.h>
# include <inttypes.h>
# include <math.h>
# include <stdlib.h>
# include <string.h>

# include "hw_batch.h"
# include "nw_loop.h"
# include "ut_define.h"
# include "ut_json.h"
# include "ut_misc.h"

# define UINT64_DIGITS      20

/* values of order_history.finish */
# define FINISH_FILLED      1
# define FINISH_CANCELLED   2
# define FINISH_RETURNED    3
/* values of trade_history.role */
# define ROLE_MAKER         1
# define ROLE_TAKER         2

/* one side of a trade: what is its own in the row */
typedef struct trade_side {
    int         side;
    const char *user_id;
    const char *order_id;
    const char *fee;
    const char *fee_asset_id;
} trade_side;

/*
 * A row that is there already (its primary key is) stays as it is: the
 * message was read before. Not INSERT IGNORE, which passes over that too,
 * but also makes warnings of all other errors, and writes a number that does
 * not fit as the biggest that does.
 */
static const char *heads[HISTORY_KIND_COUNT] = {
    [HISTORY_ORDER] =
        "INSERT INTO order_history (user_id, order_id, market_id, type, side, finish, create_time, finish_time, "
        "price, amount, filled_stock, filled_money, money_fee, stock_fee, source) VALUES ",
    [HISTORY_TRADE] =
        "INSERT INTO trade_history (user_id, trade_id, side, market_id, order_id, role, time, "
        "price, amount, money, fee, fee_asset_id, other_user_id, other_order_id) VALUES ",
    [HISTORY_BALANCE] =
        "INSERT INTO balance_history (user_id, balance_id, asset_id, business, business_id, time, "
        "`change`, balance, detail) VALUES ",
};

static const char *tails[HISTORY_KIND_COUNT] = {
    [HISTORY_ORDER]   = " ON DUPLICATE KEY UPDATE finish_time = finish_time",
    [HISTORY_TRADE]   = " ON DUPLICATE KEY UPDATE time = time",
    [HISTORY_BALANCE] = " ON DUPLICATE KEY UPDATE time = time",
};

/*
 * The fields of a message. It is parsed with JSON_PARSE_NUM_RAW: numbers are
 * text too.
 */

static int get_uint(const json_val *msg, const char *key, const char **out)
{
    const char *text = json_get_str(json_obj_get(msg, key));
    if (text == NULL)
        return -1;
    size_t len = strlen(text);
    if (len == 0 || len > UINT64_DIGITS || strspn(text, "0123456789") != len)
        return -1;
    *out = text;
    return 0;
}

/* a decimal: -12.50 */
static int get_dec(const json_val *msg, const char *key, const char **out)
{
    const char *text = json_get_str(json_obj_get(msg, key));
    if (text == NULL)
        return -1;
    const char *p = text;
    if (*p == '-')
        p++;
    size_t digits = strspn(p, "0123456789");
    if (digits == 0)
        return -1;
    p += digits;
    if (*p == '.') {
        p++;
        digits = strspn(p, "0123456789");
        if (digits == 0)
            return -1;
        p += digits;
    }
    if (*p != '\0')
        return -1;
    *out = text;
    return 0;
}

/* seconds with decimals, as microseconds */
static int get_time(const json_val *msg, const char *key, uint64_t *out)
{
    const char *text = json_get_str(json_obj_get(msg, key));
    if (text == NULL)
        return -1;
    char *end;
    double seconds = strtod(text, &end);
    if (end == text || *end != '\0' || !(seconds >= 0 && seconds < 1e12))
        return -1;
    *out = (uint64_t)llround(seconds * 1e6);
    return 0;
}

static int get_name(const json_val *msg, const char *key, const char **out)
{
    const char *text = json_get_str(json_obj_get(msg, key));
    if (text == NULL)
        return -1;
    *out = text;
    return 0;
}

static bool is_zero(const char *dec)
{
    return strspn(dec, "-0.") == strlen(dec);
}

/*
 * The rows.
 */

static int add_param(batch *b, const char *value)
{
    if (b->param_count == b->param_room) {
        uint32_t room = b->param_room * 2;
        if (room == 0)
            room = 1024;
        char **params = realloc(b->params, room * sizeof(char *));
        if (params == NULL)
            return -1;
        b->params = params;
        b->param_room = room;
    }
    char *copy = strdup(value);
    if (copy == NULL)
        return -1;
    b->params[b->param_count] = copy;
    b->param_count++;
    b->param_bytes += strlen(copy);
    return 0;
}

/* what is between a row and the one before it */
static void next_row(batch *b)
{
    if (b->row_count > 0)
        fputs(",\n", b->sql);
    b->row_count++;
}

static int add_order(batch *b, const json_val *msg)
{
    const char *user_id, *order_id, *market_id, *type, *side;
    const char *price, *amount, *left, *filled_stock, *filled_money, *money_fee, *stock_fee, *source;
    uint64_t create_time, finish_time;
    ERR_RET_LN(get_uint(msg, "u", &user_id));
    ERR_RET_LN(get_uint(msg, "i", &order_id));
    ERR_RET_LN(get_uint(msg, "mi", &market_id));
    ERR_RET_LN(get_uint(msg, "tp", &type));
    ERR_RET_LN(get_uint(msg, "s", &side));
    ERR_RET_LN(get_time(msg, "ct", &create_time));
    ERR_RET_LN(get_time(msg, "mt", &finish_time));
    ERR_RET_LN(get_dec(msg, "p", &price));
    ERR_RET_LN(get_dec(msg, "q", &amount));
    ERR_RET_LN(get_dec(msg, "l", &left));
    ERR_RET_LN(get_dec(msg, "fs", &filled_stock));
    ERR_RET_LN(get_dec(msg, "fm", &filled_money));
    ERR_RET_LN(get_dec(msg, "mf", &money_fee));
    ERR_RET_LN(get_dec(msg, "sf", &stock_fee));
    ERR_RET_LN(get_name(msg, "src", &source));

    int finish;
    if (is_zero(left))
        finish = FINISH_FILLED;
    else if (atoi(type) == MARKET_ORDER_TYPE_LIMIT)
        finish = FINISH_CANCELLED;
    else
        finish = FINISH_RETURNED;

    ERR_RET_LN(add_param(b, source));
    next_row(b);
    fprintf(b->sql, "(%s,%s,%s,%s,%s,%d,%"PRIu64",%"PRIu64",%s,%s,%s,%s,%s,%s,?)",
            user_id, order_id, market_id, type, side, finish, create_time, finish_time,
            price, amount, filled_stock, filled_money, money_fee, stock_fee);
    b->last_id = strtoull(order_id, NULL, 10);
    b->last_time = create_time;
    return 0;
}

/* the row of each of the two users of a trade */
static int add_trade(batch *b, const json_val *msg)
{
    const char *trade_id, *market_id, *taker_side, *price, *amount, *money;
    uint64_t time;
    trade_side ask = { .side = MARKET_ORDER_SIDE_ASK };
    trade_side bid = { .side = MARKET_ORDER_SIDE_BID };
    ERR_RET_LN(get_uint(msg, "i", &trade_id));
    ERR_RET_LN(get_time(msg, "t", &time));
    ERR_RET_LN(get_uint(msg, "mi", &market_id));
    ERR_RET_LN(get_uint(msg, "ts", &taker_side));
    ERR_RET_LN(get_dec(msg, "p", &price));
    ERR_RET_LN(get_dec(msg, "q", &amount));
    ERR_RET_LN(get_dec(msg, "mn", &money));
    ERR_RET_LN(get_uint(msg, "ao", &ask.order_id));
    ERR_RET_LN(get_uint(msg, "au", &ask.user_id));
    ERR_RET_LN(get_dec(msg, "af", &ask.fee));
    ERR_RET_LN(get_uint(msg, "afi", &ask.fee_asset_id));
    ERR_RET_LN(get_uint(msg, "bo", &bid.order_id));
    ERR_RET_LN(get_uint(msg, "bu", &bid.user_id));
    ERR_RET_LN(get_dec(msg, "bf", &bid.fee));
    ERR_RET_LN(get_uint(msg, "bfi", &bid.fee_asset_id));

    const trade_side *sides[] = { &ask, &bid };
    for (int i = 0; i < 2; i++) {
        const trade_side *own = sides[i];
        const trade_side *other = sides[1 - i];
        int role = ROLE_MAKER;
        if (atoi(taker_side) == own->side)
            role = ROLE_TAKER;
        next_row(b);
        fprintf(b->sql, "(%s,%s,%d,%s,%s,%d,%"PRIu64",%s,%s,%s,%s,%s,%s,%s)",
                own->user_id, trade_id, own->side, market_id, own->order_id, role, time,
                price, amount, money, own->fee, own->fee_asset_id, other->user_id, other->order_id);
    }
    b->last_id = strtoull(trade_id, NULL, 10);
    b->last_time = time;
    return 0;
}

static int add_balance(batch *b, const json_val *msg)
{
    const char *user_id, *balance_id, *asset_id, *business, *business_id, *change, *balance;
    uint64_t time;
    ERR_RET_LN(get_uint(msg, "u", &user_id));
    ERR_RET_LN(get_uint(msg, "i", &balance_id));
    ERR_RET_LN(get_uint(msg, "ai", &asset_id));
    ERR_RET_LN(get_name(msg, "b", &business));
    ERR_RET_LN(get_uint(msg, "bi", &business_id));
    ERR_RET_LN(get_time(msg, "t", &time));
    ERR_RET_LN(get_dec(msg, "c", &change));
    ERR_RET_LN(get_dec(msg, "bl", &balance));

    /* the detail is JSON of any kind, kept as its text */
    json_writer json;
    json_writer_init(&json, 0);
    const json_val *detail_val = json_obj_get(msg, "d");
    const char *detail = "";
    if (detail_val != NULL) {
        json_put_val(&json, detail_val);
        detail = json_writer_data(&json, NULL);
    }
    int ret = -1;
    if (detail != NULL && add_param(b, business) == 0) {
        ret = add_param(b, detail);
        if (ret < 0) {
            /* no row, so no param either */
            b->param_count--;
            free(b->params[b->param_count]);
        }
    }
    json_writer_clear(&json);
    ERR_RET_LN(ret);

    next_row(b);
    fprintf(b->sql, "(%s,%s,%s,?,%s,%"PRIu64",%s,%s,?)",
            user_id, balance_id, asset_id, business_id, time, change, balance);
    b->last_id = strtoull(balance_id, NULL, 10);
    b->last_time = time;
    return 0;
}

int batch_add_message(batch *b, const char *data, size_t size)
{
    json_val *msg = json_parse(data, size, JSON_PARSE_NUM_RAW, NULL);
    if (msg == NULL)
        return -1;
    int ret = -1;
    switch (b->kind) {
    case HISTORY_ORDER:
        ret = add_order(b, msg);
        break;
    case HISTORY_TRADE:
        ret = add_trade(b, msg);
        break;
    case HISTORY_BALANCE:
        ret = add_balance(b, msg);
        break;
    default:
        break;
    }
    json_free(msg);
    return ret;
}

/*
 * The batch.
 */

batch *batch_create(history_kind kind)
{
    batch *b = calloc(1, sizeof(batch));
    if (b == NULL)
        return NULL;
    b->kind = kind;
    b->sql = open_memstream(&b->text, &b->text_size);
    if (b->sql == NULL) {
        free(b);
        return NULL;
    }
    b->start = nw_loop_monotonic();
    fputs(heads[kind], b->sql);
    return b;
}

void batch_release(batch *b)
{
    if (b == NULL)
        return;
    if (b->sql != NULL)
        fclose(b->sql);
    free(b->text);
    for (uint32_t i = 0; i < b->param_count; i++)
        free(b->params[i]);
    free(b->params);
    free(b->offsets);
    free(b);
}

int batch_set_offset(batch *b, int32_t partition, int64_t offset)
{
    if (partition >= b->partition_count) {
        int64_t *offsets = realloc(b->offsets, (partition + 1) * sizeof(int64_t));
        if (offsets == NULL)
            return -1;
        for (int32_t i = b->partition_count; i <= partition; i++)
            offsets[i] = -1;
        b->offsets = offsets;
        b->partition_count = partition + 1;
    }
    b->offsets[partition] = offset;
    return 0;
}

size_t batch_size(const batch *b)
{
    return (size_t)ftell(b->sql) + b->param_bytes;
}

int batch_finish(batch *b)
{
    fputs(tails[b->kind], b->sql);
    bool failed = ferror(b->sql) != 0;
    if (fclose(b->sql) != 0)
        failed = true;
    b->sql = NULL;
    if (failed)
        return -1;
    return 0;
}
