/*
 * The writer threads and the commands that change the state, see me_writer.h.
 *
 * The threads, and the part of this file each one runs:
 *
 *   the writers    the requests that change the state, and what waits for
 *                  the binlog (tl_defer): their own, no lock
 *   the IO ones    post the requests to the writers
 *   the binlog's   tells the writers what is written (writer_notify)
 *   the main one   starts and stops the writers, and posts them the tasks
 *                  that all of them do: a flush, a snapshot
 *
 * The other threads reach a writer only through its queue (nw_exe_add).
 */

# define _GNU_SOURCE

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <inttypes.h>
# include <unistd.h>
# include <pthread.h>

# include "me_writer.h"
# include "me_config.h"
# include "me_binlog.h"
# include "me_funds.h"
# include "me_order.h"
# include "me_snapshot.h"
# include "me_market.h"
# include "me_message.h"
# include "nw_exe.h"
# include "nw_log.h"

/* the wait_index of an entry whose request is still being done */
# define DEFER_OPEN       UINT64_MAX
# define DEFER_INIT       (64 << 10)
# define DEFER_ALIGN(n)   (((n) + 7) & ~(size_t)7)

/* an entry: a reply or an output event that waits for the binlog to hold
 * its request, followed by its data */
typedef struct defer_head {
    uint64_t wait_index;    /* binlog_index at the end of its request, DEFER_OPEN until then */
    uint32_t kind;      /* WRITER_DEFER_ */
    uint32_t size;      /* of the data */
} defer_head;

/* the entries of a writer that wait, in the order they came: appended at
 * end, let go from start. Not a ring: the entries are of any size, and it
 * is empty most of the time (a round of the binlog every
 * binlog_flush_interval_ms ms), when both go back to 0; once start is past the
 * half, what is left moves to the front */
typedef struct defer_buf {
    char   *data;
    size_t  start;
    size_t  end;
    size_t  cap;
    size_t  request;    /* where the entries of the request in hand begin */
} defer_buf;

/* the writers: made by the main thread at the start, then only read */
static nw_exe **writers;

/* each writer thread: what waits for the binlog */
static __thread defer_buf *tl_defer;


/*
 * The writer threads: what waits for the binlog. The replies and the
 * output of the requests, let go in order once the binlog holds their
 * requests (and everything they may have seen of other requests): a reply
 * says that what it tells is kept, a crash or not.
 */

static int defer_reserve(defer_buf *buf, size_t need)
{
    if (buf->end + need <= buf->cap)
        return 0;
    size_t cap = buf->cap ? buf->cap : DEFER_INIT;
    while (cap < buf->end + need)
        cap *= 2;
    char *data = realloc(buf->data, cap);
    if (data == NULL)
        return -1;
    buf->data = data;
    buf->cap = cap;
    return 0;
}

bool writer_defer(uint32_t kind, const void *data, size_t size)
{
    defer_buf *buf = tl_defer;
    if (buf == NULL)
        return false;       /* not a writer: at once */
    size_t need = sizeof(defer_head) + DEFER_ALIGN(size);
    if (defer_reserve(buf, need) < 0) {
        /* not sent at all rather than before its request is kept */
        log_fatal("out of memory: a reply or an event of kind %u is dropped", kind);
        return true;
    }
    defer_head *h = (defer_head *)(buf->data + buf->end);
    h->wait_index = DEFER_OPEN;
    h->kind = kind;
    h->size = (uint32_t)size;
    memcpy(h + 1, data, size);
    buf->end += need;
    return true;
}

/* the request in hand is done: what it gave waits for the sequence number
 * of the binlog now, which covers its own records and those of the other
 * requests it may have read the results of */
static void defer_seal(defer_buf *p)
{
    uint64_t wait_index = __atomic_load_n(&binlog_index, __ATOMIC_SEQ_CST);
    size_t at = p->request;
    while (at < p->end) {
        defer_head *h = (defer_head *)(p->data + at);
        h->wait_index = wait_index;
        at += sizeof(defer_head) + DEFER_ALIGN(h->size);
    }
    p->request = p->end;
}

/* an entry goes: as it is if the binlog holds its request, failed if the
 * binlog broke before */
static void defer_deliver(const defer_head *head, bool kept)
{
    const void *data = head + 1;
    switch (head->kind) {
    case WRITER_DEFER_REPLY:
        if (kept)
            reply_release(data, head->size);
        else
            reply_release_failed(data, head->size);
        break;
    case WRITER_DEFER_EVENT:
        if (kept)
            message_release(data, head->size);
        else
            message_discard();
        break;
    default:
        break;
    }
}

/* let go of what the binlog holds now, from the start; all of it once the
 * binlog is broken, as failed */
