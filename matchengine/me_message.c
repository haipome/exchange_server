/*
 * The output to Kafka, see me_message.h.
 *
 * The threads, and the part of this file each one runs:
 *
 *   the writers    make the events, values only, and hand them over
 *                  (message_order, message_trade, message_balance)
 *   the output's   makes their text, and gives it to the producer of Kafka
 *                  (asnw's as_kafka), which it owns: created when the thread
 *                  starts, released when it stops. It stores how much the
 *                  producer holds after each message given and each told
 *   any thread     how much waits (message_queue_used), whether the output
 *                  is broken (message_broken), the counts of the cli
 *
 * Room: the producer never refuses a message for a full queue, as the
 * limits of librdkafka's queue are off (me_config.c sets them). The bytes
 * of the output are bounded at the entry instead, before a request is
 * taken, in four steps on three threads:
 *
 *   1. the output's    store_stats, after each message given (send_message)
 *                      and each told (on_delivered): the keys and values the
 *                      producer holds, to kafka_bytes
 *   2. any             message_queue_used: the bytes in the queue of this
 *                      thread (nw_exe_pending) plus kafka_bytes
 *   3. the main one    check_load (me_main.c), every binlog flush interval:
 *                      past MESSAGE_QUEUE_REFUSE_PCT of message_queue, sets
 *                      the flag of server_refuse_changes (me_server.c)
 *   4. the IO ones     a change (order, cancel, asset.update) seen with the
 *                      flag set is answered busy (ERR_SERVICE_BUSY); queries
 *                      go on
 *
 * The events of the requests taken before the flag still come, and fit in
 * the rest of message_queue, roughly: the text is longer than the events,
 * so the output can pass it a little. So a message is never refused for
 * room; one refused all the same breaks the output (message_broken, which
 * the IO threads answer "service unavailable").
 *
 * Off (kafka.enable false, for tests): no producer; the thread still makes
 * the text of each event, as it would for Kafka, then drops it and counts
 * it (kafka_off). The rest of the engine runs as with Kafka.
 *
 * Order: Kafka keeps the order of a partition, and the key picks the
 * partition. Trades go by market (the K-line service counts the trades of
 * a market in the order of their ids), orders and balances by user. The
 * producer is idempotent and retries for as long as MESSAGE_KAFKA_TIMEOUT:
 * a message waits for Kafka in its place, and is never sent again behind
 * those after it, nor written twice.
 */

# define _GNU_SOURCE

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <pthread.h>
# include <sched.h>
# include <unistd.h>
# include <inttypes.h>
# include <errno.h>

# include "me_message.h"
# include "me_config.h"
# include "nw_exe.h"
# include "ut_json.h"
# include "nw_log.h"
# include "as_kafka.h"
# include "ut_misc.h"
# include "ut_define.h"
# include "me_writer.h"

/* the detail of a change from outside: the tail of its request */
# define BALANCE_DETAIL_MAX ME_TASK_TAIL_MAX

/* a writer that finds the queue full yields this many times, then sleeps
 * between its tries: the output is not lost. It seldom has to: past
 * MESSAGE_QUEUE_REFUSE_PCT of the queue new changes are refused (check_load
 * in me_main.c), and what was taken before fits in the rest */
# define MESSAGE_WAIT_SPINS 1000

/* seconds a message may wait for Kafka, retries included: about the most
 * librdkafka takes (delivery.timeout.ms is an int32 of ms). It does not give
 * up on a message while Kafka is away; changes are refused once too much
 * waits (MESSAGE_QUEUE_REFUSE_PCT) */
# define MESSAGE_KAFKA_TIMEOUT  2000000.0

enum {
    EVENT_ORDER = 1,
    EVENT_TRADE,
    EVENT_BALANCE,
};

/*
 * What a writer thread hands over: values only, the text is made by the
 * thread of the output. A struct for each type of event, each starting
 * with its type; a new event is a new struct, a function that fills it and
 * one that writes its text.
 */

typedef struct order_event {
    uint32_t type;                              /* EVENT_ORDER */
    order_t  order;                             /* its market is read for its id and name */
} order_event;

