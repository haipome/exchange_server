/*
 * The depth of a market, and the depth thread that makes it and tells of
 * it: see me_depth.h.
 *
 * The threads, and the part of this file each one runs:
 *
 *   the depth one  makes the snapshots (with the read lock of a market),
 *                  publishes them, and tells the notify connections; tells
 *                  them of the balances that changed too (me_change.h)
 *   any thread     takes a snapshot and merges its levels (the readers);
 *                  a snapshot never changes, and is freed by its last user
 *   the main one   starts and stops the depth thread, reads the counts
 */

# define _GNU_SOURCE
# include <stdint.h>
# include <stdlib.h>
# include <string.h>
# include <inttypes.h>
# include <pthread.h>

# include "me_change.h"
# include "me_depth.h"
# include "me_order.h"
# include "me_config.h"
# include "ut_define.h"
# include "ut_json.h"
# include "ut_misc.h"
# include "rpc_svr.h"
# include "nw_exe.h"
# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_log.h"

/* balances in one push at most: 24 bytes each, within max_pkg_size (65536) */
# define BALANCE_NOTIFY_MAX 2000

/* the depth thread, and what lives on it */
static nw_exe      *depth_exe;
static rpc_svr     *notify_svr;
static nw_timer     tick_timer;
static double       tick_start;     /* monotonic: tick k is due at tick_start + k * DEPTH_TICK_MS */
static uint64_t     tick_next;      /* the first tick not done yet */
static uint32_t     slot_count;     /* depth_interval_ms / DEPTH_TICK_MS */
static json_writer  notify_body;    /* [[market_id, version, time], ...] of a tick */
static uint32_t     notify_count;   /* markets in notify_body */
static nw_timer     balance_timer;  /* every balance_notify_interval_ms */
static depth_level *levels_buf;     /* room for 2 * depth_max_orders levels, for make() */

/* for the status: the depth thread writes them, the main thread reads
 * them, atomically */
static uint64_t     stat_made;
static uint32_t     stat_connections;


/*
 * Any thread: a snapshot, taken and given back, and its levels merged.
 */

depth_snap *depth_get(market_t *m)
{
    pthread_spin_lock(&m->depth_lock);
    depth_snap *s = m->depth;
    if (s)
        __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);
    pthread_spin_unlock(&m->depth_lock);
    return s;
}

void depth_put(depth_snap *s)
{
    if (s && __atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL) == 0)
        free(s);
}

/* a += b for the amount of a level, which adds up orders: past what a dec_t
 * holds, the most it holds, an amount "at least this" rather than a wrong
 * one */
static void level_add(dec_t *a, dec_t b)
{
    if (dec_add(a, *a, b) < 0)
        a->coef = INT64_MAX;
}

size_t depth_merge(const depth_level *levels, size_t n, uint32_t side, dec_t interval,
        depth_level *out, size_t limit)
{
    bool merge = !dec_is_zero(interval);
    int64_t step = interval.coef;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        dec_t price = levels[i].price;
        if (merge) {
            /* the price and the interval are of the scale of the market */
            int64_t c = price.coef / step * step;
            if (side == MARKET_ORDER_SIDE_ASK && c < price.coef)
                c += step;
            price.coef = c;
        }
        if (k > 0 && dec_cmp(out[k - 1].price, price) == 0) {
            level_add(&out[k - 1].amount, levels[i].amount);
            continue;
        }
        if (k == limit)
            break;
        out[k].price = price;
        out[k].amount = levels[i].amount;
        k++;
    }
    return k;
}

/*
 * The depth thread: snapshots made and published, and the connections that
 * are told of them.
 */

/* the price levels of a side, best first, made of its first max_orders
 * orders at most: a last level that may have more orders than these is
 * left out, but not if it is the only one. levels has room for max_orders.
 * Under the lock of the market */
static size_t levels_of(market_t *m, uint32_t side, depth_level *levels, size_t max_orders)
{
    skiplist_iter iter;
    skiplist_node *node;
    size_t nlevels = 0, orders = 0;
    skiplist_iter_init(&iter, side == MARKET_ORDER_SIDE_ASK ? m->asks : m->bids);
    while ((node = skiplist_next(&iter)) != NULL) {
        const order_t *order = node->value;
        if (orders == max_orders) {
            /* the last level may have more orders than were added up: not
             * told rather than told wrong. The best one is told all the same,
             * with what was added up: without it the side would look empty */
            if (nlevels > 1 && dec_cmp(levels[nlevels - 1].price, order->price) == 0)
                nlevels--;
            break;
        }
        orders++;
        if (nlevels > 0 && dec_cmp(levels[nlevels - 1].price, order->price) == 0) {
            level_add(&levels[nlevels - 1].amount, order->left);
            continue;
        }
        levels[nlevels].price = order->price;
        levels[nlevels].amount = order->left;
        nlevels++;
    }
    return nlevels;
}

/* the levels of both sides, under the read lock, into a snapshot of their
 * size, with one reference for the caller. On the depth thread, or in
 * init_depth before it starts: levels_buf is theirs */
