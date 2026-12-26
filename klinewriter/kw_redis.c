/*
 * Redis: the markets, read at the start and written every flush_interval
 * (kw_main.c).
 *
 * All of a market is written by one script: its bars, its last trades, its
 * ticker and last_id, the last trade they count. So whoever reads them
 * together finds that they agree.
 *
 * One write runs at a time, a batch with the script of each market that has
 * changed. The trades that come meanwhile are for the next. A write that
 * failed, or has no answer, is sent again as it is, until it is done.
 *
 * The script writes only over what this writer has left there: last_id has
 * to be that of the write before. If it is that of this write, it was done
 * already, and its answer was lost. If it is another, a second writer runs,
 * or Redis has lost writes: it was restarted, or a replica took its place.
 * What is here is not what is there then, and the writer ends; at its next
 * start it goes on from what is there. The trades that are missing are read
 * again, as they are acked late (kw_consumer.c).
 *
 * The same if Redis is read only: it was the primary, and is a replica now. The
 * connection is good, so that the name of the primary is not looked up again
 * before the next start.
 *
 * All of it runs on the main thread.
 */

# include <inttypes.h>
# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "kw_config.h"
# include "kw_consumer.h"
# include "kw_market.h"
# include "kw_redis.h"
# include "nw_loop.h"
# include "nw_timer.h"
# include "ut_misc.h"

/* seconds before a write that failed is sent again */
# define RETRY_INTERVAL     1.0
/* seconds after which a write is slow, for the log */
# define SLOW_WRITE         1.0
# define CONFLICT           "CONFLICT"
/* the error of a replica */
# define READ_ONLY          "READONLY"
/* markets that are read at once, at the start */
# define LOAD_COUNT         16

/* a command: its words */
typedef struct command_t {
    char      **words;
    int         count;
    int         room;
} command_t;

/* a write: a command for each market, and the place in Kafka that it is up to */
typedef struct write_t {
    command_t  *commands;
    uint32_t    count;
    uint32_t    room;
    place_t    *place;
    double      start;              /* nw_loop_monotonic() */
    uint32_t    failures;           /* times that it did not go, or was not done */
} write_t;

/*
 * KEYS: last_id, trades, tickers, and the bars of each stored interval.
 * ARGV: last_id before and after, the market, its ticker, how many trades are
 * kept, how many are new and the new ones, and for each interval: how many
 * bars, the seconds they are kept, and of each bar its start and the bar.
 *
 * Of the bars that are too old the last one stays: its close is the price until
 * the next, however long after it that is.
 */
static const char *script =
    "local stored = redis.call('GET', KEYS[1]) or '0'\n"
    "if stored ~= ARGV[1] then\n"
    "    if stored == ARGV[2] then return 'done before' end\n"
    "    return redis.error_reply('" CONFLICT ": last_id is ' .. stored .. ', not ' .. ARGV[1])\n"
    "end\n"
    "redis.call('HSET', KEYS[3], ARGV[3], ARGV[4])\n"
    "local at = 7\n"
    "local count = tonumber(ARGV[6])\n"
    "for i = 1, count do\n"
    "    redis.call('LPUSH', KEYS[2], ARGV[at])\n"
    "    at = at + 1\n"
    "end\n"
    "redis.call('LTRIM', KEYS[2], 0, tonumber(ARGV[5]) - 1)\n"
    "for key = 4, #KEYS do\n"
    "    count = tonumber(ARGV[at])\n"
    "    local keep = tonumber(ARGV[at + 1])\n"
    "    at = at + 2\n"
    "    for i = 1, count do\n"
    "        redis.call('ZREMRANGEBYSCORE', KEYS[key], ARGV[at], ARGV[at])\n"
    "        redis.call('ZADD', KEYS[key], ARGV[at], ARGV[at + 1])\n"
    "        at = at + 2\n"
    "    end\n"
    "    if count > 0 and keep > 0 then\n"
    "        local before = '(' .. (tonumber(ARGV[at - 2]) - keep)\n"
    "        local last = redis.call('ZREVRANGEBYSCORE', KEYS[key], before, '-inf', 'WITHSCORES', 'LIMIT', 0, 1)\n"
    "        if last[2] then\n"
    "            redis.call('ZREMRANGEBYSCORE', KEYS[key], '-inf', '(' .. last[2])\n"
    "        end\n"
    "    end\n"
    "end\n"
    "redis.call('SET', KEYS[1], ARGV[2])\n"
    "return 'written'\n";