typedef struct trade_event {
    uint32_t type;                              /* EVENT_TRADE */
    uint32_t taker_side;
    double   time;
    uint64_t id;
    const market_t *market;                     /* markets and assets live as long as the process */
    uint64_t ask_id, bid_id;
    uint32_t ask_user, bid_user;
    dec_t    price, amount, money;
    dec_t    ask_fee, bid_fee;
    const asset_t *ask_fee_asset;
    const asset_t *bid_fee_asset;
} trade_event;

typedef struct balance_event {
    uint32_t type;                              /* EVENT_BALANCE */
    uint32_t user_id;
    uint64_t id;                                /* from balance_id_last */
    double   time;
    const asset_t  *asset;                      /* markets and assets live as long as the process */
    char     business[BUSINESS_NAME_MAX_LEN + 1];
    uint64_t business_id;                       /* of asset.update; written only for a line without market */
    dec_t    change;
    dec_t    balance;
    const market_t *market;                     /* of a trade, NULL if not */
    uint64_t order_id;
    uint64_t trade_id;
    uint32_t detail_len;                        /* bytes of detail, of a change from outside */
    char     detail[];
} balance_event;

/* shared by the writers, atomic: see me_message.h */
uint64_t balance_id_last;

static nw_exe  *exe;
static uint64_t dropped;

/* the thread of the output only */
static as_kafka_producer *producer;

/* shared, atomic: written by the thread of the output, read by any */
static uint32_t kafka_pending;          /* given to the producer, not told yet */
static uint64_t kafka_bytes;            /* their keys and values, counted in message_queue_used */
static uint64_t kafka_off;              /* dropped as the output is off (kafka.enable) */
static uint64_t kafka_lost;             /* not written, or not known to be: an error, or the stop */
static int      broken;                 /* Kafka refused a message, or the producer had a fatal error */

void message_release(const void *ev, size_t size)
{
    for (int i = 0; i < MESSAGE_WAIT_SPINS; i++) {
        if (nw_exe_add(exe, ev, size) == 0)
            return;
        sched_yield();
    }
    log_warn("message queue full: a writer waits for the output");
    while (nw_exe_add(exe, ev, size) < 0)
        usleep(100);
}

void message_discard(void)
{
    __atomic_add_fetch(&dropped, 1, __ATOMIC_RELAXED);
}

/* on a writer, the event waits for the binlog to hold its request */
static void put(const void *ev, size_t size)
{
    if (writer_defer(WRITER_DEFER_EVENT, ev, size))
        return;
    message_release(ev, size);
}

void message_order(const order_t *order)
{
    if (exe == NULL)
        return;
    order_event ev;
    ev.type = EVENT_ORDER;
    ev.order = *order;
    put(&ev, sizeof(ev));
}

void message_trade(double time, uint64_t trade_id, const market_t *market, uint32_t taker_side,
        const order_t *ask, const order_t *bid, dec_t price, dec_t amount, dec_t money,
        dec_t ask_fee, const asset_t *ask_fee_asset, dec_t bid_fee, const asset_t *bid_fee_asset)
{
    if (exe == NULL)
        return;
    trade_event ev;
    ev.type = EVENT_TRADE;
    ev.taker_side = taker_side;
    ev.time = time;
    ev.id = trade_id;
    ev.market = market;
    ev.ask_id = ask->id;
    ev.bid_id = bid->id;
    ev.ask_user = ask->user_id;
    ev.bid_user = bid->user_id;
    ev.price = price;
    ev.amount = amount;
    ev.money = money;
    ev.ask_fee = ask_fee;
    ev.bid_fee = bid_fee;
    ev.ask_fee_asset = ask_fee_asset;
    ev.bid_fee_asset = bid_fee_asset;
    put(&ev, sizeof(ev));
}

