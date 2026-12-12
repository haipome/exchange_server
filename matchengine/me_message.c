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
    EVENT_DEAL,
    EVENT_BALANCE,
};

/* what a writer thread hands over: values only, the text is made by the
 * thread of the output */
typedef struct event_t {
    uint32_t type;
    uint32_t detail_len;    /* bytes of detail behind the struct */
    union {
        struct {
            order_t order;
            char market[MARKET_NAME_MAX_LEN + 1];
        } order;
        struct {
            double   time;
            uint64_t id;
            char     market[MARKET_NAME_MAX_LEN + 1];
            uint32_t taker_side;
            uint64_t ask_id, bid_id;
            uint32_t ask_user, bid_user;
            dec_t    price, amount, deal;
            dec_t    ask_fee, bid_fee;
            char     ask_fee_asset[ASSET_NAME_MAX_LEN + 1];
            char     bid_fee_asset[ASSET_NAME_MAX_LEN + 1];
        } deal;
        struct {
            double   time;
            uint32_t user_id;
            char     asset[ASSET_NAME_MAX_LEN + 1];
            char     business[BUSINESS_NAME_MAX_LEN + 1];
            dec_t    change;
            dec_t    balance;
            char     market[MARKET_NAME_MAX_LEN + 1];   /* of a deal, "" if not */
            uint64_t order_id;
            uint64_t deal_id;
        } balance;
    };
    char detail[];
} event_t;

static nw_exe  *exe;
static dlog_t  *log_orders;
static dlog_t  *log_deals;
static dlog_t  *log_balances;
static uint64_t dropped;

/* at most this long a writer waits for room in the queue, then the event
 * is dropped (and counted): the output must not stop the matching */
# define MESSAGE_WAIT_SPINS 1000

static void put(event_t *ev, size_t size)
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
    event_t ev;
    ev.type = EVENT_ORDER;
    ev.detail_len = 0;
    ev.order.order = *order;
    sstrncpy(ev.order.market, order->market->name, sizeof(ev.order.market));
    put(&ev, sizeof(ev));
}

void message_deal(double time, uint64_t deal_id, const market_t *m, uint32_t taker_side,
        const order_t *ask, const order_t *bid, dec_t price, dec_t amount, dec_t deal,
        dec_t ask_fee, const asset_t *ask_fee_asset, dec_t bid_fee, const asset_t *bid_fee_asset)
{
    if (exe == NULL)
        return;
    event_t ev;
    ev.type = EVENT_DEAL;
    ev.detail_len = 0;
    ev.deal.time = time;
    ev.deal.id = deal_id;
    sstrncpy(ev.deal.market, m->name, sizeof(ev.deal.market));
    ev.deal.taker_side = taker_side;
    ev.deal.ask_id = ask->id;
    ev.deal.bid_id = bid->id;
    ev.deal.ask_user = ask->user_id;
    ev.deal.bid_user = bid->user_id;
    ev.deal.price = price;
    ev.deal.amount = amount;
    ev.deal.deal = deal;
    ev.deal.ask_fee = ask_fee;
    ev.deal.bid_fee = bid_fee;
    sstrncpy(ev.deal.ask_fee_asset, ask_fee_asset->name, sizeof(ev.deal.ask_fee_asset));
    sstrncpy(ev.deal.bid_fee_asset, bid_fee_asset->name, sizeof(ev.deal.bid_fee_asset));
    put(&ev, sizeof(ev));
}

void message_balance(double time, uint32_t user_id, const asset_t *asset, const char *business,
        dec_t change, dec_t balance, const char *detail)
{
    if (exe == NULL)
        return;
    size_t len = detail ? strlen(detail) : 0;
    if (len > 4096)
        len = 0;    /* checked at the entry: should not happen */
    char buf[sizeof(event_t) + 4096];
    event_t *ev = (event_t *)buf;
    ev->type = EVENT_BALANCE;
    ev->detail_len = (uint32_t)len;
    ev->balance.time = time;
    ev->balance.user_id = user_id;
    sstrncpy(ev->balance.asset, asset->name, sizeof(ev->balance.asset));
    sstrncpy(ev->balance.business, business, sizeof(ev->balance.business));
    ev->balance.change = change;
    ev->balance.balance = balance;
    ev->balance.market[0] = '\0';
    if (len)
        memcpy(ev->detail, detail, len);
    put(ev, sizeof(event_t) + len);
}