static as_redis_pool *pool;
static nw_timer       retry_timer;
static void         (*on_load_done)(void);
static void         (*on_fail)(void);
static bool           failed;
static bool           loaded;           /* all markets are read: nothing is written before */
static uint32_t       loading;          /* markets that are being read */
static market_t      *load_last;        /* the market that began to be read last */
static double         load_start;       /* nw_loop_monotonic() when the first did */
static write_t       *writing;          /* sent, or waiting to be sent again; NULL for none */
static int64_t        all_minute;       /* the minute that all markets were written in last */

/* the state here and in Redis would part: the end is the only way */
static void no_memory(void)
{
    log_fatal("no memory");
    nw_log_flush();
    abort();
}

static void fail_once(void)
{
    if (failed)
        return;
    failed = true;
    on_fail();
}

/*
 * The write: its commands.
 */

static void add_wordn(command_t *command, const char *text, size_t len)
{
    if (command->count == command->room) {
        int room = command->room * 2 + 32;
        char **words = realloc(command->words, room * sizeof(char *));
        if (words == NULL)
            no_memory();
        command->words = words;
        command->room = room;
    }
    char *word = strndup(text, len);
    if (word == NULL)
        no_memory();
    command->words[command->count] = word;
    command->count++;
}

static void add_word(command_t *command, const char *text)
{
    add_wordn(command, text, strlen(text));
}

static void add_int(command_t *command, int64_t value)
{
    char text[24];
    snprintf(text, sizeof(text), "%"PRId64, value);
    add_word(command, text);
}

static void add_id(command_t *command, uint64_t value)
{
    char text[24];
    snprintf(text, sizeof(text), "%"PRIu64, value);
    add_word(command, text);
}

static void add_json(command_t *command, json_writer *json)
{
    size_t len;
    const char *text = json_writer_data(json, &len);
    if (text == NULL)
        no_memory();
    add_wordn(command, text, len);
}

static void add_bar(command_t *command, const kline_bar *bar, json_writer *json)
{
    add_int(command, bar->start);
    json_writer_reset(json);
    kline_bar_put(json, bar);
    add_json(command, json);
}

static void add_series(command_t *command, const bar_series *series, int64_t keep, json_writer *json)
{
    uint32_t count = series->closed.count;
    if (series->changed)
        count++;
    add_int(command, count);
    add_int(command, keep);
    for (uint32_t i = 0; i < series->closed.count; i++)
        add_bar(command, &series->closed.bars[i], json);
    if (series->changed)
        add_bar(command, &series->current, json);
}

/* how many are kept, and the new ones, the oldest first */
static void add_trades(command_t *command, const market_t *market, json_writer *json)
{
    uint64_t count = market->trade_count;
    if (count > settings.trades_max)
        count = settings.trades_max;
    add_id(command, settings.trades_max);
    add_id(command, count);
    for (uint64_t i = market->trade_count - count; i < market->trade_count; i++) {
        const trade_t *trade = &market->trades[i % settings.trades_max];
        json_writer_reset(json);
        json_begin_obj(json);
        json_add_uint(json, "id", trade->id);
        json_add_real(json, "time", trade->time);
        json_add_uint(json, "side", trade->side);
        json_add_str(json, "price", dec_str(trade->price, false));
        json_add_str(json, "amount", dec_str(trade->amount, false));
        json_end_obj(json);
        add_json(command, json);
    }
}

