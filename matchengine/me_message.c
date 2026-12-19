/*
 * The output to local files, see me_message.h.
 *
 * The threads, and the part of this file each one runs:
 *
 *   the writers    make the events, values only, and hand them over
 *                  (message_order, message_trade, message_balance)
 *   the output's   makes their text, and writes it to the files: a file of
 *                  each kind an hour, <kind>.YYYYMMDDHH.log in UTC, buffered
 *                  and written every OUT_FLUSH_SECONDS. Not with nw_log: a
 *                  log drops a line when its buffer is full, and the output
 *                  is never to lose one; a write that fails here is tried
 *                  again until it goes, while the queue fills and changes
 *                  are refused at the entry
 *   the main one   starts it, and at the stop writes what is left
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
# include <fcntl.h>
# include <dirent.h>
# include <time.h>

# include "me_message.h"
# include "me_config.h"
# include "nw_exe.h"
# include "ut_json.h"
# include "nw_log.h"
# include "nw_timer.h"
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

# define OUT_FLUSH_SIZE     (1 << 20)   /* bytes of lines of a file buffered before they are written */
# define OUT_FLUSH_SECONDS  0.01        /* and at the latest this often */
# define OUT_PATH_MAX       1200

enum {
    EVENT_ORDER = 1,
    EVENT_TRADE,
    EVENT_BALANCE,
};

/* the lines of one kind, to a file an hour */
typedef struct out_file {
    const char *kind;       /* orders, trades, balances */
    int         fd;         /* the file of hour, -1 if none is open */
    long        hour;       /* hours since the epoch */
    char       *buf;        /* lines not written yet */
    size_t      size;
    size_t      cap;
} out_file;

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
static uint64_t dropped;

/* the thread of the output only, and the main one once it is stopped */
static out_file out_orders = { "orders", -1, 0, NULL, 0, 0 };
static out_file out_trades = { "trades", -1, 0, NULL, 0, 0 };
static out_file out_balances = { "balances", -1, 0, NULL, 0, 0 };
static nw_timer flush_timer;
static long     expired_hour;      /* the hour the old files were removed last */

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

/* the path of the file of kind of an hour */
static void out_path(const out_file *f, long hour, char *path, size_t size)
{
    time_t seconds = (time_t)hour * 3600;
    struct tm tm;
    gmtime_r(&seconds, &tm);
    char stamp[16];
    strftime(stamp, sizeof(stamp), "%Y%m%d%H", &tm);
    snprintf(path, size, "%s/%s.%s.log", settings.message_dir, f->kind, stamp);
}

/* the file of hour open in f, the one before closed; -1 (logged) if it
 * can't be opened */
static int out_open(out_file *f, long hour)
{
    if (f->fd >= 0 && f->hour == hour)
        return 0;
    if (f->fd >= 0) {
        close(f->fd);
        f->fd = -1;
    }
    char path[OUT_PATH_MAX];
    out_path(f, hour, path, sizeof(path));
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        log_error("message: open %s: %s", path, strerror(errno));
        return -1;
    }
    f->fd = fd;
    f->hour = hour;
    return 0;
}

/* all of data to the file of f. A write that fails is tried again until it
 * goes: nothing is lost, the queue of the output fills meanwhile. The clock
 * itself, not the loop's, which stands still in a callback */
static void out_write_all(out_file *f, const char *data, size_t size)
{
    double told = 0;
    while (size > 0) {
        ssize_t n = write(f->fd, data, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            double now = current_timestamp();
            if (now - told >= 1) {
                log_error("message: write %s: %s, trying again", f->kind, strerror(errno));
                told = now;
            }
            usleep(100 * 1000);
            continue;
        }
        data += n;
        size -= (size_t)n;
    }
}

/* the lines buffered in f, to the file of the hour of now */
static void out_flush(out_file *f, double now)
{
    if (f->size == 0)
        return;
    long hour = (long)(now / 3600);
    /* as a write that fails: tried again until it opens, nothing is lost */
    while (out_open(f, hour) < 0)
        usleep(100 * 1000);
    out_write_all(f, f->buf, f->size);
    f->size = 0;
}

