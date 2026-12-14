/*
 * The reader threads and the commands that look at the state, see
 * me_reader.h.
 */

# define _GNU_SOURCE

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <unistd.h>
# include <pthread.h>

# include "me_reader.h"
# include "me_config.h"
# include "me_balance.h"
# include "me_order.h"
# include "me_depth.h"
# include "me_snapshot.h"
# include "nw_exe.h"
# include "ut_log.h"

/* the balances asset.query gives */
typedef struct asset_balance {
    const asset_t *asset;
    balance_t      b;
} asset_balance;

typedef struct balance_list {
    asset_balance *items;
    size_t         count;
    size_t         cap;
    bool           lost;        /* memory ran out: the list is not whole */
} balance_list;

static nw_exe **readers;

static int on_reader_start(nw_exe *exe)
{
    char name[16];
    snprintf(name, sizeof(name), "me_reader%d", (int)(intptr_t)exe->privdata);
    pthread_setname_np(pthread_self(), name);
    return 0;
}

static void on_reader_stop(nw_exe *exe)
{
    reply_thread_fini();
}

/*
 * Readers. What they need is copied under the lock, the reply written
 * after it.
 */

static void collect_balance(const asset_t *asset, const balance_t *b, void *arg)
{
    balance_list *l = arg;
    if (l->count == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 16;
        asset_balance *more = realloc(l->items, cap * sizeof(asset_balance));
        if (more == NULL) {
            l->lost = true;
            return;
        }
        l->items = more;
        l->cap = cap;
    }
    l->items[l->count] = (asset_balance){ asset, *b };
    l->count++;
}

static void do_asset_query(const me_task *t)
{
    balance_list list = { NULL, 0, 0, false };
    const uint32_t *ids = (const uint32_t *)t->tail;
    balance_user u;
    bool found = balance_lock_read(&u, t->user_id) == 0;
    if (t->query.count) {
        list.items = calloc(t->query.count, sizeof(asset_balance));
        if (list.items == NULL)
            list.lost = true;
        for (uint32_t i = 0; list.items && i < t->query.count; i++) {
            const asset_t *a = asset_get_id(ids[i]);
            list.items[list.count].asset = a;
            if (found)
                balance_get(&u, a, &list.items[list.count].b);
            else
                memset(&list.items[list.count].b, 0, sizeof(balance_t));
            list.count++;
        }
    } else if (found) {
        balance_foreach(&u, collect_balance, &list);
    }
    if (found)
        balance_unlock(&u);

    /* some balances only would look like all of them */
    if (list.lost) {
        free(list.items);
        reply_error(t, ERR_INTERNAL);
        return;
    }
    json_writer *w = reply_begin();
    json_begin_obj(w);
    for (size_t i = 0; i < list.count; i++) {
        const asset_t *a = list.items[i].asset;
        json_add_obj(w, a->name);
        json_add_uint(w, "id", a->id);
        json_add_str(w, "available", asset_str(a, list.items[i].b.available));
        json_add_str(w, "frozen", asset_str(a, list.items[i].b.frozen));
        json_end_obj(w);
    }
    json_end_obj(w);
    reply_end(t, w);
    free(list.items);
}

static void write_levels(json_writer *w, const char *key, const depth_level *levels, size_t n)
{
    json_add_arr(w, key);
    for (size_t i = 0; i < n; i++) {
        json_begin_arr(w);
        json_put_str(w, dec_str(levels[i].price, false));
        json_put_str(w, dec_str(levels[i].amount, false));
        json_end_arr(w);
    }
    json_end_arr(w);
}

/*
 * The depth, from the snapshot there (me_depth.h): no lock of the market,
 * the depth thread takes it to make the snapshots. With the version the asker has, and nothing changed, only the
 * version is told.
 */
static void do_depth(const me_task *t)
{
    depth_snap *s = depth_get(t->market);
    if (s == NULL) {
        reply_error(t, ERR_INTERNAL);
        return;
    }
    json_writer *w = reply_begin();
    json_begin_obj(w);
    json_add_uint(w, "version", s->version);
    json_add_real(w, "time", s->time);
    if (t->depth.has_version && t->depth.version == s->version) {
        json_add_bool(w, "unchanged", true);
    } else {
        static __thread depth_level out[ME_DEPTH_LIMIT_MAX];
        size_t n = depth_merge(s->levels, s->nasks, MARKET_ORDER_SIDE_ASK, t->depth.interval, out, t->depth.limit);
        write_levels(w, "asks", out, n);
        n = depth_merge(s->levels + s->nasks, s->nbids, MARKET_ORDER_SIDE_BID, t->depth.interval, out, t->depth.limit);
        write_levels(w, "bids", out, n);
    }
    json_end_obj(w);
    reply_end(t, w);
    depth_put(s);
}

