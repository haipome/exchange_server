/*
 * The tickers of all markets, kept for a moment.
 *
 * Everybody asks for the same, and the writer makes them anew once a second:
 * so they are read whole, by the first query that finds them older than
 * settings.ticker_cache. The queries that come while they are read wait for
 * the same answer: Redis is asked once, however many there are.
 *
 * Each worker thread has its own.
 */

# include <stdlib.h>
# include <string.h>

# include "kr_config.h"
# include "kr_ticker.h"
# include "nw_loop.h"
# include "ut_define.h"
# include "ut_dict.h"
# include "ut_kline.h"

/* a query that waits for the tickers */
typedef struct waiter {
    ticker_callback callback;
    void           *privdata;
    struct waiter  *next;
} waiter;

static __thread as_redis_pool *redis;
static __thread dict_t        *tickers;     /* market id -> its ticker, a string; NULL before the first read */
static __thread json_writer    all_json;
static __thread double         read_time;   /* nw_loop_monotonic() when they were read last, 0 for never */
static __thread bool           reading;
static __thread waiter        *waiters;

static uint32_t id_hash(const void *key)
{
    return dict_hash_u32((uint32_t)(uintptr_t)key);
}

static int id_compare(const void *key1, const void *key2)
{
    return key1 != key2;
}

/* answer: HGETALL, market id and ticker in turn. -1 without memory */
static int keep_tickers(const redisReply *answer)
{
    dict_types type;
    memset(&type, 0, sizeof(type));
    type.hash_function = id_hash;
    type.key_compare = id_compare;
    type.val_destructor = free;
    dict_t *fresh = dict_create(&type, (uint32_t)answer->elements / 2 + 1);
    if (fresh == NULL)
        return -1;
    json_writer_reset(&all_json);
    json_begin_arr(&all_json);
    for (size_t i = 0; i + 1 < answer->elements; i += 2) {
        const redisReply *text = answer->element[i + 1];
        uintptr_t market_id = strtoul(answer->element[i]->str, NULL, 10);
        json_put_raw(&all_json, text->str, text->len);
        char *copy = strdup(text->str);
        if (copy == NULL || dict_add(fresh, (void *)market_id, copy) == NULL) {
            free(copy);
            dict_release(fresh);
            return -1;
        }
    }
    json_end_arr(&all_json);
    if (tickers != NULL)
        dict_release(tickers);
    tickers = fresh;
    read_time = nw_loop_monotonic();
    return 0;
}

/* a waiter may ask again from its callback: it is then in a new list */
static void tell_waiters(int code)
{
    waiter *list = waiters;
    waiters = NULL;
    while (list != NULL) {
        waiter *next = list->next;
        list->callback(code, list->privdata);
        free(list);
        list = next;
    }
}

static void on_tickers(as_redis_reply *reply, void *privdata)
{
    int code = 0;
    reading = false;
    switch (reply->status) {
    case AS_REDIS_OK:
        if (keep_tickers(reply->reply) < 0) {
            log_error("no memory for the tickers");
            code = ERR_INTERNAL;
        }
        break;
    case AS_REDIS_ERROR:
        code = ERR_INTERNAL;
        break;
    case AS_REDIS_CONN_LOST:
        code = ERR_SERVICE_UNAVAILABLE;
        break;
    case AS_REDIS_TIMEOUT:
        code = ERR_SERVICE_TIMEOUT;
        break;
    case AS_REDIS_SHUTDOWN:
        code = -1;
        break;
    }
    tell_waiters(code);
}

int ticker_refresh(ticker_callback callback, void *privdata)
{
    if (read_time != 0 && nw_loop_monotonic() - read_time < settings.ticker_cache)
        return 1;
    waiter *w = malloc(sizeof(waiter));
    if (w == NULL)
        return -1;
    if (!reading) {
        if (as_redis_command(redis, on_tickers, NULL, "HGETALL %s", KLINE_TICKERS_KEY) < 0) {
            free(w);
            return -1;
        }
        reading = true;
    }
    w->callback = callback;
    w->privdata = privdata;
    w->next = waiters;
    waiters = w;
    return 0;
}

const char *ticker_of(uint32_t market_id)
{
    dict_entry *entry = dict_find(tickers, (void *)(uintptr_t)market_id);
    if (entry == NULL)
        return NULL;
    return entry->val;
}

const char *ticker_all(size_t *size)
{
    return json_writer_data(&all_json, size);
}

void ticker_thread_start(as_redis_pool *pool)
{
    redis = pool;
    json_writer_init(&all_json, 0);
}

void ticker_thread_stop(void)
{
    if (tickers != NULL)
        dict_release(tickers);
    json_writer_clear(&all_json);
}
