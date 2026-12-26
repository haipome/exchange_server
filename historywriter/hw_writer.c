/*
 * The tables: the messages of Kafka, in batches, into MySQL.
 *
 * Each table has two batches: one that fills, and one that is being written.
 * One statement of a table runs at a time: the batches are written in the
 * order of their messages, so that a batch that is written acks its messages
 * with no look at others, and statements of a table never wait for the locks
 * of each other. While a statement runs, the next batch fills: the slower
 * MySQL is, the more rows a statement has, up to batch_max, where Kafka is
 * not read on.
 *
 * A statement that failed is sent again, the same, a second later, for as
 * long as it takes: also when it is not known whether it was done, as rows
 * that are there already stay as they are (hw_batch.c). None is given up:
 * the place in Kafka can't move past it. But if MySQL is read only, it is no
 * longer the primary, and the program ends, to be started again.
 *
 * Beside the rows, id_by_minute gets an id for each minute, by which the
 * reader finds the ids of a range of time. Any id of the minute will do, and
 * a minute that has none only makes the reader look at more rows: so they are
 * written on their own, once, and one that fails is let go.
 *
 * All of it runs on the main thread.
 */

# include <stdlib.h>
# include <inttypes.h>
# include <string.h>

# include "hw_batch.h"
# include "hw_consumer.h"
# include "hw_writer.h"
# include "nw_loop.h"
# include "nw_timer.h"
# include "ut_define.h"

/* seconds before a statement that failed is sent again */
# define RETRY_INTERVAL     1.0
/* seconds after which a statement is slow, for the log */
# define SLOW_WRITE         1.0
/* of MySQL and MariaDB: ER_OPTION_PREVENTS_STATEMENT, read_only is on */
# define ERROR_READ_ONLY    1290
/* a look at which batches are due, this often within flush_interval */
# define TICKS              5

typedef struct table {
    history_kind kind;
    const char  *name;
    batch       *filling;           /* NULL if no message has come since the last was sent */
    batch       *sending;           /* sent, or waiting to be sent again; NULL for none */
    double       sent_time;         /* nw_loop_monotonic() when it was */
    nw_timer     retry_timer;
    uint32_t     failures;          /* of the statement being sent */
    double       failed_time;       /* nw_loop_monotonic() of the first of them */
    int          minute_kind;       /* id_by_minute.kind */
    uint32_t    *last_minutes;      /* of each partition, the last that id_by_minute was given an id of */
    int32_t      partition_count;
} table;

static table tables[HISTORY_KIND_COUNT] = {
    [HISTORY_ORDER]   = { .kind = HISTORY_ORDER,   .name = "order_history",   .minute_kind = ID_KIND_ORDER },
    [HISTORY_TRADE]   = { .kind = HISTORY_TRADE,   .name = "trade_history",   .minute_kind = ID_KIND_TRADE },
    [HISTORY_BALANCE] = { .kind = HISTORY_BALANCE, .name = "balance_history", .minute_kind = ID_KIND_BALANCE },
};

static as_mysql_pool *pool;
static nw_timer       tick_timer;
static bool           flushing;     /* the stop: nothing waits for more rows */
static void         (*on_wrong_server)(void);

static void send_if_due(table *t);
static void on_retry(nw_timer *timer, void *privdata);

/* the statement of a table again, in RETRY_INTERVAL. The timer is set each
 * time: one that has fired would go on with what is left, which is nothing */
static void start_retry(table *t)
{
    if (t->failures == 0)
        t->failed_time = nw_loop_monotonic();
    t->failures++;
    nw_timer_set(&t->retry_timer, RETRY_INTERVAL, false, on_retry, t);
    nw_timer_start(&t->retry_timer);
}

static void log_written(table *t)
{
    double now = nw_loop_monotonic();
    double seconds = now - t->sent_time;
    const batch *b = t->sending;
    if (seconds >= SLOW_WRITE)
        log_warn("%s: slow, %u rows, %zu bytes, written in %.3f s", t->name, b->row_count, b->text_size, seconds);
    else
        log_debug("%s: %u rows, %zu bytes, written in %.3f s", t->name, b->row_count, b->text_size, seconds);
    if (t->failures > 0)
        log_info("%s: written again, %.1f s and %u failures later", t->name, now - t->failed_time, t->failures);
    t->failures = 0;
}

/* its rows are in the table: so are the messages before them */
static void on_batch_written(table *t)
{
    batch *b = t->sending;
    t->sending = NULL;
    for (int32_t i = 0; i < b->partition_count; i++) {
        if (b->offsets[i] >= 0)
            consumer_ack(b->kind, i, b->offsets[i]);
    }
    batch_release(b);
    send_if_due(t);
    if (!writer_full())
        consumer_continue();
}

static void on_reply(as_mysql_reply *reply, void *privdata)
{
    table *t = privdata;
    switch (reply->status) {
    case AS_MYSQL_OK:
        log_written(t);
        on_batch_written(t);
        break;
    case AS_MYSQL_SQL_ERROR:
        if (reply->error == ERROR_READ_ONLY) {
            /* it was the primary, and is a replica now. The connection is
             * good, so the name of the primary is not looked up again: that
             * takes a new start */
            log_fatal("MySQL takes no writes, it is no longer the primary: %u %s", reply->error, reply->message);
            on_wrong_server();
            break;
        }
        /* fall through */
    case AS_MYSQL_CONN_LOST:
    case AS_MYSQL_TIMEOUT:
        log_error("%s: %u rows not written, sent again in %.0f s: %u %s", t->name, t->sending->row_count,
                RETRY_INTERVAL, reply->error, reply->message);
        start_retry(t);
        break;
    case AS_MYSQL_SHUTDOWN:
        break;
    }
}

