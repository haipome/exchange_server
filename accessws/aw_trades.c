/*
 * The trades: from Kafka, every one of them, as clients build the last bar
 * of a K-line from them. Those of a market are gathered for
 * trades_interval, and go out as one message.
 *
 * Every accessws reads all trades (a broadcast consumer), from the time it
 * starts on: a client has the ones before from kline.trades.
 *
 * It runs on the main thread, and the threads of librdkafka behind it.
 */

# include <inttypes.h>
# include <stdlib.h>
# include <string.h>

# include "as_kafka.h"
# include "aw_config.h"
# include "aw_server.h"
# include "aw_topic.h"
# include "aw_trades.h"
# include "nw_timer.h"
# include "ut_misc.h"

/* the trades of a market that wait for the next message */
typedef struct market_trades {
    json_writer json;               /* the message, begun, if count > 0 */
    uint32_t    count;
    uint64_t    version;            /* of the last message: how many there were */
} market_trades;

static as_kafka_consumer *consumer;
static nw_timer           send_timer;
static market_trades     *markets;  /* by the index of the market in the topics */

/* what of a trade goes to clients */
typedef struct trade_t {
    uint64_t    id;
    double      time;
    uint64_t    market_id;
    int64_t     side;               /* of the taker */
    const char *price;
    const char *amount;
} trade_t;

/* the fields are in matchengine/README.md, "Reply and output fields" */
static int read_trade(const json_val *msg, trade_t *trade)
{
    ERR_RET_LN(json_obj_get_uint(msg, "i", &trade->id));
    ERR_RET_LN(json_obj_get_real(msg, "t", &trade->time));
    ERR_RET_LN(json_obj_get_uint(msg, "mi", &trade->market_id));
    ERR_RET_LN(json_obj_get_int(msg, "ts", &trade->side));
    ERR_RET_LN(json_obj_get_str(msg, "p", &trade->price));
    ERR_RET_LN(json_obj_get_str(msg, "q", &trade->amount));
    return 0;
}

/* {"id": null, "method": "trades.update", "params": [market, [trade, ...]]},
 * the oldest first */
static void add_trade(market_trades *market, const trade_t *trade)
{
    json_writer *json = &market->json;
    if (market->count == 0) {
        json_writer_reset(json);
        json_begin_obj(json);
        json_add_null(json, "id");
        json_add_str(json, "method", "trades.update");
        json_add_arr(json, "params");
        json_put_uint(json, trade->market_id);
        json_begin_arr(json);
    }
    market->count++;
    json_begin_obj(json);
    json_add_uint(json, "id", trade->id);
    json_add_real(json, "time", trade->time);
    json_add_int(json, "side", trade->side);
    json_add_str(json, "price", trade->price);
    json_add_str(json, "amount", trade->amount);
    json_end_obj(json);
}

static void send_trades(market_trades *market, uint32_t topic)
{
    json_writer *json = &market->json;
    json_end_arr(json);
    json_end_arr(json);
    json_end_obj(json);
    market->count = 0;
    message_t message;
    memset(&message, 0, sizeof(message));
    message.topic = topic;
    message.prev_version = market->version;
    message.version = market->version + 1;
    message.update = json_writer_data(json, &message.update_size);
    if (message.update == NULL) {
        log_error("no memory for the trades of a market");
        return;
    }
    market->version++;
    server_publish(&message);
}

static void on_send(nw_timer *timer, void *privdata)
{
    for (uint32_t i = 0; i < topic_market_count(); i++) {
        if (markets[i].count > 0)
            send_trades(&markets[i], topic_market_at(i)->trades);
    }
}

static void on_message(as_kafka_consumer *c, as_kafka_record *record)
{
    json_val *msg = json_parse(record->value, record->value_size, 0, NULL);
    trade_t trade;
    if (read_trade(msg, &trade) < 0) {
        log_error("%s, partition %d, offset %"PRId64": not a trade of the engine", record->topic, record->partition,
                record->offset);
        json_free(msg);
        return;
    }
    const market_topics *market = NULL;
    if (trade.market_id <= UINT32_MAX)
        market = topic_find_market((uint32_t)trade.market_id);
    if (market != NULL && topic_used(market->trades))
        add_trade(&markets[market - topic_market_at(0)], &trade);
    json_free(msg);
}

static void on_error(const char *message)
{
    log_error("%s", message);
}

int init_trades(void)
{
    markets = calloc(topic_market_count() + 1, sizeof(market_trades));
    if (markets == NULL)
        return -1;
    for (uint32_t i = 0; i < topic_market_count(); i++)
        json_writer_init(&markets[i].json, 0);

    as_kafka_consumer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = settings.kafka_brokers;
    cfg.on_message = on_message;
    cfg.on_error = on_error;
    consumer = as_kafka_consumer_create(&cfg, NULL);
    if (consumer == NULL)
        return -1;
    const char *topics[] = { settings.kafka_topic };
    if (as_kafka_subscribe(consumer, topics, 1) < 0)
        return -1;
    nw_timer_set(&send_timer, settings.trades_interval, true, on_send, NULL);
    nw_timer_start(&send_timer);
    return 0;
}

void fini_trades(void)
{
    if (consumer == NULL)
        return;
    nw_timer_stop(&send_timer);
    as_kafka_consumer_release(consumer);
    for (uint32_t i = 0; i < topic_market_count(); i++)
        json_writer_clear(&markets[i].json);
    free(markets);
}