static void add_key(command_t *command, uint32_t market_id, const char *name)
{
    char key[KLINE_KEY_SIZE];
    kline_key(key, sizeof(key), market_id, name);
    add_word(command, key);
}

static void make_command(command_t *command, market_t *market, json_writer *json)
{
    add_word(command, "EVAL");
    add_word(command, script);
    add_int(command, 3 + KLINE_STORED_COUNT);
    add_key(command, market->id, "last_id");
    add_key(command, market->id, "trades");
    add_word(command, KLINE_TICKERS_KEY);
    for (int i = 0; i < KLINE_STORED_COUNT; i++)
        add_key(command, market->id, kline_intervals[i].name);

    add_id(command, market->stored_id);
    add_id(command, market->last_id);
    add_id(command, market->id);
    add_word(command, market->ticker);
    add_trades(command, market, json);
    for (int i = 0; i < KLINE_STORED_COUNT; i++)
        add_series(command, &market->series[i], kline_intervals[i].keep, json);
}

static command_t *next_command(write_t *write)
{
    if (write->count == write->room) {
        uint32_t room = write->room * 2 + 16;
        command_t *commands = realloc(write->commands, room * sizeof(command_t));
        if (commands == NULL)
            no_memory();
        write->commands = commands;
        write->room = room;
    }
    command_t *command = &write->commands[write->count];
    memset(command, 0, sizeof(*command));
    write->count++;
    return command;
}

static void write_release(write_t *write)
{
    if (write == NULL)
        return;
    for (uint32_t i = 0; i < write->count; i++) {
        command_t *command = &write->commands[i];
        for (int j = 0; j < command->count; j++)
            free(command->words[j]);
        free(command->words);
    }
    free(write->commands);
    place_release(write->place);
    free(write);
}

/* what has changed; every minute all markets, to find out if Redis has lost
 * writes. NULL if there is nothing */
static write_t *make_write(void)
{
    double now = nw_loop_now();
    bool all = (int64_t)now / 60 != all_minute;
    write_t *write = calloc(1, sizeof(write_t));
    if (write == NULL)
        no_memory();
    json_writer json;
    json_writer_init(&json, 0);
    market_t *market = NULL;
    while ((market = market_next(market)) != NULL) {
        /* the script has to have the ticker of its last trade */
        if (market_update_ticker(market, now) < 0)
            no_memory();
        if (!all && !market_changed(market))
            continue;
        make_command(next_command(write), market, &json);
        market_clear_changed(market);
    }
    json_writer_clear(&json);
    all_minute = (int64_t)now / 60;
    if (write->count == 0) {
        write_release(write);
        return NULL;
    }
    write->place = consumer_place();
    if (write->place == NULL)
        no_memory();
    write->start = nw_loop_monotonic();
    return write;
}

/*
 * The write: sent, and answered.
 */

static void on_retry(nw_timer *timer, void *privdata);

/* the write again, in RETRY_INTERVAL. The timer is set each time: one that has
 * fired would go on with what is left, which is nothing */
static void start_retry(void)
{
    writing->failures++;
    nw_timer_set(&retry_timer, RETRY_INTERVAL, false, on_retry, NULL);
    nw_timer_start(&retry_timer);
}

/* an error that no retry on this connection makes good */
static bool is_hopeless(const as_redis_reply *reply)
{
    for (uint32_t i = 0; i < reply->count; i++) {
        const redisReply *answer = reply->replies[i];
        if (answer->type == REDIS_REPLY_ERROR && strncmp(answer->str, CONFLICT, strlen(CONFLICT)) == 0) {
            log_fatal("market of key %s: %s: another writer runs, or Redis has lost writes",
                    writing->commands[i].words[3], answer->str);
            return true;
        }
        if (answer->type == REDIS_REPLY_ERROR && strstr(answer->str, READ_ONLY) != NULL) {
            log_fatal("Redis takes no writes, it is no longer the primary: %s", answer->str);
            return true;
        }
    }
    return false;
}