static void defer_release(defer_buf *buf)
{
    uint64_t written = binlog_written();
    bool broken = binlog_broken();
    while (buf->start < buf->request) {
        defer_head *h = (defer_head *)(buf->data + buf->start);
        bool kept = h->wait_index <= written;
        if (!kept && !broken)
            break;
        defer_deliver(h, kept);
        buf->start += sizeof(defer_head) + DEFER_ALIGN(h->size);
    }
    if (buf->start == buf->end) {
        buf->start = 0;
        buf->end = 0;
        buf->request = 0;
        return;
    }
    if (buf->start > buf->cap / 2) {
        size_t left = buf->end - buf->start;
        memmove(buf->data, buf->data + buf->start, left);
        buf->request -= buf->start;
        buf->end = left;
        buf->start = 0;
    }
}

/*
 * The writer threads: the requests, a function each, which replies.
 */

static void do_asset_update(const me_task *t)
{
    char detail[ME_TASK_TAIL_MAX + 1];
    memcpy(detail, t->tail, t->tail_len);
    detail[t->tail_len] = '\0';
    int ret = funds_update(t->user_id, t->asset, t->funds.business, t->funds.business_id, t->funds.amount,
            t->tail_len ? detail : NULL);
    if (ret) {
        log_debug("asset.update: user %u, %s %s, %s %"PRIu64" refused: %s", t->user_id, t->asset->name,
                dec_str(t->funds.amount, false), t->funds.business, t->funds.business_id, jsonrpc_error_text(ret));
        reply_error(t, ret);
    } else {
        log_debug("asset.update: user %u, %s %s, %s %"PRIu64, t->user_id, t->asset->name,
                dec_str(t->funds.amount, false), t->funds.business, t->funds.business_id);
        reply_success(t);
    }
}

/* what an order request did: trace when done, debug when refused */
static void log_order_result(const char *what, const me_task *t, int ret, const order_t *result)
{
    if (ret) {
        log_debug("%s: user %u, market %s refused: %s", what, t->user_id, t->market->name, jsonrpc_error_text(ret));
        return;
    }
    log_trace("%s: user %u, market %s, order %"PRIu64", side %u, price %s, amount %s, left %s, filled %s",
            what, t->user_id, t->market->name, result->id, result->side, dec_str(result->price, false),
            dec_str(result->amount, false), dec_str(result->left, false), dec_str(result->filled_stock, false));
}

/* the reply of an order request, once the lock of its market is let go:
 * it waits for the binlog (writer_defer) */
static void reply_order_result(const me_task *t, int ret, const order_t *result)
{
    if (ret)
        reply_error(t, ret);
    else
        reply_order(t, result);
}

static void do_put_limit(const me_task *t)
{
    order_t result;
    market_lock_write(t->market);
    int ret = order_put_limit(t->market, t->user_id, t->put.side, t->put.amount, t->put.price,
            t->put.source, t->put.option, &result);
    market_unlock(t->market);
    log_order_result("put_limit", t, ret, &result);
    reply_order_result(t, ret, &result);
}

static void do_put_market(const me_task *t)
{
    order_t result;
    market_lock_write(t->market);
    int ret = order_put_market(t->market, t->user_id, t->put.side, t->put.amount, t->put.source, t->put.option,
            &result);
    market_unlock(t->market);
    log_order_result("put_market", t, ret, &result);
    reply_order_result(t, ret, &result);
}

static void do_cancel(const me_task *t)
{
    order_t result;
    market_lock_write(t->market);
    int ret = order_cancel(t->market, t->user_id, t->order.order_id, &result);
    market_unlock(t->market);
    if (ret)
        log_debug("cancel: user %u, market %s, order %"PRIu64" refused: %s", t->user_id, t->market->name,
                t->order.order_id, jsonrpc_error_text(ret));
    else
        log_order_result("cancel", t, ret, &result);
    reply_order_result(t, ret, &result);
}

static void do_request(const me_task *task)
{
    switch (task->request.command) {
    case CMD_ASSET_UPDATE:
        do_asset_update(task);
        break;
    case CMD_ORDER_PUT_LIMIT:
        do_put_limit(task);
        break;
    case CMD_ORDER_PUT_MARKET:
        do_put_market(task);
        break;
    case CMD_ORDER_CANCEL:
        do_cancel(task);
        break;
    default:
        reply_error(task, ERR_METHOD_NOT_FOUND);
        break;
    }
}

/*
 * The writer threads: the tasks of the server, and the start and the end
 * of a thread.
 */

static void do_set_market_status(const me_task *t)
{
    market_lock_write(t->market);
    market_set_status(t->market, t->status.status);
    market_unlock(t->market);
}

/* the snapshot barrier; then, before any other request, the records up to
 * the snapshot go to the binlog, which starts a new file after them */