/* a line to f, written once OUT_FLUSH_SIZE bytes are there. A line is a
 * few KB at most (BALANCE_DETAIL_MAX): it fits in the buffer, made twice
 * that size */
static void out_append(out_file *f, const char *text, size_t len, double now)
{
    if (f->size + len + 1 > f->cap)
        out_flush(f, now);
    memcpy(f->buf + f->size, text, len);
    f->buf[f->size + len] = '\n';
    f->size += len + 1;
    if (f->size >= OUT_FLUSH_SIZE)
        out_flush(f, now);
}

/* the files of f of the hours before message_keep_days days, removed */
static void out_expire(const out_file *f, long hour)
{
    long oldest = hour - (long)settings.message_keep_days * 24 + 1;
    DIR *dir = opendir(settings.message_dir);
    if (dir == NULL) {
        log_error("message: opendir %s: %s", settings.message_dir, strerror(errno));
        return;
    }
    size_t kind_len = strlen(f->kind);
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        /* <kind>.YYYYMMDDHH.log */
        if (strncmp(ent->d_name, f->kind, kind_len) != 0)
            continue;
        if (ent->d_name[kind_len] != '.')
            continue;
        struct tm tm;
        memset(&tm, 0, sizeof(tm));
        const char *end = strptime(ent->d_name + kind_len + 1, "%Y%m%d%H", &tm);
        if (end == NULL || strcmp(end, ".log") != 0)
            continue;
        long file_hour = (long)(timegm(&tm) / 3600);
        if (file_hour >= oldest)
            continue;
        char path[OUT_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", settings.message_dir, ent->d_name);
        if (unlink(path) == 0)
            log_info("message: %s removed", path);
    }
    closedir(dir);
}

/* every OUT_FLUSH_SECONDS: the lines to the files; once an hour, the old
 * files away */
static void on_flush_timer(nw_timer *timer, void *privdata)
{
    double now = nw_loop_now();
    out_flush(&out_orders, now);
    out_flush(&out_trades, now);
    out_flush(&out_balances, now);
    long hour = (long)(now / 3600);
    if (hour == expired_hour)
        return;
    out_expire(&out_orders, hour);
    out_expire(&out_trades, hour);
    out_expire(&out_balances, hour);
    expired_hour = hour;
}

static int on_thread_start(nw_exe *e)
{
    pthread_setname_np(pthread_self(), "me_message");
    nw_timer_set(&flush_timer, OUT_FLUSH_SECONDS, true, on_flush_timer, NULL);
    nw_timer_start(&flush_timer);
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
    out_file *file;
    switch (type) {
    case EVENT_ORDER:
        file = &out_orders;
        text_order(&json, data);
        break;
    case EVENT_TRADE:
        file = &out_trades;
        text_trade(&json, data);
        break;
    case EVENT_BALANCE:
        file = &out_balances;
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
    out_append(file, text, len, nw_loop_now());
}

/* the buffer of f; -1 if memory ran out */
static int out_init(out_file *f)
{
    f->cap = OUT_FLUSH_SIZE * 2;
    f->buf = malloc(f->cap);
    if (f->buf == NULL)
        return -1;
    return 0;
}

/* at the stop: what is left, and the file closed */
static void out_fini(out_file *f)
{
    out_flush(f, current_timestamp());
    if (f->fd >= 0)
        close(f->fd);
    f->fd = -1;
}

int init_message(void)
{
    if (create_dir(settings.message_dir) < 0) {
        log_error("message: can't create %s", settings.message_dir);
        return -1;
    }
    if (out_init(&out_orders) < 0)
        return -1;
    if (out_init(&out_trades) < 0)
        return -1;
    if (out_init(&out_balances) < 0)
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
    /* the thread is stopped: its files are the main thread's now */
    nw_exe_stop(exe);
    out_fini(&out_orders);
    out_fini(&out_trades);
    out_fini(&out_balances);
}