void message_trade_balance(double time, uint32_t user_id, const asset_t *asset, const char *business,
        dec_t change, dec_t balance, const market_t *m, uint64_t order_id, uint64_t deal_id)
{
    if (exe == NULL)
        return;
    event_t ev;
    ev.type = EVENT_BALANCE;
    ev.detail_len = 0;
    ev.balance.time = time;
    ev.balance.user_id = user_id;
    sstrncpy(ev.balance.asset, asset->name, sizeof(ev.balance.asset));
    sstrncpy(ev.balance.business, business, sizeof(ev.balance.business));
    ev.balance.change = change;
    ev.balance.balance = balance;
    sstrncpy(ev.balance.market, m->name, sizeof(ev.balance.market));
    ev.balance.order_id = order_id;
    ev.balance.deal_id = deal_id;
    put(&ev, sizeof(ev));
}

uint64_t message_dropped(void)
{
    return __atomic_load_n(&dropped, __ATOMIC_RELAXED);
}

/*
 * The thread of the output.
 */

static void write_order(json_writer *w, const order_t *o, const char *market)
{
    json_begin_obj(w);
    json_add_uint(w, "id", o->id);
    json_add_str(w, "market", market);
    json_add_uint(w, "user", o->user_id);
    json_add_int(w, "side", o->side);
    json_add_real(w, "ctime", o->create_time);
    json_add_real(w, "mtime", o->update_time);
    json_add_str(w, "price", dec_str(o->price));
    json_add_str(w, "amount", dec_str(o->amount));
    json_add_str(w, "left", dec_str(o->left));
    json_add_str(w, "deal_stock", dec_str(o->deal_stock));
    json_add_str(w, "deal_money", dec_str(o->deal_money));
    json_add_str(w, "money_fee", dec_str(o->money_fee));
    json_add_str(w, "stock_fee", dec_str(o->stock_fee));
    json_add_str(w, "source", o->source);
    json_end_obj(w);
}

static int on_thread_start(nw_exe *e)
{
    pthread_setname_np(pthread_self(), "me_message");
    return 0;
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

    event_t *ev = data;
    dlog_t *log = NULL;
    switch (ev->type) {
    case EVENT_ORDER:
        log = log_orders;
        write_order(&w, &ev->order.order, ev->order.market);
        break;
    case EVENT_DEAL:
        log = log_deals;
        json_begin_obj(&w);
        json_add_uint(&w, "id", ev->deal.id);
        json_add_real(&w, "time", ev->deal.time);
        json_add_str(&w, "market", ev->deal.market);
        json_add_int(&w, "taker_side", ev->deal.taker_side);
        json_add_str(&w, "price", dec_str(ev->deal.price));
        json_add_str(&w, "amount", dec_str(ev->deal.amount));
        json_add_str(&w, "deal", dec_str(ev->deal.deal));
        json_add_uint(&w, "ask_id", ev->deal.ask_id);
        json_add_uint(&w, "ask_user", ev->deal.ask_user);
        json_add_str(&w, "ask_fee", dec_str(ev->deal.ask_fee));
        json_add_str(&w, "ask_fee_asset", ev->deal.ask_fee_asset);
        json_add_uint(&w, "bid_id", ev->deal.bid_id);
        json_add_uint(&w, "bid_user", ev->deal.bid_user);
        json_add_str(&w, "bid_fee", dec_str(ev->deal.bid_fee));
        json_add_str(&w, "bid_fee_asset", ev->deal.bid_fee_asset);
        json_end_obj(&w);
        break;
    case EVENT_BALANCE:
        log = log_balances;
        json_begin_obj(&w);
        json_add_real(&w, "time", ev->balance.time);
        json_add_uint(&w, "user", ev->balance.user_id);
        json_add_str(&w, "asset", ev->balance.asset);
        json_add_str(&w, "business", ev->balance.business);
        json_add_str(&w, "change", dec_str(ev->balance.change));
        json_add_str(&w, "balance", dec_str(ev->balance.balance));
        if (ev->detail_len) {
            json_add_raw(&w, "detail", ev->detail, ev->detail_len);
        } else if (ev->balance.market[0]) {
            json_add_obj(&w, "detail");
            json_add_str(&w, "m", ev->balance.market);
            json_add_uint(&w, "i", ev->balance.order_id);
            json_add_uint(&w, "d", ev->balance.deal_id);
            json_end_obj(&w);
        }
        json_end_obj(&w);
        break;
    default:
        return;
    }
    size_t len;
    const char *text = json_writer_data(&w, &len);
    if (text == NULL) {
        log_error("message: can't make the text of an event of type %u: %d", ev->type, json_writer_error(&w));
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
    log_deals = open_log("deals");
    log_balances = open_log("balances");
    if (log_orders == NULL || log_deals == NULL || log_balances == NULL)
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
    dlog_flush(log_deals);
    dlog_flush(log_balances);
}
