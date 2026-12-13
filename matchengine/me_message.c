/*
 * The output to local files, see me_message.h.
 */

# define _GNU_SOURCE

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <pthread.h>
# include <sched.h>
# include <inttypes.h>

# include "me_message.h"
# include "me_config.h"
# include "nw_exe.h"
# include "ut_json.h"
# include "ut_log.h"
# include "ut_misc.h"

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

# define BALANCE_DETAIL_MAX 4096

static nw_exe  *exe;
static dlog_t  *log_orders;
static dlog_t  *log_trades;
static dlog_t  *log_balances;
static uint64_t dropped;

/* at most this long a writer waits for room in the queue, then the event
 * is dropped (and counted): the output must not stop the matching */
# define MESSAGE_WAIT_SPINS 1000

static void put(const void *ev, size_t size)
{
    for (int i = 0; i < MESSAGE_WAIT_SPINS; i++) {
        if (nw_exe_add(exe, ev, size) == 0)
            return;
        sched_yield();
    }
    if (__atomic_add_fetch(&dropped, 1, __ATOMIC_RELAXED) % 1000 == 1)
        log_error("message queue full: %"PRIu64" events dropped so far", dropped);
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

void message_trade(double time, uint64_t trade_id, const market_t *m, uint32_t taker_side,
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
    ev.market = m;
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

/* the fields of every balance event; the market, order and trade are left
 * empty, and so is the detail */
static void balance_fill(balance_event *ev, double time, uint32_t user_id, const asset_t *asset,
        const char *business, dec_t change, dec_t balance)
{
    ev->type = EVENT_BALANCE;
    ev->user_id = user_id;
    ev->time = time;
    ev->asset = asset;
    sstrncpy(ev->business, business, sizeof(ev->business));
    ev->change = change;
    ev->balance = balance;
    ev->market = NULL;
    ev->order_id = 0;
    ev->trade_id = 0;
    ev->detail_len = 0;
}

void message_balance(double time, uint32_t user_id, const asset_t *asset, const char *business,
        dec_t change, dec_t balance, const char *detail)
{
    if (exe == NULL)
        return;
    size_t len = detail ? strlen(detail) : 0;
    if (len > BALANCE_DETAIL_MAX)
        len = 0;    /* checked at the entry: should not happen */
    char buf[sizeof(balance_event) + BALANCE_DETAIL_MAX];
    balance_event *ev = (balance_event *)buf;
    balance_fill(ev, time, user_id, asset, business, change, balance);
    ev->detail_len = (uint32_t)len;
    if (len)
        memcpy(ev->detail, detail, len);
    put(ev, sizeof(balance_event) + len);
}

void message_trade_balance(double time, uint32_t user_id, const asset_t *asset, const char *business,
        dec_t change, dec_t balance, const market_t *m, uint64_t order_id, uint64_t trade_id)
{
    if (exe == NULL)
        return;
    balance_event ev;
    balance_fill(&ev, time, user_id, asset, business, change, balance);
    ev.market = m;
    ev.order_id = order_id;
    ev.trade_id = trade_id;
    put(&ev, sizeof(ev));
}

uint64_t message_dropped(void)
{
    return __atomic_load_n(&dropped, __ATOMIC_RELAXED);
}

/*
 * The thread of the output.
 */

static void text_order(json_writer *w, const order_t *o)
{
    json_begin_obj(w);
    json_add_uint(w, "id", o->id);
    json_add_uint(w, "market_id", o->market->id);
    json_add_str(w, "market", o->market->name);
    json_add_uint(w, "user", o->user_id);
    json_add_int(w, "side", o->side);
    json_add_real(w, "ctime", o->create_time);
    json_add_real(w, "mtime", o->update_time);
    json_add_str(w, "price", dec_str(o->price, false));
    json_add_str(w, "amount", dec_str(o->amount, false));
    json_add_str(w, "left", dec_str(o->left, false));
    json_add_str(w, "filled_stock", dec_str(o->filled_stock, false));
    json_add_str(w, "filled_money", dec_str(o->filled_money, false));
    json_add_str(w, "money_fee", dec_str(o->money_fee, false));
    json_add_str(w, "stock_fee", dec_str(o->stock_fee, false));
    json_add_str(w, "source", o->source);
    json_end_obj(w);
}

static int on_thread_start(nw_exe *e)
{
    pthread_setname_np(pthread_self(), "me_message");
    return 0;
}

static void text_trade(json_writer *w, const trade_event *ev)
{
    json_begin_obj(w);
    json_add_uint(w, "id", ev->id);
    json_add_real(w, "time", ev->time);
    json_add_uint(w, "market_id", ev->market->id);
    json_add_str(w, "market", ev->market->name);
    json_add_int(w, "taker_side", ev->taker_side);
    json_add_str(w, "price", dec_str(ev->price, false));
    json_add_str(w, "amount", dec_str(ev->amount, false));
    json_add_str(w, "money", dec_str(ev->money, false));
    json_add_uint(w, "ask_id", ev->ask_id);
    json_add_uint(w, "ask_user", ev->ask_user);
    json_add_str(w, "ask_fee", dec_str(ev->ask_fee, false));
    json_add_uint(w, "ask_fee_asset_id", ev->ask_fee_asset->id);
    json_add_str(w, "ask_fee_asset", ev->ask_fee_asset->name);
    json_add_uint(w, "bid_id", ev->bid_id);
    json_add_uint(w, "bid_user", ev->bid_user);
    json_add_str(w, "bid_fee", dec_str(ev->bid_fee, false));
    json_add_uint(w, "bid_fee_asset_id", ev->bid_fee_asset->id);
    json_add_str(w, "bid_fee_asset", ev->bid_fee_asset->name);
    json_end_obj(w);
}

static void text_balance(json_writer *w, const balance_event *ev)
{
    json_begin_obj(w);
    json_add_real(w, "time", ev->time);
    json_add_uint(w, "user", ev->user_id);
    json_add_uint(w, "asset_id", ev->asset->id);
    json_add_str(w, "asset", ev->asset->name);
    json_add_str(w, "business", ev->business);
    json_add_str(w, "change", dec_str(ev->change, false));
    json_add_str(w, "balance", dec_str(ev->balance, false));
    if (ev->detail_len) {
        json_add_raw(w, "detail", ev->detail, ev->detail_len);
    } else if (ev->market) {
        json_add_obj(w, "detail");
        json_add_uint(w, "mi", ev->market->id);
        json_add_str(w, "m", ev->market->name);
        json_add_uint(w, "i", ev->order_id);
        json_add_uint(w, "t", ev->trade_id);
        json_end_obj(w);
    }
    json_end_obj(w);
}

static void on_task(nw_exe *e, void *data, size_t size)
{
    static __thread json_writer w;
    static __thread bool ready;
    if (!ready) {
        json_writer_init(&w, 0);
        ready = true;
    }
    json_writer_reset(&w);

    uint32_t type;
    memcpy(&type, data, sizeof(type));
    dlog_t *log;
    switch (type) {
    case EVENT_ORDER: {
        const order_event *ev = data;
        log = log_orders;
        text_order(&w, &ev->order);
        break;
    }
    case EVENT_TRADE:
        log = log_trades;
        text_trade(&w, data);
        break;
    case EVENT_BALANCE:
        log = log_balances;
        text_balance(&w, data);
        break;
    default:
        return;
    }
    size_t len;
    const char *text = json_writer_data(&w, &len);
    if (text == NULL) {
        log_error("message: can't make the text of an event of type %u: %d", type, json_writer_error(&w));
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
    cfg.queue_size = 16 << 20;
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