static void log_written(void)
{
    double seconds = nw_loop_monotonic() - writing->start;
    if (writing->failures > 0)
        log_info("%u markets written, %.1f s and %u failures later", writing->count, seconds, writing->failures);
    else if (seconds >= SLOW_WRITE)
        log_warn("slow: %u markets written in %.3f s", writing->count, seconds);
    else
        log_debug("%u markets written in %.3f s", writing->count, seconds);
}

static void on_written(as_redis_reply *reply, void *privdata)
{
    switch (reply->status) {
    case AS_REDIS_OK:
        log_written();
        consumer_place_written(writing->place);
        writing->place = NULL;
        write_release(writing);
        writing = NULL;
        consumer_continue();
        break;
    case AS_REDIS_ERROR:
        if (is_hopeless(reply)) {
            fail_once();
            break;
        }
        /* fall through */
    case AS_REDIS_CONN_LOST:
    case AS_REDIS_TIMEOUT:
        log_error("%u markets not written, sent again in %.0f s: %s", writing->count, RETRY_INTERVAL, reply->message);
        start_retry();
        break;
    case AS_REDIS_SHUTDOWN:
        break;
    }
}

static void send_write(void)
{
    as_redis_batch *batch = as_redis_batch_new();
    if (batch == NULL)
        no_memory();
    for (uint32_t i = 0; i < writing->count; i++) {
        const command_t *command = &writing->commands[i];
        if (as_redis_batch_add_argv(batch, command->count, (const char **)command->words, NULL) < 0)
            no_memory();
    }
    if (as_redis_batch_send(pool, batch, on_written, NULL) < 0) {
        /* no connection is up: the log has it (on_redis_error) */
        start_retry();
    }
}

static void on_retry(nw_timer *timer, void *privdata)
{
    send_write();
}

void redis_flush(void)
{
    if (writing != NULL || failed || !loaded)
        return;
    writing = make_write();
    if (writing != NULL)
        send_write();
}

bool redis_idle(void)
{
    if (writing != NULL)
        return false;
    const market_t *market = NULL;
    while ((market = market_next(market)) != NULL) {
        if (market_changed(market))
            return false;
    }
    return true;
}

/*
 * The start: what Redis has.
 */

static int get_bar(const redisReply *answer, size_t i, kline_bar *bar)
{
    return kline_bar_parse(bar, answer->element[i]->str, answer->element[i]->len);
}

/* every bar of an answer, to its place in the market */
static int load_current(market_t *market, kline_stored stored, const redisReply *answer)
{
    for (size_t i = 0; i < answer->elements; i++) {
        kline_bar bar;
        ERR_RET_LN(get_bar(answer, i, &bar));
        market_load_current(market, stored, &bar);
    }
    return 0;
}

/* the bars of an answer into the window */
static int load_window(market_t *market, const redisReply *answer)
{
    for (size_t i = 0; i < answer->elements; i++) {
        kline_bar bar;
        ERR_RET_LN(get_bar(answer, i, &bar));
        ERR_RET_LN(window_add(&market->window, &bar));
    }
    return 0;
}

/* the answers of load_market, in their order */
static int load_answers(market_t *market, const as_redis_reply *reply)
{
    redisReply **answers = reply->replies;
    if (answers[0]->type != REDIS_REPLY_STRING)
        return -1;
    market->last_id = strtoull(answers[0]->str, NULL, 10);
    market->stored_id = market->last_id;
    for (int i = 0; i < KLINE_STORED_COUNT; i++) {
        if (load_current(market, i, answers[1 + i]) < 0)
            return -1;
    }
    /* the newest bar is never dropped */
    if (market->series[KLINE_1S].current.start == 0)
        return -1;
    ERR_RET_LN(load_window(market, answers[1 + KLINE_STORED_COUNT]));
    ERR_RET_LN(load_window(market, answers[1 + KLINE_STORED_COUNT + 1]));
    return 0;
}

