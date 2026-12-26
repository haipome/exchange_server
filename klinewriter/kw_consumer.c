/*
 * The consumer: the trades of the engine, from Kafka, the only member of its
 * group.
 *
 * A place is acked only when Redis has had it for ack_delay seconds. Redis
 * can lose its last writes, when it is restarted or a replica takes its
 * place; the writer finds that out within a minute (kw_redis.c), and starts
 * again from what Redis has. The trades that are missing there are then still
 * to come from Kafka. Those that are not missing come again too, and are
 * passed over by their ids (kw_market.c).
 *
 * It runs on the main thread, and the threads of librdkafka behind it.
 */

# include <inttypes.h>
# include <stdbool.h>
# include <stdlib.h>
# include <string.h>

# include "kw_config.h"
# include "kw_consumer.h"
# include "kw_market.h"
# include "kw_redis.h"
# include "ut_define.h"
# include "ut_misc.h"

/* closed bars that wait for Redis, at which Kafka is not read on: when many
 * trades are caught up with, and Redis is slow or away */
# define WAITING_BARS_MAX   50000

static as_kafka_consumer *consumer;
static void             (*on_bad_message)(void);
static bool               stopped;
static place_t            place;            /* what is counted */
static place_t           *waiting_place;    /* the next to be acked: Redis has it since waiting_since */
static double             waiting_since;

/*
 * The trades.
 */

static int get_dec(const json_val *msg, const char *key, dec_t *out)
{
    const char *text;
    ERR_RET_LN(json_obj_get_str(msg, key, &text));
    ERR_RET_LN(dec_from_str_auto(out, text));
    return 0;
}

static int get_uint32(const json_val *msg, const char *key, uint32_t *out)
{
    uint64_t value;
    ERR_RET_LN(json_obj_get_uint(msg, key, &value));
    if (value > UINT32_MAX)
        return -1;
    *out = (uint32_t)value;
    return 0;
}

/* the fields are in matchengine/README.md, "Reply and output fields" */
static int read_trade(const json_val *msg, trade_t *trade, uint32_t *market_id)
{
    ERR_RET_LN(json_obj_get_uint(msg, "i", &trade->id));
    ERR_RET_LN(json_obj_get_real(msg, "t", &trade->time));
    ERR_RET_LN(get_uint32(msg, "mi", market_id));
    ERR_RET_LN(get_uint32(msg, "ts", &trade->side));
    ERR_RET_LN(get_dec(msg, "p", &trade->price));
    ERR_RET_LN(get_dec(msg, "q", &trade->amount));
    ERR_RET_LN(get_dec(msg, "mn", &trade->money));
    if (!(trade->time > 86400 && trade->time < 1e11))
        return -1;
    if (trade->side != MARKET_ORDER_SIDE_ASK && trade->side != MARKET_ORDER_SIDE_BID)
        return -1;
    if (dec_sign(trade->price) <= 0)
        return -1;
    return 0;
}

static int count_trade(const char *data, size_t size)
{
    json_val *msg = json_parse(data, size, 0, NULL);
    trade_t trade;
    uint32_t market_id;
    int ret = -1;
    if (json_is_obj(msg))
        ret = read_trade(msg, &trade, &market_id);
    json_free(msg);
    if (ret < 0)
        return -1;
    market_t *market = market_get(market_id);
    if (market == NULL)
        return -1;
    if (market->last_id == 0)
        log_info("market %u: its first trade, %"PRIu64, market_id, trade.id);
    if (trade.id <= market->last_id)
        log_trace("market %u, trade %"PRIu64": counted already", market_id, trade.id);
    if (market_add_trade(market, &trade) < 0) {
        /* some of its bars may have the trade and others not, and are not to
         * be written so */
        log_fatal("market %u, trade %"PRIu64": no memory, or a sum that does not fit", market_id, trade.id);
        nw_log_flush();
        abort();
    }
    return 0;
}

/*
 * The place.
 */

