/*
 * The output to local files, see me_message.h.
 */

# define _GNU_SOURCE

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <pthread.h>
# include <sched.h>
# include <unistd.h>
# include <inttypes.h>

# include "me_message.h"
# include "me_config.h"
# include "nw_exe.h"
# include "ut_json.h"
# include "ut_log.h"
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
static dlog_t  *log_orders;
static dlog_t  *log_trades;
static dlog_t  *log_balances;
static uint64_t dropped;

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
    return size;
}

uint64_t message_dropped(void)
{
    return __atomic_load_n(&dropped, __ATOMIC_RELAXED);
}

/*
 * The thread of the output.
 */

static int on_thread_start(nw_exe *e)
{
    pthread_setname_np(pthread_self(), "me_message");
    log_info("message: output thread started, files in %s", settings.message_dir);
    return 0;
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
    dlog_t *log;
    switch (type) {
    case EVENT_ORDER:
        log = log_orders;
        text_order(&json, data);
        break;
    case EVENT_TRADE:
        log = log_trades;
        text_trade(&json, data);
        break;
    case EVENT_BALANCE:
        log = log_balances;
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
    dlog(log, "%.*s", (int)len, text);
}

static dlog_t *open_log(const char *name)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", settings.message_dir, name);
    /* a file an hour, kept message_keep_days days, no timestamp in front
     * of the JSON */
    return dlog_init(path, DLOG_SHIFT_BY_HOUR | DLOG_NO_TIMESTAMP, 0, 0, settings.message_keep_days * 24);
}

int init_message(void)
{
    if (create_dir(settings.message_dir) < 0) {
        log_error("message: can't create %s", settings.message_dir);
        return -1;
    }
    log_orders = open_log("orders");
    log_trades = open_log("trades");
    log_balances = open_log("balances");
    if (log_orders == NULL || log_trades == NULL || log_balances == NULL)
        return -1;

    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_size = settings.message_queue;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_task;
    type.on_thread_start = on_thread_start;
    exe = nw_exe_create(&cfg, &type, NULL);
    return exe ? 0 : -1;
}

void fini_message(void)
{
    if (exe == NULL)
        return;
    nw_exe_stop(exe);
    dlog_flush(log_orders);
    dlog_flush(log_trades);
    dlog_flush(log_balances);
}
