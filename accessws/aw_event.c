/*
 * The events of the engine, from Kafka.
 *
 * The trades, every one of them, as clients build the last bar of a K-line
 * from them: those of a market are gathered for trades_interval, and go out as
 * one message. Each trade also goes to its two users, and each finished order
 * to its user (aw_private.c), with the fields that the history has for them.
 *
 * Every accessws reads all events (a broadcast consumer), from the time it
 * starts on: a client has the ones before from HTTP (trade.query, trade.query_user, order.finished).
 *
 * It runs on the main thread, and the threads of librdkafka behind it.
 */

# include <inttypes.h>
# include <stdlib.h>
# include <string.h>

# include "aw_config.h"
# include "aw_event.h"
# include "aw_private.h"
# include "aw_server.h"
# include "aw_topic.h"
# include "nw_timer.h"
# include "ut_define.h"
# include "ut_misc.h"

/* the trades of a market that wait for the next message */
typedef struct market_trades {
    json_writer json;               /* the message, begun, if count > 0 */
    uint32_t    count;
    uint64_t    version;            /* of the last message: how many there were */
} market_trades;

/* what of a trade goes to clients */
typedef struct trade_t {
    uint64_t    id;
    double      time;
    uint64_t    market_id;
    int64_t     side;               /* of the taker */
    const char *price;
    const char *amount;
} trade_t;

/* what a side of a trade has for itself: the keys of the message */
typedef struct side_keys {
    int         side;
    const char *user;
    const char *order;
    const char *fee;
    const char *fee_asset;
} side_keys;

static const side_keys ask_keys = { MARKET_ORDER_SIDE_ASK, "au", "ao", "af", "afi" };
static const side_keys bid_keys = { MARKET_ORDER_SIDE_BID, "bu", "bo", "bf", "bfi" };

static as_kafka_consumer *consumer;
static nw_timer           send_timer;
static market_trades     *markets;  /* by the index of the market in the topics */
static json_writer        user_json;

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

/* {"id": null, "method": "trade.notify", "params": [market, [trade, ...]]},
 * the oldest first */
