/*
 * The results of kline.query, kept for a moment.
 *
 * Most queries are for the last bars of a few markets. The writer writes once
 * a second, so that asking Redis more often gives nothing new, and most of
 * the work is to merge the bars and to write them as JSON: so the text of the
 * result is kept, for settings.kline_cache. The queries that come while a
 * range is read wait for the same answer.
 *
 * A result is known by its market, its interval and its first and last bar.
 * Queries whose end_time is not the same, but in the same bar, have the same
 * result.
 *
 * All are kept for the same time, so the one that was read first is the first
 * to go: the results are in a list in the order they were read. The old ones
 * go when the next query comes.
 *
 * Each worker thread has its own.
 */

# include <stdbool.h>
# include <stdlib.h>
# include <string.h>

# include "kr_answer.h"
# include "kr_config.h"
# include "kr_kline.h"
# include "nw_loop.h"
# include "ut_define.h"
# include "ut_dict.h"
# include "ut_kline.h"

/* bytes of the results that a thread keeps: 1000 bars are 90 KB */
# define KEPT_SIZE_MAX  (64 << 20)

/* a query that waits for a result */
typedef struct kline_waiter {
    kline_callback       callback;
    void                *privdata;
    struct kline_waiter *next;
} kline_waiter;

typedef struct kline_result {
    uint32_t             market_id;
    bar_range            range;
    kline_waiter        *waiters;       /* while it is read */
    char                *text;          /* NULL until it is */
    size_t               size;
    double               read_time;     /* nw_loop_monotonic() */
    struct kline_result *next;          /* the one that was read after it */
} kline_result;

static __thread as_redis_pool *redis;
static __thread dict_t        *results;     /* a result is its own key */
static __thread kline_result  *oldest;      /* of those that are read */
static __thread kline_result  *newest;
static __thread size_t         kept_size;   /* of their texts */
static __thread json_writer    result_json;

/*
 * The table.
 */

static uint32_t result_hash(const void *key)
{
    const kline_result *result = key;
    uint32_t hash = dict_hash_u32(result->market_id);
    hash = hash * 31 + dict_hash_u64((uintptr_t)result->range.interval);
    hash = hash * 31 + dict_hash_u64((uint64_t)result->range.first);
    hash = hash * 31 + dict_hash_u64((uint64_t)result->range.last);
    return hash;
}

static int result_compare(const void *key1, const void *key2)
{
    const kline_result *result1 = key1;
    const kline_result *result2 = key2;
    if (result1->market_id != result2->market_id)
        return 1;
    if (result1->range.interval != result2->range.interval)
        return 1;
    if (result1->range.first != result2->range.first)
        return 1;
    return result1->range.last != result2->range.last;
}

static void result_free(void *val)
{
    kline_result *result = val;
    free(result->text);
    free(result);
}

static void keep_result(kline_result *result)
{
    if (newest != NULL)
        newest->next = result;
    else
        oldest = result;
    newest = result;
    kept_size += result->size;
}

static void drop_oldest(void)
{
    kline_result *result = oldest;
    oldest = result->next;
    if (oldest == NULL)
        newest = NULL;
    kept_size -= result->size;
    dict_delete(results, result);
}

static void drop_old(void)
{
    double now = nw_loop_monotonic();
    while (oldest != NULL && now - oldest->read_time >= settings.kline_cache)
        drop_oldest();
    while (kept_size > KEPT_SIZE_MAX)
        drop_oldest();
}

/* one that is not read yet. NULL without memory */
static kline_result *make_result(const kline_result *key)
{
    kline_result *result = calloc(1, sizeof(kline_result));
    if (result == NULL)
        return NULL;
    result->market_id = key->market_id;
    result->range = key->range;
    if (dict_add(results, result, result) == NULL) {
        free(result);
        return NULL;
    }
    return result;
}

/*
 * The read.
 */

/* {"last_id", "bars": [...]}. exec: last_id, the bar before the range, those
 * in it. -1 if they are not what the writer writes */
static int put_result(json_writer *json, const bar_range *range, const redisReply *exec)
{
    if (exec->type != REDIS_REPLY_ARRAY || exec->elements != 3)
        return -1;
    int64_t kept_from = 0;
    int64_t keep = kline_intervals[range->interval->stored].keep;
    if (keep > 0)
        kept_from = (int64_t)nw_loop_now() - keep;
    json_begin_obj(json);
    answer_put_last_id(json, exec->element[0]);
    json_put_key(json, "bars");
    if (range_put_bars(range, exec->element[1], exec->element[2], kept_from, json) < 0)
        return -1;
    json_end_obj(json);
    return 0;
}