static int place_set(int32_t partition, int64_t offset)
{
    if (partition >= place.count) {
        int64_t *offsets = realloc(place.offsets, (partition + 1) * sizeof(int64_t));
        if (offsets == NULL)
            return -1;
        for (int32_t i = place.count; i <= partition; i++)
            offsets[i] = -1;
        place.offsets = offsets;
        place.count = partition + 1;
    }
    if (place.offsets[partition] < 0)
        log_info("%s: partition %d is read from offset %"PRId64, KAFKA_TOPIC_TRADES, partition, offset);
    place.offsets[partition] = offset;
    return 0;
}

place_t *consumer_place(void)
{
    place_t *copy = calloc(1, sizeof(place_t));
    if (copy == NULL)
        return NULL;
    if (place.count == 0)
        return copy;
    size_t size = place.count * sizeof(int64_t);
    copy->offsets = malloc(size);
    if (copy->offsets == NULL) {
        free(copy);
        return NULL;
    }
    memcpy(copy->offsets, place.offsets, size);
    copy->count = place.count;
    return copy;
}

void place_release(place_t *p)
{
    if (p == NULL)
        return;
    free(p->offsets);
    free(p);
}

static void ack_place(const place_t *p)
{
    for (int32_t i = 0; i < p->count; i++) {
        if (p->offsets[i] >= 0)
            as_kafka_ack(consumer, KAFKA_TOPIC_TRADES, i, p->offsets[i]);
    }
}

/* one place waits at a time: the one that is written when it is acked is the
 * next. So a place waits for ack_delay at least, and twice that at most */
void consumer_place_written(place_t *p)
{
    double now = nw_loop_monotonic();
    if (waiting_place != NULL && now - waiting_since < settings.ack_delay) {
        place_release(p);
        return;
    }
    if (waiting_place != NULL)
        ack_place(waiting_place);
    place_release(waiting_place);
    waiting_place = p;
    waiting_since = now;
}

/*
 * The consumer.
 */

static void on_message(as_kafka_consumer *c, as_kafka_record *record)
{
    log_trace("%s, partition %d, offset %"PRId64": %.*s", record->topic, record->partition, record->offset,
            (int)record->value_size, (const char *)record->value);
    if (count_trade(record->value, record->value_size) < 0 || place_set(record->partition, record->offset) < 0) {
        /* the engine writes none like it: to pass over it would make wrong
         * bars and tell nobody */
        log_fatal("%s, partition %d, offset %"PRId64": not a trade of the engine, or no memory: %.*s", record->topic,
                record->partition, record->offset, (int)record->value_size, (const char *)record->value);
        consumer_stop();
        on_bad_message();
        return;
    }
    if (market_waiting_bars() < WAITING_BARS_MAX)
        return;
    redis_flush();
    if (market_waiting_bars() >= WAITING_BARS_MAX) {
        /* one is under way */
        log_warn("Redis is behind, %u bars wait for it: Kafka is not read on", market_waiting_bars());
        as_kafka_consumer_pause(c);
    }
}

static void on_error(const char *message)
{
    log_error("%s", message);
}

void consumer_continue(void)
{
    if (consumer == NULL || stopped || !consumer->paused)
        return;
    redis_flush();
    log_info("Kafka is read again");
    as_kafka_consumer_resume(consumer);
}

void consumer_stop(void)
{
    stopped = true;
    if (consumer != NULL)
        as_kafka_consumer_pause(consumer);
}

int init_consumer(void (*on_bad)(void))
{
    on_bad_message = on_bad;
    as_kafka_consumer_cfg cfg = settings.kafka;
    cfg.on_message = on_message;
    cfg.on_error = on_error;
    consumer = as_kafka_consumer_create(&cfg, NULL);
    if (consumer == NULL)
        return -1;
    const char *topics[] = { KAFKA_TOPIC_TRADES };
    return as_kafka_subscribe(consumer, topics, 1);
}

void fini_consumer(void)
{
    if (consumer != NULL)
        as_kafka_consumer_release(consumer);
    place_release(waiting_place);
    free(place.offsets);
}