void message_balance(const balance_line *line)
{
    if (exe == NULL)
        return;
    if (line->user_id == SYSTEM_USER)
        return;
    size_t len = 0;
    if (line->detail != NULL)
        len = strlen(line->detail);
    if (len > BALANCE_DETAIL_MAX)
        len = 0;    /* checked at the entry: should not happen */

    char buf[sizeof(balance_event) + BALANCE_DETAIL_MAX];
    balance_event *ev = (balance_event *)buf;
    ev->type = EVENT_BALANCE;
    ev->user_id = line->user_id;
    ev->id = __atomic_add_fetch(&balance_id_last, 1, __ATOMIC_RELAXED);
    ev->time = line->time;
    ev->asset = line->asset;
    sstrncpy(ev->business, line->business, sizeof(ev->business));
    ev->business_id = line->business_id;
    ev->change = line->change;
    ev->balance = line->balance;
    ev->market = line->market;
    ev->order_id = line->order_id;
    ev->trade_id = line->trade_id;
    ev->detail_len = (uint32_t)len;
    if (len)
        memcpy(ev->detail, line->detail, len);
    put(ev, sizeof(balance_event) + len);
}

size_t message_queue_used(void)
{
    if (exe == NULL)
        return 0;
    size_t size;
    nw_exe_pending(exe, NULL, &size);
    return size + (size_t)__atomic_load_n(&kafka_bytes, __ATOMIC_RELAXED);
}

bool message_broken(void)
{
    return __atomic_load_n(&broken, __ATOMIC_RELAXED) != 0;
}

void message_stats(message_counts *counts)
{
    counts->pending = __atomic_load_n(&kafka_pending, __ATOMIC_RELAXED);
    counts->pending_bytes = __atomic_load_n(&kafka_bytes, __ATOMIC_RELAXED);
    counts->lost = __atomic_load_n(&kafka_lost, __ATOMIC_RELAXED);
    counts->off = __atomic_load_n(&kafka_off, __ATOMIC_RELAXED);
}

uint64_t message_dropped(void)
{
    return __atomic_load_n(&dropped, __ATOMIC_RELAXED);
}

/*
 * The thread of the output.
 */

/* the output can't keep its promise any more: changes are refused until a
 * restart (me_server.c), as with a broken binlog */
static void set_broken(const char *why)
{
    if (__atomic_exchange_n(&broken, 1, __ATOMIC_RELAXED) == 0)
        log_fatal("message: the output to Kafka is broken, changes are refused until a restart: %s", why);
}

/* how much the producer holds, for the entry and the cli */
static void store_stats(void)
{
    as_kafka_producer_stats stats;
    as_kafka_producer_get_stats(producer, &stats);
    __atomic_store_n(&kafka_pending, stats.pending, __ATOMIC_RELAXED);
    __atomic_store_n(&kafka_bytes, stats.pending_bytes, __ATOMIC_RELAXED);
}

/* a message, once Kafka has it, or can't have it */
static void on_delivered(as_kafka_reply *reply, void *privdata)
{
    store_stats();
    switch (reply->status) {
    case AS_KAFKA_OK:
        return;
    case AS_KAFKA_ERROR:
    case AS_KAFKA_UNKNOWN:
        /* refused (no such topic, too big ...), or no answer for longer
         * than MESSAGE_KAFKA_TIMEOUT: a message is missing in its place */
        __atomic_add_fetch(&kafka_lost, 1, __ATOMIC_RELAXED);
        set_broken(reply->message);
        return;
    case AS_KAFKA_SHUTDOWN:
        __atomic_add_fetch(&kafka_lost, 1, __ATOMIC_RELAXED);
        return;
    }
}

/* the message of as_kafka starts with "kafka" already */
static void on_kafka_error(const char *message)
{
    log_error("message: %s", message);
}

static void on_kafka_fatal(const char *message)
{
    set_broken(message);
}

/* a message to the producer. One it refuses is missing in its place: not
 * for room, which it always has (see the top), but too big, or no memory */
static void send_message(const char *topic, uint64_t key, const char *value, size_t size)
{
    if (producer == NULL) {
        /* the output is off */
        __atomic_add_fetch(&kafka_off, 1, __ATOMIC_RELAXED);
        return;
    }
    char key_text[24];
    int key_size = snprintf(key_text, sizeof(key_text), "%"PRIu64, key);
    as_kafka_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.topic = topic;
    msg.partition = -1;
    msg.key = key_text;
    msg.key_size = (size_t)key_size;
    msg.value = value;
    msg.value_size = size;
    if (as_kafka_produce(producer, &msg, on_delivered, NULL) < 0) {
        char why[128];
        snprintf(why, sizeof(why), "a message of %zu bytes to %s refused by the producer: %s", size, topic,
                strerror(errno));
        __atomic_add_fetch(&kafka_lost, 1, __ATOMIC_RELAXED);
        set_broken(why);
        return;
    }
    store_stats();
}