static depth_snap *make(market_t *m)
{
    depth_level *buf = levels_buf;
    size_t max = (size_t)settings.depth_max_orders;

    market_lock_read(m);
    uint64_t version = __atomic_load_n(&m->book_version, __ATOMIC_ACQUIRE);
    size_t na = levels_of(m, MARKET_ORDER_SIDE_ASK, buf, max);
    size_t nb = levels_of(m, MARKET_ORDER_SIDE_BID, buf + na, max);
    market_unlock(m);

    depth_snap *s = malloc(sizeof(depth_snap) + (na + nb) * sizeof(depth_level));
    if (s == NULL)
        return NULL;
    s->version = version;
    s->time = nw_loop_now();
    s->refs = 1;
    s->nasks = (uint32_t)na;
    s->nbids = (uint32_t)nb;
    memcpy(s->levels, buf, (na + nb) * sizeof(depth_level));
    return s;
}

/* put a new snapshot in place, with the reference the caller had: the
 * depth thread is the only one that does, init_depth aside */
static void publish(market_t *m, depth_snap *s)
{
    pthread_spin_lock(&m->depth_lock);
    depth_snap *old = m->depth;
    m->depth = s;
    pthread_spin_unlock(&m->depth_lock);
    depth_put(old);
    __atomic_add_fetch(&stat_made, 1, __ATOMIC_RELAXED);
}

/* a new snapshot of a market whose book changed since the last one, told
 * in notify_body. Nothing if it did not change; if memory ran out, it is
 * tried again in the next interval, the version still being older */
static void refresh(market_t *market)
{
    uint64_t version = __atomic_load_n(&market->book_version, __ATOMIC_ACQUIRE);
    if (market->depth->version == version)
        return;             /* m->depth is changed on this thread only */

    depth_snap *snap = make(market);
    if (snap == NULL) {
        log_error("depth of %s: out of memory", market->name);
        return;
    }
    json_begin_arr(&notify_body);
    json_put_uint(&notify_body, market->id);
    json_put_uint(&notify_body, snap->version);
    json_put_real(&notify_body, snap->time);
    json_end_arr(&notify_body);
    notify_count++;
    publish(market, snap);
}

static void broadcast(void)
{
    size_t size;
    const char *body = json_writer_data(&notify_body, &size);
    if (json_writer_error(&notify_body) != JSON_OK) {
        log_error("depth notify: out of memory for %u markets", notify_count);
        return;
    }
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = CMD_DEPTH_NOTIFY;
    pkg.pkg_type = RPC_PKG_TYPE_PUSH;
    pkg.body = (void *)body;
    pkg.body_size = (uint32_t)size;
    if (rpc_svr_broadcast(notify_svr, &pkg) < 0)
        log_error("depth notify: out of memory for %u markets", notify_count);
}

/* the ticks due since the last one: their markets, then one push. A tick
 * that comes late does the ones it missed, each market once at most */
static void on_tick(nw_timer *timer, void *privdata)
{
    double elapsed = nw_loop_monotonic() - tick_start;
    uint64_t due = (uint64_t)(elapsed * 1000 / DEPTH_TICK_MS);
    if (due < tick_next)
        return;
    uint64_t first = tick_next;
    if (due - first >= slot_count)
        first = due - slot_count + 1;

    json_writer_reset(&notify_body);
    json_begin_arr(&notify_body);
    notify_count = 0;
    size_t markets = market_count();
    for (uint64_t k = first; k <= due; k++) {
        uint32_t slot = (uint32_t)(k % slot_count);
        for (size_t i = slot; i < markets; i += slot_count)
            refresh(market_at(i));
    }
    json_end_arr(&notify_body);
    tick_next = due + 1;
    log_trace("depth: ticks %"PRIu64" to %"PRIu64", %u markets with a new snapshot", first, due, notify_count);

    if (notify_count > 0)
        broadcast();
}

/* the balances that changed, a push for so many of them: [[user_id, asset_id], ...] */
static void broadcast_changes(const balance_change *changes, size_t count)
{
    json_writer_reset(&notify_body);
    json_begin_arr(&notify_body);
    for (size_t i = 0; i < count; i++) {
        json_begin_arr(&notify_body);
        json_put_uint(&notify_body, changes[i].user_id);
        json_put_uint(&notify_body, changes[i].asset_id);
        json_end_arr(&notify_body);
    }
    json_end_arr(&notify_body);
    size_t size;
    const char *body = json_writer_data(&notify_body, &size);
    if (body == NULL) {
        log_error("balance notify: out of memory for %zu balances", count);
        return;
    }
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = CMD_ASSET_NOTIFY;
    pkg.pkg_type = RPC_PKG_TYPE_PUSH;
    pkg.body = (void *)body;
    pkg.body_size = (uint32_t)size;
    if (rpc_svr_broadcast(notify_svr, &pkg) < 0)
        log_error("balance notify: out of memory for %zu balances", count);
}