static void send_batch(table *t)
{
    batch *b = t->sending;
    t->sent_time = nw_loop_monotonic();
    if (as_mysql_query(pool, b->text, (int)b->param_count, (const char *const *)b->params, on_reply, t) < 0) {
        /* no connection is up: the log has it (on_mysql_error) */
        start_retry(t);
    }
}

static void on_retry(nw_timer *timer, void *privdata)
{
    send_batch(privdata);
}

/* send what a table has, if the one before is written, and it is big enough
 * or has waited long enough */
static void send_if_due(table *t)
{
    batch *b = t->filling;
    if (b == NULL || t->sending != NULL)
        return;
    double waited = nw_loop_monotonic() - b->start;
    if (!flushing && batch_size(b) < settings.batch_size && waited < settings.flush_interval)
        return;
    t->filling = NULL;
    if (batch_finish(b) < 0) {
        /* its messages were not acked, and the ones after them would be:
         * the end is the only way to have them again */
        log_fatal("%s: no memory for a statement of %u rows", t->name, b->row_count);
        nw_log_flush();
        abort();
    }
    t->sending = b;
    send_batch(t);
}

static void on_tick(nw_timer *timer, void *privdata)
{
    for (int i = 0; i < HISTORY_KIND_COUNT; i++)
        send_if_due(&tables[i]);
}

static void on_minute_written(as_mysql_reply *reply, void *privdata)
{
    if (reply->status != AS_MYSQL_OK && reply->status != AS_MYSQL_SHUTDOWN)
        log_warn("id_by_minute: an id not written: %s", reply->message);
}

static int grow_last_minutes(table *t, int32_t partition_count)
{
    uint32_t *minutes = realloc(t->last_minutes, partition_count * sizeof(uint32_t));
    if (minutes == NULL)
        return -1;
    for (int32_t i = t->partition_count; i < partition_count; i++)
        minutes[i] = 0;
    t->last_minutes = minutes;
    t->partition_count = partition_count;
    return 0;
}

/* give id_by_minute an id of the minute, at the first message of a minute
 * that comes in a partition. For each partition, as one may be far ahead of
 * another. Orders end in another order than they began in: one of a minute
 * before the last is passed over */
static void add_minute(table *t, int32_t partition, uint64_t id, uint64_t time)
{
    if (partition >= t->partition_count && grow_last_minutes(t, partition + 1) < 0)
        return;
    uint32_t minute = (uint32_t)(time / 60000000);
    if (minute <= t->last_minutes[partition])
        return;
    t->last_minutes[partition] = minute;
    char sql[256];
    snprintf(sql, sizeof(sql), "INSERT INTO id_by_minute (kind, minute, id) VALUES (%d, %u, %"PRIu64") "
            "ON DUPLICATE KEY UPDATE id = id_by_minute.id", t->minute_kind, minute, id);
    as_mysql_query(pool, sql, 0, NULL, on_minute_written, NULL);
}

int writer_add(history_kind kind, as_kafka_record *record)
{
    table *t = &tables[kind];
    if (t->filling == NULL)
        t->filling = batch_create(kind);
    if (t->filling == NULL)
        return -1;
    if (batch_add_message(t->filling, record->value, record->value_size) < 0) {
        if (t->filling->row_count == 0) {
            /* made for this one: a statement needs a row */
            batch_release(t->filling);
            t->filling = NULL;
        }
        return -1;
    }
    if (batch_set_offset(t->filling, record->partition, record->offset) < 0)
        return -1;
    if (record->partition >= t->partition_count || t->last_minutes[record->partition] == 0)
        log_info("%s: partition %d is read from offset %"PRId64, record->topic, record->partition, record->offset);
    add_minute(t, record->partition, t->filling->last_id, t->filling->last_time);
    send_if_due(t);
    return 0;
}

bool writer_full(void)
{
    for (int i = 0; i < HISTORY_KIND_COUNT; i++) {
        const batch *b = tables[i].filling;
        if (b != NULL && batch_size(b) >= settings.batch_max)
            return true;
    }
    return false;
}

void writer_flush(void)
{
    flushing = true;
    for (int i = 0; i < HISTORY_KIND_COUNT; i++)
        send_if_due(&tables[i]);
}

bool writer_idle(void)
{
    for (int i = 0; i < HISTORY_KIND_COUNT; i++) {
        if (tables[i].filling != NULL || tables[i].sending != NULL)
            return false;
    }
    return true;
}

static void on_mysql_error(const char *message)
{
    log_error("mysql: %s", message);
}

int init_writer(void (*on_wrong)(void))
{
    on_wrong_server = on_wrong;
    settings.mysql.on_error = on_mysql_error;
    pool = as_mysql_create(&settings.mysql);
    if (pool == NULL)
        return -1;
    nw_timer_set(&tick_timer, settings.flush_interval / TICKS, true, on_tick, NULL);
    nw_timer_start(&tick_timer);
    return 0;
}

void fini_writer(void)
{
    nw_timer_stop(&tick_timer);
    as_mysql_release(pool);
    for (int i = 0; i < HISTORY_KIND_COUNT; i++) {
        table *t = &tables[i];
        nw_timer_stop(&t->retry_timer);
        if (t->sending != NULL)
            log_warn("%s: %u rows were sent and not told written", t->name, t->sending->row_count);
        if (t->filling != NULL)
            log_warn("%s: %u rows were not sent", t->name, t->filling->row_count);
        batch_release(t->sending);
        batch_release(t->filling);
        free(t->last_minutes);
    }
}