static void add_trade(market_trades *market, const trade_t *trade)
{
    json_writer *json = &market->json;
    if (market->count == 0) {
        json_writer_reset(json);
        json_begin_obj(json);
        json_add_null(json, "id");
        json_add_str(json, "method", "trade.notify");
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
    private_flush();
}

/*
 * For the users.
 */

/* {"id": null, "method": method, "params": [{ */
static void begin_message(json_writer *json, const char *method)
{
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_null(json, "id");
    json_add_str(json, "method", method);
    json_add_arr(json, "params");
    json_begin_obj(json);
}

static void end_message(json_writer *json)
{
    json_end_obj(json);
    json_end_arr(json);
    json_end_obj(json);
}

/* the trade for one of its users, as trade.query_user has it */
static void send_user_trade(const json_val *msg, const trade_t *trade, const side_keys *keys)
{
    uint64_t user_id;
    if (json_obj_get_uint(msg, keys->user, &user_id) < 0)
        return;
    int role = TRADE_ROLE_MAKER;
    if (trade->side == keys->side)
        role = TRADE_ROLE_TAKER;
    json_writer *json = &user_json;
    begin_message(json, "trade.notify_user");
    json_add_uint(json, "id", trade->id);
    json_add_real(json, "time", trade->time);
    json_add_uint(json, "market_id", trade->market_id);
    json_add_int(json, "side", keys->side);
    json_add_int(json, "role", role);
    json_add_val(json, "order_id", json_obj_get(msg, keys->order));
    json_add_str(json, "price", trade->price);
    json_add_str(json, "amount", trade->amount);
    json_add_val(json, "money", json_obj_get(msg, "mn"));
    json_add_val(json, "fee", json_obj_get(msg, keys->fee));
    json_add_val(json, "fee_asset_id", json_obj_get(msg, keys->fee_asset));
    end_message(json);
    private_add(PRIVATE_TRADE, (uint32_t)user_id, json);
}

/* how an order ended, as order.finished has it */
static int order_finish(const json_val *msg)
{
    const char *left = json_get_str(json_obj_get(msg, "l"));
    if (left != NULL && strspn(left, "0.") == strlen(left))
        return ORDER_FINISH_FILLED;
    if (json_get_uint(json_obj_get(msg, "tp")) == MARKET_ORDER_TYPE_LIMIT)
        return ORDER_FINISH_CANCELLED;
    return ORDER_FINISH_RETURNED;
}

/* a finished order, as order.finished has it */
static void send_user_order(const json_val *msg, uint32_t user_id)
{
    json_writer *json = &user_json;
    begin_message(json, "order.notify");
    json_add_val(json, "id", json_obj_get(msg, "i"));
    json_add_val(json, "market_id", json_obj_get(msg, "mi"));
    json_add_val(json, "type", json_obj_get(msg, "tp"));
    json_add_val(json, "side", json_obj_get(msg, "s"));
    json_add_int(json, "finish", order_finish(msg));
    json_add_val(json, "ctime", json_obj_get(msg, "ct"));
    json_add_val(json, "mtime", json_obj_get(msg, "mt"));
    json_add_val(json, "price", json_obj_get(msg, "p"));
    json_add_val(json, "amount", json_obj_get(msg, "q"));
    json_add_val(json, "filled_stock", json_obj_get(msg, "fs"));
    json_add_val(json, "filled_money", json_obj_get(msg, "fm"));
    json_add_val(json, "money_fee", json_obj_get(msg, "mf"));
    json_add_val(json, "stock_fee", json_obj_get(msg, "sf"));
    json_add_val(json, "source", json_obj_get(msg, "src"));
    end_message(json);
    private_add(PRIVATE_ORDER, user_id, json);
}

/*
 * The consumer.
 */

static int on_trade(const json_val *msg)
{
    trade_t trade;
    ERR_RET_LN(read_trade(msg, &trade));
    const market_topics *market = NULL;
    if (trade.market_id <= UINT32_MAX)
        market = topic_find_market((uint32_t)trade.market_id);
    if (market != NULL && topic_used(market->trades))
        add_trade(&markets[market - topic_market_at(0)], &trade);
    if (topic_used(topic_private(PRIVATE_TRADE))) {
        send_user_trade(msg, &trade, &ask_keys);
        send_user_trade(msg, &trade, &bid_keys);
    }
    return 0;
}

static int on_order(const json_val *msg)
{
    uint64_t user_id;
    ERR_RET_LN(json_obj_get_uint(msg, "u", &user_id));
    if (topic_used(topic_private(PRIVATE_ORDER)))
        send_user_order(msg, (uint32_t)user_id);
    return 0;
}

static void on_message(as_kafka_consumer *c, as_kafka_record *record)
{
    log_trace("%s, partition %d, offset %"PRId64": %.*s", record->topic, record->partition, record->offset,
            (int)record->value_size, (const char *)record->value);
    json_val *msg = json_parse(record->value, record->value_size, 0, NULL);
    int ret;
    if (strcmp(record->topic, KAFKA_TOPIC_TRADES) == 0)
        ret = on_trade(msg);
    else
        ret = on_order(msg);
    if (ret < 0)
        log_error("%s, partition %d, offset %"PRId64": not an event of the engine", record->topic, record->partition,
                record->offset);
    json_free(msg);
}

static void on_error(const char *message)
{
    log_error("%s", message);
}

int init_event(void)
{
    markets = calloc(topic_market_count() + 1, sizeof(market_trades));
    if (markets == NULL)
        return -1;
    for (uint32_t i = 0; i < topic_market_count(); i++)
        json_writer_init(&markets[i].json, 0);
    json_writer_init(&user_json, 0);

    as_kafka_consumer_cfg cfg = settings.kafka;
    cfg.on_message = on_message;
    cfg.on_error = on_error;
    consumer = as_kafka_consumer_create(&cfg, NULL);
    if (consumer == NULL)
        return -1;
    const char *topics[] = { KAFKA_TOPIC_TRADES, KAFKA_TOPIC_ORDERS };
    if (as_kafka_subscribe(consumer, topics, 2) < 0)
        return -1;
    nw_timer_set(&send_timer, settings.trades_interval, true, on_send, NULL);
    nw_timer_start(&send_timer);
    return 0;
}

void fini_event(void)
{
    if (consumer == NULL)
        return;
    nw_timer_stop(&send_timer);
    as_kafka_consumer_release(consumer);
    for (uint32_t i = 0; i < topic_market_count(); i++)
        json_writer_clear(&markets[i].json);
    json_writer_clear(&user_json);
    free(markets);
}
