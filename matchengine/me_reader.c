/*
 * The reader threads and the commands that look at the state, see
 * me_reader.h.
 */

# define _GNU_SOURCE

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <inttypes.h>
# include <unistd.h>
# include <pthread.h>

# include "me_reader.h"
# include "me_config.h"
# include "me_balance.h"
# include "me_order.h"
# include "me_depth.h"
# include "me_snapshot.h"
# include "nw_exe.h"
# include "nw_log.h"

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
    log_info("reader %d started", (int)(intptr_t)exe->privdata);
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

static void collect_balance(const asset_t *asset, const balance_t *balance, void *arg)
{
    balance_list *list = arg;
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 16;
        asset_balance *more = realloc(list->items, cap * sizeof(asset_balance));
        if (more == NULL) {
            list->lost = true;
            return;
        }
        list->items = more;
        list->cap = cap;
    }
    list->items[list->count] = (asset_balance){ asset, *balance };
    list->count++;
}

static void do_asset_query(const me_task *task)
{
    balance_list list = { NULL, 0, 0, false };
    const uint32_t *ids = (const uint32_t *)task->tail;
    balance_user user;
    bool found = balance_lock_read(&user, task->user_id) == 0;
    if (task->query.count) {
        list.items = calloc(task->query.count, sizeof(asset_balance));
        if (list.items == NULL)
            list.lost = true;
        for (uint32_t i = 0; list.items && i < task->query.count; i++) {
            const asset_t *asset = asset_get_id(ids[i]);
            list.items[list.count].asset = asset;
            if (found)
                balance_get(&user, asset, &list.items[list.count].b);
            else
                memset(&list.items[list.count].b, 0, sizeof(balance_t));
            list.count++;
        }
    } else if (found) {
        balance_foreach(&user, collect_balance, &list);
    }
    if (found)
        balance_unlock(&user);

    /* some balances only would look like all of them */
    if (list.lost) {
        free(list.items);
        reply_error(task, ERR_INTERNAL);
        return;
    }
    json_writer *json = reply_begin();
    json_begin_obj(json);
    for (size_t i = 0; i < list.count; i++) {
        const asset_t *asset = list.items[i].asset;
        json_add_obj(json, asset->name);
        json_add_uint(json, "id", asset->id);
        json_add_str(json, "available", asset_str(asset, list.items[i].b.available));
        json_add_str(json, "frozen", asset_str(asset, list.items[i].b.frozen));
        json_end_obj(json);
    }
    json_end_obj(json);
    reply_end(task, json);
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
static void do_depth(const me_task *task)
{
    depth_snap *snap = depth_get(task->market);
    if (snap == NULL) {
        reply_error(task, ERR_INTERNAL);
        return;
    }
    json_writer *json = reply_begin();
    json_begin_obj(json);
    json_add_uint(json, "version", snap->version);
    json_add_real(json, "time", snap->time);
    if (task->depth.has_version && task->depth.version == snap->version) {
        json_add_bool(json, "unchanged", true);
    } else {
        static __thread depth_level out[ME_DEPTH_LIMIT_MAX];
        dec_t interval = task->depth.interval;
        uint32_t limit = task->depth.limit;
        size_t n = depth_merge(snap->levels, snap->nasks, MARKET_ORDER_SIDE_ASK, interval, out, limit);
        write_levels(json, "asks", out, n);
        n = depth_merge(snap->levels + snap->nasks, snap->nbids, MARKET_ORDER_SIDE_BID, interval, out, limit);
        write_levels(json, "bids", out, n);
    }
    json_end_obj(json);
    reply_end(task, json);
    depth_put(snap);
}

static void do_pending(const me_task *task)
{
    order_t orders[ME_PENDING_LIMIT_MAX];
    size_t count;
    size_t total;
    size_t offset = (size_t)task->pending.offset;
    size_t limit = (size_t)task->pending.limit;
    if (task->market) {
        market_lock_read(task->market);
        count = order_pending(task->market, task->user_id, offset, limit, orders, &total);
        market_unlock(task->market);
    } else if (order_pending_all(task->user_id, offset, limit, orders, &count, &total) < 0) {
        reply_error(task, ERR_INTERNAL);
        return;
    }

    json_writer *json = reply_begin();
    json_begin_obj(json);
    json_add_uint(json, "offset", task->pending.offset);
    json_add_uint(json, "limit", task->pending.limit);
    json_add_uint(json, "total", total);
    json_add_arr(json, "records");
    for (size_t i = 0; i < count; i++)
        write_order(json, &orders[i]);
    json_end_arr(json);
    json_end_obj(json);
    reply_end(task, json);
}

static void do_book(const me_task *task)
{
    order_t start;
    const order_t *after = NULL;
    if (task->book.has_start) {
        memset(&start, 0, sizeof(start));
        start.price = task->book.price;
        start.id = task->book.order_id;
        after = &start;
    }
    order_t orders[ME_BOOK_LIMIT_MAX];
    size_t total;
    market_lock_read(task->market);
    size_t count = order_book(task->market, task->book.side, after, task->book.limit, orders, &total);
    market_unlock(task->market);

    json_writer *json = reply_begin();
    json_begin_obj(json);
    json_add_uint(json, "total", total);
    json_add_arr(json, "records");
    for (size_t i = 0; i < count; i++)
        write_order(json, &orders[i]);
    json_end_arr(json);
    json_end_obj(json);
    reply_end(task, json);
}

/* an order in the book, or one that finished lately (me_order.h) */
static void do_order_detail(const me_task *task)
{
    order_t order;
    bool finished = false;
    market_lock_read(task->market);
    const order_t *o = order_get(task->market, task->order.order_id);
    if (o == NULL) {
        o = order_get_finished(task->market, task->order.order_id);
        finished = true;
    }
    if (o)
        order = *o;
    market_unlock(task->market);

    json_writer *w = reply_begin();
    if (o)
        write_order_detail(w, &order, finished);
    else
        json_put_null(w);
    reply_end(task, w);
}

static void do_market_status(const me_task *task)
{
    market_t *market = task->market;
    market_lock_read(market);
    uint32_t status = market->status;
    dec_t last = market->last;
    size_t orders = dict_size(market->orders);
    skiplist_node *ask = skiplist_first(market->asks), *bid = skiplist_first(market->bids);
    dec_t ask_price = ask ? ((order_t *)ask->value)->price : (dec_t){ 0, 0 };
    dec_t bid_price = bid ? ((order_t *)bid->value)->price : (dec_t){ 0, 0 };
    market_unlock(market);

    json_writer *json = reply_begin();
    json_begin_obj(json);
    json_add_uint(json, "id", market->id);
    json_add_str(json, "name", market->name);
    json_add_str(json, "status", status == MARKET_STATUS_NORMAL ? "normal" : "suspended");
    json_add_str(json, "last", dec_str(last, false));
    if (ask)
        json_add_str(json, "ask", dec_str(ask_price, false));
    else
        json_add_null(json, "ask");
    if (bid)
        json_add_str(json, "bid", dec_str(bid_price, false));
    else
        json_add_null(json, "bid");
    json_add_uint(json, "orders", orders);
    json_end_obj(json);
    reply_end(task, json);
}

static void do_request(const me_task *task)
{
    log_trace("query: command %u, user %u, connection %"PRIu64, task->request.command, task->user_id,
            task->request.ses_id);
    switch (task->request.command) {
    case CMD_ASSET_QUERY:
        do_asset_query(task);
        break;
    case CMD_DEPTH_QUERY:
        do_depth(task);
        break;
    case CMD_ORDER_BOOK:
        do_book(task);
        break;
    case CMD_ORDER_PENDING:
        do_pending(task);
        break;
    case CMD_ORDER_PENDING_DETAIL:
        do_order_detail(task);
        break;
    case CMD_MARKET_STATUS:
        do_market_status(task);
        break;
    default:
        reply_error(task, ERR_METHOD_NOT_FOUND);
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
    int count = settings.reader_num;
    readers = calloc((size_t)count, sizeof(nw_exe *));
    if (readers == NULL)
        return -1;
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_size = settings.worker_queue;
    cfg.spin_timeout = settings.worker_spin_us / 1e6;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_reader_task;
    type.on_thread_start = on_reader_start;
    type.on_thread_stop = on_reader_stop;
    for (int i = 0; i < count; i++) {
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