static void on_changes(const balance_change *changes, size_t count)
{
    if (__atomic_load_n(&stat_connections, __ATOMIC_RELAXED) == 0)
        return;
    while (count > 0) {
        size_t part = count;
        if (part > BALANCE_NOTIFY_MAX)
            part = BALANCE_NOTIFY_MAX;
        broadcast_changes(changes, part);
        changes += part;
        count -= part;
    }
}

static void on_balance_timer(nw_timer *timer, void *privdata)
{
    change_take(on_changes);
}

/* the connections only listen: a request closes its connection */
static void on_notify_recv(nw_ses *ses, rpc_pkg *pkg)
{
    log_warn("depth notify: command %u from %s: it takes no requests, closed", pkg->command, nw_sock_human_addr(&ses->peer_addr));
    rpc_svr_close(notify_svr, ses->id);
}

static void on_notify_open(nw_ses *ses)
{
    __atomic_add_fetch(&stat_connections, 1, __ATOMIC_RELAXED);
    char addr[NW_SOCK_HUMAN_ADDR_SIZE];
    log_info("depth: notify connection %"PRIu64" from %s", ses->id, nw_sock_human_addr_s(&ses->peer_addr, addr));
}

static void on_notify_close(nw_ses *ses)
{
    __atomic_sub_fetch(&stat_connections, 1, __ATOMIC_RELAXED);
    char addr[NW_SOCK_HUMAN_ADDR_SIZE];
    log_info("depth: notify connection %"PRIu64" from %s closed", ses->id,
            nw_sock_human_addr_s(&ses->peer_addr, addr));
}

static void on_notify_error(nw_ses *ses, const char *msg)
{
    if (ses)
        log_warn("depth notify: %s: %s", nw_sock_human_addr(&ses->peer_addr), msg);
    else
        log_error("depth notify: %s", msg);
}

static int on_thread_start(nw_exe *exe)
{
    pthread_setname_np(pthread_self(), "me_depth");
    json_writer_init(&notify_body, 0);

    rpc_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_notify_recv;
    type.on_open = on_notify_open;
    type.on_close = on_notify_close;
    type.on_error_msg = on_notify_error;
    notify_svr = rpc_svr_create(&settings.depth_notify, &type, NULL);
    if (notify_svr == NULL) {
        log_error("depth notify: the server can't be created");
        return -1;
    }
    if (rpc_svr_start(notify_svr) < 0) {
        log_error("depth notify: can't listen");
        rpc_svr_release(notify_svr);
        notify_svr = NULL;
        return -1;
    }

    tick_start = nw_loop_monotonic();
    tick_next = 1;
    nw_timer_set(&tick_timer, DEPTH_TICK_MS / 1000.0, true, on_tick, NULL);
    nw_timer_start(&tick_timer);
    if (settings.balance_notify_interval_ms > 0) {
        /* the first round begins now, and is told at the first timer */
        change_take(on_changes);
        nw_timer_set(&balance_timer, settings.balance_notify_interval_ms / 1000.0, true, on_balance_timer, NULL);
        nw_timer_start(&balance_timer);
    }
    return 0;
}

/* the thread runs on its timer: no tasks are given to it */
static void on_task(nw_exe *exe, void *data, size_t size)
{
}

static void on_thread_stop(nw_exe *exe)
{
    nw_timer_stop(&tick_timer);
    if (settings.balance_notify_interval_ms > 0)
        nw_timer_stop(&balance_timer);
    rpc_svr_release(notify_svr);
    notify_svr = NULL;
    json_writer_clear(&notify_body);
}

/*
 * The main thread: start and stop, and the counts.
 */

int init_depth(void)
{
    slot_count = (uint32_t)(settings.depth_interval_ms / DEPTH_TICK_MS);
    levels_buf = malloc(2 * (size_t)settings.depth_max_orders * sizeof(depth_level));
    if (levels_buf == NULL) {
        log_error("depth: out of memory");
        return -1;
    }

    /* the first snapshots, before any request: the depth is never missing */
    for (size_t i = 0; i < market_count(); i++) {
        market_t *m = market_at(i);
        depth_snap *s = make(m);
        if (s == NULL) {
            log_error("depth of %s: out of memory", m->name);
            return -1;
        }
        publish(m, s);
    }

    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_thread_start = on_thread_start;
    type.on_task = on_task;
    type.on_thread_stop = on_thread_stop;
    /* no tasks: the smallest queue, not the default of a megabyte (twice) */
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_size = 64;
    depth_exe = nw_exe_create(&cfg, &type, NULL);
    if (depth_exe == NULL)
        return -1;      /* said in the log, or out of memory */
    return 0;
}

void fini_depth(void)
{
    if (depth_exe == NULL)
        return;
    nw_exe_release(depth_exe);
    depth_exe = NULL;
    free(levels_buf);
    levels_buf = NULL;
}

void depth_stats(uint64_t *made, uint32_t *connections)
{
    *made = __atomic_load_n(&stat_made, __ATOMIC_RELAXED);
    *connections = __atomic_load_n(&stat_connections, __ATOMIC_RELAXED);
}