static int on_thread_start(nw_exe *e)
{
    pthread_setname_np(pthread_self(), "me_message");
    if (!settings.kafka.enable) {
        log_warn("message: the output to Kafka is off (kafka.enable): every message is dropped");
        return 0;
    }

    as_kafka_producer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = settings.kafka.brokers;
    cfg.config = settings.kafka.config;
    cfg.timeout = MESSAGE_KAFKA_TIMEOUT;
    cfg.flush_timeout = settings.kafka.flush_timeout;
    cfg.on_error = on_kafka_error;
    cfg.on_fatal = on_kafka_fatal;
    producer = as_kafka_producer_create(&cfg);
    if (producer == NULL) {
        log_error("message: can't make the producer of Kafka, brokers %s", settings.kafka.brokers);
        return -1;
    }
    log_info("message: output thread started, to Kafka %s: topics %s, %s, %s", settings.kafka.brokers,
            settings.kafka.topic_orders, settings.kafka.topic_trades, settings.kafka.topic_balances);
    return 0;
}

/* the stop, after the last event: the producer is given flush_timeout to
 * write what it holds; what it can't is told as lost (AS_KAFKA_SHUTDOWN) */
static void on_thread_stop(nw_exe *e)
{
    if (producer == NULL) {
        log_info("message: the output to Kafka was off, %"PRIu64" messages dropped",
                __atomic_load_n(&kafka_off, __ATOMIC_RELAXED));
        return;
    }
    as_kafka_producer_release(producer);
    producer = NULL;
    uint64_t lost = __atomic_load_n(&kafka_lost, __ATOMIC_RELAXED);
    if (lost > 0)
        log_fatal("message: %"PRIu64" messages not written to Kafka, or not known to be", lost);
    else
        log_info("message: every message written to Kafka");
}

/*
 * The text of the events: short field names, the files are big. The same
 * letters mean the same thing in all three: i its own id, t time, u user,
 * m / mi market name / id, p price, q amount. The full names are in
 * matchengine/README.md.
 */

/* an order that is done: nothing frozen any more, so no frozen */
static void text_order(json_writer *json, const order_event *ev)
{
    const order_t *order = &ev->order;
    json_begin_obj(json);
    json_add_uint(json, "i", order->id);                                /* id */
    json_add_uint(json, "mi", order->market->id);                       /* market_id */
    json_add_str(json, "m", order->market->name);                       /* market */
    json_add_uint(json, "u", order->user_id);                           /* user */
    json_add_int(json, "tp", order->type);                              /* type */
    json_add_int(json, "s", order->side);                               /* side */
    json_add_real(json, "ct", order->create_time);                      /* ctime */
    json_add_real(json, "mt", order->update_time);                      /* mtime */
    json_add_str(json, "p", dec_str(order->price, false));              /* price */
    json_add_str(json, "q", dec_str(order->amount, false));             /* amount */
    json_add_str(json, "l", dec_str(order->left, false));               /* left */
    json_add_str(json, "fs", dec_str(order->filled_stock, false));      /* filled_stock */
    json_add_str(json, "fm", dec_str(order->filled_money, false));      /* filled_money */
    json_add_str(json, "mf", dec_str(order->money_fee, false));         /* money_fee */
    json_add_str(json, "sf", dec_str(order->stock_fee, false));         /* stock_fee */
    json_add_str(json, "src", order->source);                           /* source */
    json_end_obj(json);
}

