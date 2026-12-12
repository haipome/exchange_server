/*
 * The writer and reader threads, see me_writer.h.
 */

# define _GNU_SOURCE

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <unistd.h>
# include <pthread.h>

# include "me_writer.h"
# include "me_config.h"
# include "me_balance.h"
# include "me_binlog.h"
# include "me_funds.h"
# include "me_match.h"
# include "me_snapshot.h"
# include "nw_exe.h"
# include "ut_log.h"

static nw_exe **writers;
static nw_exe **readers;

/*
 * Writers.
 */

static void do_funds(const me_task *t)
{
    int ret;
    if (t->command == CMD_ASSET_UPDATE) {
        char detail[ME_TASK_TAIL_MAX + 1];
        memcpy(detail, t->tail, t->tail_len);
        detail[t->tail_len] = '\0';
        ret = funds_update(t->user_id, t->asset, t->funds.business, t->funds.business_id,
                t->funds.amount, t->tail_len ? detail : NULL);
    } else {
        ret = funds_lock(t->command == CMD_ASSET_LOCK ? FUNDS_LOCK : FUNDS_UNLOCK, t->user_id, t->asset,
                t->funds.business, t->funds.business_id, t->funds.amount);
    }
    if (ret)
        reply_error(t, ret);
    else
        reply_success(t);
}

static void do_order(const me_task *t)
{
    order_t result;
    int ret;
    market_lock_write(t->market);
    if (t->command == CMD_ORDER_PUT_LIMIT)
        ret = match_put_limit(t->market, t->user_id, t->put.side, t->put.amount, t->put.price,
                t->put.source, t->put.option, &result);
    else
        ret = match_cancel(t->market, t->user_id, t->order.order_id, &result);
    market_unlock(t->market);

    /* the reply is written after the lock is let go */
    if (ret) {
        reply_error(t, ret);
        return;
    }
    reply_order(t, &result);
}

static void on_writer_task(nw_exe *exe, void *data, size_t size)
{
    me_task *t = data;
    switch (t->type) {
    case TASK_REQUEST:
        switch (t->command) {
        case CMD_ASSET_UPDATE:
        case CMD_ASSET_LOCK:
        case CMD_ASSET_UNLOCK:
            do_funds(t);
            break;
        case CMD_ORDER_PUT_LIMIT:
        case CMD_ORDER_CANCEL:
            do_order(t);
            break;
        default:
            reply_error(t, ERR_METHOD_NOT_FOUND);
            break;
        }
        break;
    case TASK_FLUSH:
        binlog_flush_thread(t->flush.round, t->flush.final);
        break;
    case TASK_SNAPSHOT:
        snapshot_barrier();
        break;
    case TASK_MARKET_STATUS:
        market_lock_write(t->market);
        market_set_status(t->market, t->status.status);
        market_unlock(t->market);
        break;
    default:
        break;
    }
}

static int on_writer_start(nw_exe *exe)
{
    char name[16];
    snprintf(name, sizeof(name), "me_writer%d", (int)(intptr_t)exe->privdata);
    pthread_setname_np(pthread_self(), name);
    return binlog_thread_init((int)(intptr_t)exe->privdata);
}

static int on_reader_start(nw_exe *exe)
{
    char name[16];
    snprintf(name, sizeof(name), "me_reader%d", (int)(intptr_t)exe->privdata);
    pthread_setname_np(pthread_self(), name);
    return 0;
}

static void on_writer_stop(nw_exe *exe)
{
    binlog_thread_fini();
}

/*
 * Readers. What they need is copied under the lock, the reply written
 * after it.
 */

typedef struct asset_balance {
    const asset_t *asset;
    balance_t      b;
} asset_balance;

typedef struct balance_list {
    asset_balance *items;
    size_t         count;
    size_t         cap;
} balance_list;

static void collect_balance(const asset_t *asset, const balance_t *b, void *arg)
{
    balance_list *l = arg;
    if (l->count == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 16;
        asset_balance *more = realloc(l->items, cap * sizeof(asset_balance));
        if (more == NULL)
            return;
        l->items = more;
        l->cap = cap;
    }
    l->items[l->count++] = (asset_balance){ asset, *b };
}