/* all is there: the writes begin */
static void end_load(void)
{
    loaded = true;
    log_info("the markets are read, in %.1f s", nw_loop_monotonic() - load_start);
    on_load_done();
}

static void load_more(void);

static void on_market(as_redis_reply *reply, void *privdata)
{
    market_t *market = privdata;
    if (reply->status == AS_REDIS_SHUTDOWN)
        return;
    if (reply->status != AS_REDIS_OK) {
        log_fatal("market %u can't be read: %s", market->id, reply->message);
        fail_once();
        return;
    }
    if (load_answers(market, reply) < 0) {
        log_fatal("market %u: what Redis has is not what this program writes", market->id);
        fail_once();
        return;
    }
    loading--;
    load_more();
}

/* last_id, the last bar of each stored interval, and for the ticker the bars
 * of a second of the last 24 hours, from a whole minute on, and the bar of a
 * minute before them: its close is the price that they begin at */
static int load_market(market_t *market)
{
    char key[KLINE_KEY_SIZE];
    as_redis_batch *batch = as_redis_batch_new();
    if (batch == NULL)
        return -1;
    kline_key(key, sizeof(key), market->id, "last_id");
    as_redis_batch_add(batch, "GET %s", key);
    for (int i = 0; i < KLINE_STORED_COUNT; i++) {
        kline_key(key, sizeof(key), market->id, kline_intervals[i].name);
        as_redis_batch_add(batch, "ZREVRANGE %s 0 0", key);
    }
    kline_key(key, sizeof(key), market->id, kline_intervals[KLINE_1M].name);
    long long start = (long long)nw_loop_now() / 60 * 60 - 86400;
    as_redis_batch_add(batch, "ZREVRANGEBYSCORE %s (%lld -inf LIMIT 0 1", key, start);
    kline_key(key, sizeof(key), market->id, kline_intervals[KLINE_1S].name);
    as_redis_batch_add(batch, "ZRANGEBYSCORE %s %lld +inf", key, start);
    return as_redis_batch_send(pool, batch, on_market, market);
}

/* the next markets, LOAD_COUNT at once: the bars of a second of all of them
 * may be some GB */
static void load_more(void)
{
    while (loading < LOAD_COUNT) {
        market_t *market = market_next(load_last);
        if (market == NULL)
            break;
        if (load_market(market) < 0) {
            log_fatal("market %u can't be read", market->id);
            fail_once();
            return;
        }
        load_last = market;
        loading++;
    }
    if (loading == 0)
        end_load();
}

/* the markets there are: each has a ticker */
static void on_market_ids(as_redis_reply *reply, void *privdata)
{
    if (reply->status == AS_REDIS_SHUTDOWN)
        return;
    if (reply->status != AS_REDIS_OK) {
        log_fatal("the markets can't be read: %s", reply->message);
        fail_once();
        return;
    }
    const redisReply *ids = reply->reply;
    log_info("Redis has %zu markets", ids->elements);
    load_start = nw_loop_monotonic();
    for (size_t i = 0; i < ids->elements; i++) {
        if (market_get((uint32_t)strtoul(ids->element[i]->str, NULL, 10)) == NULL) {
            log_fatal("market %s can't be read", ids->element[i]->str);
            fail_once();
            return;
        }
    }
    load_more();
}

static void on_redis_error(const char *message)
{
    log_error("redis: %s", message);
}

int init_redis(void (*on_loaded)(void), void (*on_failed)(void))
{
    on_load_done = on_loaded;
    on_fail = on_failed;
    settings.redis.on_error = on_redis_error;
    pool = as_redis_create(&settings.redis);
    if (pool == NULL)
        return -1;
    return as_redis_command(pool, on_market_ids, NULL, "HKEYS %s", KLINE_TICKERS_KEY);
}

void fini_redis(void)
{
    nw_timer_stop(&retry_timer);
    as_redis_release(pool);
    if (writing != NULL)
        log_warn("%u markets were sent and not told written", writing->count);
    write_release(writing);
    writing = NULL;
}