static void text_trade(json_writer *json, const trade_event *ev)
{
    json_begin_obj(json);
    json_add_uint(json, "i", ev->id);                                   /* id */
    json_add_real(json, "t", ev->time);                                 /* time */
    json_add_uint(json, "mi", ev->market->id);                          /* market_id */
    json_add_str(json, "m", ev->market->name);                          /* market */
    json_add_int(json, "ts", ev->taker_side);                           /* taker_side */
    json_add_str(json, "p", dec_str(ev->price, false));                 /* price */
    json_add_str(json, "q", dec_str(ev->amount, false));                /* amount */
    json_add_str(json, "mn", dec_str(ev->money, false));                /* money */
    json_add_uint(json, "ao", ev->ask_id);                              /* ask order id */
    json_add_uint(json, "au", ev->ask_user);                            /* ask user */
    json_add_str(json, "af", dec_str(ev->ask_fee, false));              /* ask fee */
    json_add_uint(json, "afi", ev->ask_fee_asset->id);                  /* ask fee asset id */
    json_add_str(json, "afa", ev->ask_fee_asset->name);                 /* ask fee asset */
    json_add_uint(json, "bo", ev->bid_id);                              /* bid order id */
    json_add_uint(json, "bu", ev->bid_user);                            /* bid user */
    json_add_str(json, "bf", dec_str(ev->bid_fee, false));              /* bid fee */
    json_add_uint(json, "bfi", ev->bid_fee_asset->id);                  /* bid fee asset id */
    json_add_str(json, "bfa", ev->bid_fee_asset->name);                 /* bid fee asset */
    json_end_obj(json);
}

static void text_balance(json_writer *json, const balance_event *ev)
{
    json_begin_obj(json);
    json_add_uint(json, "i", ev->id);                                   /* id */
    json_add_real(json, "t", ev->time);                                 /* time */
    json_add_uint(json, "u", ev->user_id);                              /* user */
    json_add_uint(json, "ai", ev->asset->id);                           /* asset_id */
    json_add_str(json, "a", ev->asset->name);                           /* asset */
    json_add_str(json, "b", ev->business);                              /* business */
    if (ev->market == NULL)
        json_add_uint(json, "bi", ev->business_id);                     /* business_id: of asset.update */
    json_add_str(json, "c", dec_str(ev->change, false));                /* change */
    json_add_str(json, "bl", dec_str(ev->balance, false));              /* balance */
    if (ev->detail_len) {
        json_add_raw(json, "d", ev->detail, ev->detail_len);            /* detail: of the request */
    } else if (ev->market) {
        json_add_obj(json, "d");                                        /* detail: of the trade */
        json_add_uint(json, "mi", ev->market->id);                      /* market_id */
        json_add_str(json, "m", ev->market->name);                      /* market */
        json_add_uint(json, "o", ev->order_id);                         /* order id */
        json_add_uint(json, "tr", ev->trade_id);                        /* trade id */
        json_end_obj(json);
    }
    json_end_obj(json);
}

static void on_task(nw_exe *e, void *data, size_t size)
{
    static __thread json_writer json;
    static __thread bool ready;
    if (!ready) {
        json_writer_init(&json, 0);
        ready = true;
    }
    json_writer_reset(&json);

    uint32_t type;
    memcpy(&type, data, sizeof(type));
    /* the topic, and the key that keeps the order that matters */
    const char *topic;
    uint64_t key;
    switch (type) {
    case EVENT_ORDER:
        topic = settings.kafka.topic_orders;
        key = ((const order_event *)data)->order.user_id;
        text_order(&json, data);
        break;
    case EVENT_TRADE:
        topic = settings.kafka.topic_trades;
        key = ((const trade_event *)data)->market->id;
        text_trade(&json, data);
        break;
    case EVENT_BALANCE:
        topic = settings.kafka.topic_balances;
        key = ((const balance_event *)data)->user_id;
        text_balance(&json, data);
        break;
    default:
        return;
    }
    size_t len;
    const char *text = json_writer_data(&json, &len);
    if (text == NULL) {
        log_error("message: can't make the text of an event of type %u: %d", type, json_writer_error(&json));
        return;
    }
    send_message(topic, key, text, len);
}

int init_message(void)
{
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_size = settings.message_queue;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_task;
    type.on_thread_start = on_thread_start;
    type.on_thread_stop = on_thread_stop;
    exe = nw_exe_create(&cfg, &type, NULL);
    return exe ? 0 : -1;
}

void fini_message(void)
{
    if (exe == NULL)
        return;
    /* after the last event, on its thread: the producer released, what
     * Kafka has not got given flush_timeout (on_thread_stop) */
    nw_exe_stop(exe);
}