static void do_asset_query(const me_task *t)
{
    balance_list list = { NULL, 0, 0 };
    const uint32_t *ids = (const uint32_t *)t->tail;
    balance_user u;
    bool found = balance_lock_read(&u, t->user_id) == 0;
    if (t->query.count) {
        list.items = calloc(t->query.count, sizeof(asset_balance));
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

    json_writer *w = reply_begin();
    json_begin_obj(w);
    for (size_t i = 0; i < list.count; i++) {
        const asset_t *a = list.items[i].asset;
        json_add_obj(w, a->name);
        json_add_str(w, "available", asset_str(a, list.items[i].b.available));
        json_add_str(w, "frozen", asset_str(a, list.items[i].b.frozen));
        json_add_str(w, "lock", asset_str(a, list.items[i].b.lock));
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
        json_put_str(w, dec_str(levels[i].price));
        json_put_str(w, dec_str(levels[i].amount));
        json_end_arr(w);
    }
    json_end_arr(w);
}

static void do_depth(const me_task *t)
{
    depth_level *asks = malloc(t->depth.limit * sizeof(depth_level));
    depth_level *bids = malloc(t->depth.limit * sizeof(depth_level));
    if (asks == NULL || bids == NULL) {
        free(asks);
        free(bids);
        reply_error(t, ERR_INTERNAL);
        return;
    }
    market_lock_read(t->market);
    size_t na = match_depth(t->market, MARKET_ORDER_SIDE_ASK, asks, t->depth.limit);
    size_t nb = match_depth(t->market, MARKET_ORDER_SIDE_BID, bids, t->depth.limit);
    market_unlock(t->market);

    json_writer *w = reply_begin();
    json_begin_obj(w);
    write_levels(w, "asks", asks, na);
    write_levels(w, "bids", bids, nb);
    json_end_obj(w);
    reply_end(t, w);
    free(asks);
    free(bids);
}

static void do_pending(const me_task *t)
{
    order_t orders[100];
    size_t total;
    market_lock_read(t->market);
    size_t n = match_pending(t->market, t->user_id, (size_t)t->pending.offset, (size_t)t->pending.limit, orders, &total);
    market_unlock(t->market);

    json_writer *w = reply_begin();
    json_begin_obj(w);
    json_add_uint(w, "offset", t->pending.offset);
    json_add_uint(w, "limit", t->pending.limit);
    json_add_uint(w, "total", total);
    json_add_arr(w, "records");
    for (size_t i = 0; i < n; i++)
        write_order(w, &orders[i]);
    json_end_arr(w);
    json_end_obj(w);
    reply_end(t, w);
}

static void do_order_detail(const me_task *t)
{
    order_t order;
    market_lock_read(t->market);
    const order_t *o = match_order_get(t->market, t->order.order_id);
    if (o)
        order = *o;
    market_unlock(t->market);

    json_writer *w = reply_begin();
    if (o)
        write_order(w, &order);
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
    json_add_str(w, "name", m->name);
    json_add_str(w, "status", status == MARKET_STATUS_NORMAL ? "normal" : "suspended");
    json_add_str(w, "last", dec_str(last));
    if (ask)
        json_add_str(w, "ask", dec_str(ask_price));
    else
        json_add_null(w, "ask");
    if (bid)
        json_add_str(w, "bid", dec_str(bid_price));
    else
        json_add_null(w, "bid");
    json_add_uint(w, "orders", orders);
    json_end_obj(w);
    reply_end(t, w);
}

static void on_reader_task(nw_exe *exe, void *data, size_t size)
{
    me_task *t = data;
    if (t->type == TASK_SNAPSHOT) {
        snapshot_barrier();
        return;
    }
    if (t->type != TASK_REQUEST)
        return;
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

/*
 * The threads.
 */

static nw_exe **create(int n, void (*on_task)(nw_exe *, void *, size_t), int (*on_start)(nw_exe *),
        void (*on_stop)(nw_exe *))
{
    nw_exe **arr = calloc((size_t)n, sizeof(nw_exe *));
    if (arr == NULL)
        return NULL;
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_size = settings.writer_queue;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_task;
    type.on_thread_start = on_start;
    type.on_thread_stop = on_stop;
    for (int i = 0; i < n; i++) {
        arr[i] = nw_exe_create(&cfg, &type, (void *)(intptr_t)i);
        if (arr[i] == NULL)
            return NULL;
    }
    return arr;
}

int init_writer(void)
{
    writers = create(settings.writer_num, on_writer_task, on_writer_start, on_writer_stop);
    return writers ? 0 : -1;
}

int init_reader(void)
{
    readers = create(settings.reader_num, on_reader_task, on_reader_start, NULL);
    return readers ? 0 : -1;
}

int writer_post(uint32_t user_id, const me_task *task, size_t size)
{
    return nw_exe_add(writers[user_id % (uint32_t)settings.writer_num], task, size);
}

int reader_post(const me_task *task, size_t size)
{
    static __thread uint32_t next;
    uint32_t n = (uint32_t)settings.reader_num;
    /* the next one in turn, or the least busy of two */
    nw_exe *a = readers[next++ % n], *b = readers[next % n];
    nw_exe *r = nw_exe_pending(a) <= nw_exe_pending(b) ? a : b;
    if (nw_exe_add(r, task, size) == 0)
        return 0;
    return nw_exe_add(r == a ? b : a, task, size);
}

static void post_wait(nw_exe *exe, const me_task *task)
{
    while (nw_exe_add(exe, task, sizeof(me_task)) < 0)
        usleep(100);
}

void writer_post_all(const me_task *task)
{
    for (int i = 0; i < settings.writer_num; i++)
        post_wait(writers[i], task);
}

void worker_post_all(const me_task *task)
{
    writer_post_all(task);
    for (int i = 0; i < settings.reader_num; i++)
        post_wait(readers[i], task);
}

void writer_flush_round(bool final)
{
    static uint64_t round;
    me_task t;
    memset(&t, 0, sizeof(t));
    t.type = TASK_FLUSH;
    t.flush.round = ++round;
    t.flush.final = final;
    writer_post_all(&t);
}

void fini_reader(void)
{
    for (int i = 0; readers && i < settings.reader_num; i++)
        nw_exe_stop(readers[i]);
}

void fini_writer(void)
{
    for (int i = 0; writers && i < settings.writer_num; i++)
        nw_exe_stop(writers[i]);
}

uint32_t writer_pending(void)
{
    uint32_t n = 0;
    for (int i = 0; writers && i < settings.writer_num; i++)
        n += nw_exe_pending(writers[i]);
    return n;
}

uint32_t reader_pending(void)
{
    uint32_t n = 0;
    for (int i = 0; readers && i < settings.reader_num; i++)
        n += nw_exe_pending(readers[i]);
    return n;
}