/* 0, or the code of the error */
static int read_result(kline_result *result, const redisReply *exec)
{
    json_writer *json = &result_json;
    json_writer_reset(json);
    if (put_result(json, &result->range, exec) < 0) {
        log_error("market %u, bars of %s: what Redis has is not what the writer writes", result->market_id,
                result->range.interval->name);
        return ERR_INTERNAL;
    }
    size_t size;
    const char *text = json_writer_data(json, &size);
    if (text != NULL)
        result->text = malloc(size);
    if (result->text == NULL) {
        log_error("market %u, bars of %s: no memory", result->market_id, result->range.interval->name);
        return ERR_INTERNAL;
    }
    memcpy(result->text, text, size);
    result->size = size;
    result->read_time = nw_loop_monotonic();
    return 0;
}

static void tell_waiters(kline_result *result, int code)
{
    kline_waiter *waiter = result->waiters;
    result->waiters = NULL;
    while (waiter != NULL) {
        kline_waiter *next = waiter->next;
        waiter->callback(code, result->text, result->size, waiter->privdata);
        free(waiter);
        waiter = next;
    }
}

static void on_answer(as_redis_reply *reply, void *privdata)
{
    kline_result *result = privdata;
    int code = answer_code(reply->status);
    if (code == 0)
        code = read_result(result, reply->reply);
    tell_waiters(result, code);
    if (code == 0)
        keep_result(result);
    else
        dict_delete(results, result);
}

/* last_id and the bars in one transaction: so they agree. With them the last
 * bar before the range, whose close fills a gap at its start */
static int send_read(kline_result *result)
{
    const bar_range *range = &result->range;
    char id_key[KLINE_KEY_SIZE];
    char key[KLINE_KEY_SIZE];
    kline_key(id_key, sizeof(id_key), result->market_id, "last_id");
    kline_key(key, sizeof(key), result->market_id, kline_intervals[range->interval->stored].name);
    long long first = range->first;
    long long end = interval_move(range->interval, range->last, 1);
    as_redis_batch *batch = as_redis_batch_new();
    if (batch == NULL)
        return -1;
    as_redis_batch_add(batch, "MULTI");
    as_redis_batch_add(batch, "GET %s", id_key);
    as_redis_batch_add(batch, "ZREVRANGEBYSCORE %s (%lld -inf LIMIT 0 1", key, first);
    as_redis_batch_add(batch, "ZRANGEBYSCORE %s %lld (%lld", key, first, end);
    as_redis_batch_add(batch, "EXEC");
    return as_redis_batch_send(redis, batch, on_answer, result);
}

/* a result that is there, or is being read; NULL if it can't be */
static kline_result *find_or_read(uint32_t market_id, const bar_range *range)
{
    kline_result key;
    key.market_id = market_id;
    key.range = *range;
    dict_entry *entry = dict_find(results, &key);
    if (entry != NULL)
        return entry->val;
    kline_result *result = make_result(&key);
    if (result == NULL)
        return NULL;
    if (send_read(result) < 0) {
        dict_delete(results, result);
        return NULL;
    }
    return result;
}

int kline_get(uint32_t market_id, const bar_range *range, kline_callback callback, void *privdata)
{
    drop_old();
    kline_waiter *waiter = malloc(sizeof(kline_waiter));
    if (waiter == NULL)
        return -1;
    kline_result *result = find_or_read(market_id, range);
    if (result == NULL) {
        free(waiter);
        return -1;
    }
    if (result->text != NULL) {
        free(waiter);
        callback(0, result->text, result->size, privdata);
        return 0;
    }
    waiter->callback = callback;
    waiter->privdata = privdata;
    waiter->next = result->waiters;
    result->waiters = waiter;
    return 0;
}

/*
 * Start and stop.
 */

int kline_thread_start(as_redis_pool *pool)
{
    dict_types type;
    memset(&type, 0, sizeof(type));
    type.hash_function = result_hash;
    type.key_compare = result_compare;
    type.val_destructor = result_free;
    results = dict_create(&type, 64);
    if (results == NULL)
        return -1;
    redis = pool;
    json_writer_init(&result_json, 0);
    return 0;
}

void kline_thread_stop(void)
{
    if (results == NULL)
        return;
    dict_release(results);
    json_writer_clear(&result_json);
}