static void do_snapshot(void)
{
    uint64_t index = snapshot_barrier();
    binlog_snapshot_flush(index);
}

static void on_writer_task(nw_exe *exe, void *data, size_t size)
{
    const me_task *task = data;
    switch (task->type) {
    case TASK_REQUEST:
        do_request(task);
        break;
    case TASK_FLUSH:
        binlog_flush_round(task->flush.final);
        break;
    case TASK_SNAPSHOT:
        do_snapshot();
        break;
    case TASK_SET_MARKET_STATUS:
        do_set_market_status(task);
        break;
    case TASK_DURABLE:
        break;              /* what it is for is just below */
    default:
        break;
    }
    /* what the task wrote to the binlog is one request: whole or nothing */
    binlog_request_end();
    defer_seal(tl_defer);
    defer_release(tl_defer);
}

/* the group of a writer, NULL for a shared one */
static const char *writer_group(int index)
{
    for (size_t i = 0; i < market_count(); i++) {
        const market_t *market = market_at(i);
        if (market->writer_group[0] != '\0' && market->writer == index)
            return market->writer_group;
    }
    return NULL;
}

static int on_writer_start(nw_exe *exe)
{
    tl_defer = calloc(1, sizeof(defer_buf));
    if (tl_defer == NULL)
        return -1;
    int index = (int)(intptr_t)exe->privdata;
    /* the writer of a group by its name, to be told apart in top -H */
    char name[16];
    const char *group = writer_group(index);
    if (group)
        snprintf(name, sizeof(name), "me_w%s", group);    /* 15 characters at most: WRITER_GROUP_MAX_LEN */
    else
        snprintf(name, sizeof(name), "me_writer%d", index);
    pthread_setname_np(pthread_self(), name);
    log_info("writer %d started: %s", index, group ? group : "shared");
    return binlog_thread_init(index);
}

/* the last tasks are done, the final round of the binlog is handed over:
 * once it is written, what waits goes, before the server and the output
 * are stopped */
static void on_writer_stop(nw_exe *exe)
{
    defer_buf *p = tl_defer;
    defer_release(p);
    while (p->end > 0) {
        usleep(100);
        defer_release(p);
    }
    free(p->data);
    free(p);
    tl_defer = NULL;
    binlog_thread_fini();
}

/*
 * Other threads: tasks for the writers. The IO threads post requests, the
 * thread of the binlog what is written, the main thread what all of them
 * do.
 */

int writer_post_market(const market_t *m, const me_task *task, size_t size)
{
    return nw_exe_add(writers[m->writer], task, size);
}

int writer_post_user(uint32_t user_id, const me_task *task, size_t size)
{
    uint32_t shared = user_id % (uint32_t)settings.writer_num;
    return nw_exe_add(writers[market_group_count() + (int)shared], task, size);
}

void writer_notify(void)
{
    if (writers == NULL)
        return;
    me_task t;
    memset(&t, 0, sizeof(t));
    t.type = TASK_DURABLE;
    /* a writer whose queue is full is busy: it looks after its next task */
    for (int i = 0; i < writer_count(); i++)
        nw_exe_add(writers[i], &t, sizeof(t));
}

static void post_wait(nw_exe *exe, const me_task *task)
{
    while (nw_exe_add(exe, task, sizeof(me_task)) < 0)
        usleep(100);
}

void writer_post_all(const me_task *task)
{
    for (int i = 0; i < writer_count(); i++)
        post_wait(writers[i], task);
}

void writer_flush_round(bool final)
{
    me_task t;
    memset(&t, 0, sizeof(t));
    t.type = TASK_FLUSH;
    t.flush.final = final;
    writer_post_all(&t);
}

uint32_t writer_queued(void)
{
    uint32_t n = 0;
    for (int i = 0; writers && i < writer_count(); i++) {
        uint32_t tasks;
        nw_exe_pending(writers[i], &tasks, NULL);
        n += tasks;
    }
    return n;
}

/*
 * The main thread: start and stop.
 */

int writer_count(void)
{
    return market_group_count() + settings.writer_num;
}

int init_writer(void)
{
    int count = writer_count();
    writers = calloc((size_t)count, sizeof(nw_exe *));
    if (writers == NULL)
        return -1;
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_size = settings.worker_queue;
    cfg.spin_timeout = settings.worker_spin_us / 1e6;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_writer_task;
    type.on_thread_start = on_writer_start;
    type.on_thread_stop = on_writer_stop;
    for (int i = 0; i < count; i++) {
        writers[i] = nw_exe_create(&cfg, &type, (void *)(intptr_t)i);
        if (writers[i] == NULL)
            return -1;
    }
    return 0;
}

void fini_writer(void)
{
    for (int i = 0; writers && i < writer_count(); i++)
        nw_exe_stop(writers[i]);
}