static void do_pending(const me_task *t)
{
    order_t orders[ME_PENDING_LIMIT_MAX];
    size_t total;
    size_t offset = (size_t)t->pending.offset;
    size_t limit = (size_t)t->pending.limit;
    market_lock_read(t->market);
    size_t n = order_pending(t->market, t->user_id, offset, limit, orders, &total);
    market_unlock(t->market);

    json_writer *w = reply_begin();
    json_begin_obj(w);
    json_add_uint(w, "offset", t->pending.offset);
    json_add_uint(w, "limit", t->pending.limit);
    json_add_uint(w, "total", total);
    json_add_arr(w, "records");
    for (size_t i = 0; i < n; i++)
        write_order(w, &orders[i], true);
    json_end_arr(w);
    json_end_obj(w);
    reply_end(t, w);
}

static void do_order_detail(const me_task *t)
{
    order_t order;
    market_lock_read(t->market);
    const order_t *o = order_get(t->market, t->order.order_id);
    if (o)
        order = *o;
    market_unlock(t->market);

    json_writer *w = reply_begin();
    if (o)
        write_order(w, &order, true);
    else
        json_put_null(w);
    reply_end(t, w);
}

static void do_market_status(const me_task *t)
{
    market_t *m = t->market;
    market_lock_read(m);
    uint32_t status = m->status;
    dec_t last = m->last;
    size_t orders = dict_size(m->orders);
    skiplist_node *ask = skiplist_first(m->asks), *bid = skiplist_first(m->bids);
    dec_t ask_price = ask ? ((order_t *)ask->value)->price : (dec_t){ 0, 0 };
    dec_t bid_price = bid ? ((order_t *)bid->value)->price : (dec_t){ 0, 0 };
    market_unlock(m);

    json_writer *w = reply_begin();
    json_begin_obj(w);
    json_add_uint(w, "id", m->id);
    json_add_str(w, "name", m->name);
    json_add_str(w, "status", status == MARKET_STATUS_NORMAL ? "normal" : "suspended");
    json_add_str(w, "last", dec_str(last, false));
    if (ask)
        json_add_str(w, "ask", dec_str(ask_price, false));
    else
        json_add_null(w, "ask");
    if (bid)
        json_add_str(w, "bid", dec_str(bid_price, false));
    else
        json_add_null(w, "bid");
    json_add_uint(w, "orders", orders);
    json_end_obj(w);
    reply_end(t, w);
}

static void do_request(const me_task *t)
{
    switch (t->command) {
    case CMD_ASSET_QUERY:
        do_asset_query(t);
        break;
    case CMD_ORDER_DEPTH:
        do_depth(t);
        break;
    case CMD_ORDER_PENDING:
        do_pending(t);
        break;
    case CMD_ORDER_PENDING_DETAIL:
        do_order_detail(t);
        break;
    case CMD_MARKET_STATUS:
        do_market_status(t);
        break;
    default:
        reply_error(t, ERR_METHOD_NOT_FOUND);
        break;
    }
}

static void on_reader_task(nw_exe *exe, void *data, size_t size)
{
    const me_task *t = data;
    switch (t->type) {
    case TASK_REQUEST:
        do_request(t);
        break;
    case TASK_SNAPSHOT:
        snapshot_barrier();
        break;
    default:
        break;
    }
}

/*
 * The threads.
 */

int init_reader(void)
{
    int n = settings.reader_num;
    readers = calloc((size_t)n, sizeof(nw_exe *));
    if (readers == NULL)
        return -1;
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_size = settings.writer_queue;
    cfg.spin_timeout = settings.worker_spin_us / 1e6;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_reader_task;
    type.on_thread_start = on_reader_start;
    type.on_thread_stop = on_reader_stop;
    for (int i = 0; i < n; i++) {
        readers[i] = nw_exe_create(&cfg, &type, (void *)(intptr_t)i);
        if (readers[i] == NULL)
            return -1;
    }
    return 0;
}

int reader_post(const me_task *task, size_t size)
{
    static __thread uint32_t next;
    uint32_t n = (uint32_t)settings.reader_num;
    /* the next one in turn, or the least busy of two */
    nw_exe *a = readers[next % n];
    next++;
    nw_exe *b = readers[next % n];
    uint32_t wait_a, wait_b;
    nw_exe_pending(a, &wait_a, NULL);
    nw_exe_pending(b, &wait_b, NULL);
    nw_exe *first = a;
    nw_exe *second = b;
    if (wait_b < wait_a) {
        first = b;
        second = a;
    }
    if (nw_exe_add(first, task, size) == 0)
        return 0;
    return nw_exe_add(second, task, size);
}

void reader_post_all(const me_task *task)
{
    for (int i = 0; i < settings.reader_num; i++)
        while (nw_exe_add(readers[i], task, sizeof(me_task)) < 0)
            usleep(100);
}

void fini_reader(void)
{
    for (int i = 0; readers && i < settings.reader_num; i++)
        nw_exe_stop(readers[i]);
}

uint32_t reader_queued(void)
{
    uint32_t n = 0;
    for (int i = 0; readers && i < settings.reader_num; i++) {
        uint32_t tasks;
        nw_exe_pending(readers[i], &tasks, NULL);
        n += tasks;
    }
    return n;
}
