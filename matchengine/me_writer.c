/*
 * The writer threads and the commands that change the state, see me_writer.h.
 */

# define _GNU_SOURCE

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <unistd.h>
# include <pthread.h>

# include "me_writer.h"
# include "me_config.h"
# include "me_binlog.h"
# include "me_funds.h"
# include "me_order.h"
# include "me_snapshot.h"
# include "me_market.h"
# include "nw_exe.h"
# include "ut_log.h"

static nw_exe **writers;

/*
 * The requests: a function each, which replies.
 */

static void do_asset_update(const me_task *t)
{
    char detail[ME_TASK_TAIL_MAX + 1];
    memcpy(detail, t->tail, t->tail_len);
    detail[t->tail_len] = '\0';
    int ret = funds_update(t->user_id, t->asset, t->funds.business, t->funds.business_id, t->funds.amount,
            t->tail_len ? detail : NULL);
    if (ret)
        reply_error(t, ret);
    else
        reply_success(t);
}

/* an order request: under the write lock of its market, the reply written
 * after the lock is let go */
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
    reply_order_result(t, ret, &result);
}

static void do_cancel(const me_task *t)
{
    order_t result;
    market_lock_write(t->market);
    int ret = order_cancel(t->market, t->user_id, t->order.order_id, &result);
    market_unlock(t->market);
    reply_order_result(t, ret, &result);
}

static void do_request(const me_task *t)
{
    switch (t->command) {
    case CMD_ASSET_UPDATE:
        do_asset_update(t);
        break;
    case CMD_ORDER_PUT_LIMIT:
        do_put_limit(t);
        break;
    case CMD_ORDER_CANCEL:
        do_cancel(t);
        break;
    default:
        reply_error(t, ERR_METHOD_NOT_FOUND);
        break;
    }
}

/*
 * The work of the server.
 */

static void do_market_status(const me_task *t)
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
    const me_task *t = data;
    switch (t->type) {
    case TASK_REQUEST:
        do_request(t);
        break;
    case TASK_FLUSH:
        binlog_flush_thread(t->flush.round, t->flush.final);
        break;
    case TASK_SNAPSHOT:
        do_snapshot();
        break;
    case TASK_MARKET_STATUS:
        do_market_status(t);
        break;
    default:
        break;
    }
    /* what the task wrote to the binlog is one request: whole or nothing */
    binlog_request_end();
}

/* the dedicated market of a writer, NULL for a shared one */
static const market_t *dedicated_market(int index)
{
    for (size_t i = 0; i < market_count(); i++) {
        const market_t *m = market_at(i);
        if (m->dedicated && m->writer == index)
            return m;
    }
    return NULL;
}

static int on_writer_start(nw_exe *exe)
{
    int index = (int)(intptr_t)exe->privdata;
    /* a dedicated one by its market, to be told apart in top -H */
    char name[16];
    const market_t *m = dedicated_market(index);
    if (m)
        snprintf(name, sizeof(name), "me_w%.11s", m->name);    /* 15 characters at most */
    else
        snprintf(name, sizeof(name), "me_writer%d", index);
    pthread_setname_np(pthread_self(), name);
    return binlog_thread_init((int)(intptr_t)exe->privdata);
}

static void on_writer_stop(nw_exe *exe)
{
    binlog_thread_fini();
}

/*
 * The threads.
 */

int writer_count(void)
{
    return market_dedicated_count() + settings.writer_num;
}

int init_writer(void)
{
    int n = writer_count();
    writers = calloc((size_t)n, sizeof(nw_exe *));
    if (writers == NULL)
        return -1;
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_size = settings.writer_queue;
    cfg.spin_timeout = settings.worker_spin_us / 1e6;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_writer_task;
    type.on_thread_start = on_writer_start;
    type.on_thread_stop = on_writer_stop;
    for (int i = 0; i < n; i++) {
        writers[i] = nw_exe_create(&cfg, &type, (void *)(intptr_t)i);
        if (writers[i] == NULL)
            return -1;
    }
    return 0;
}

int writer_post_market(const market_t *m, const me_task *task, size_t size)
{
    return nw_exe_add(writers[m->writer], task, size);
}

int writer_post_user(uint32_t user_id, const me_task *task, size_t size)
{
    uint32_t shared = user_id % (uint32_t)settings.writer_num;
    return nw_exe_add(writers[market_dedicated_count() + (int)shared], task, size);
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
    static uint64_t round;
    me_task t;
    memset(&t, 0, sizeof(t));
    t.type = TASK_FLUSH;
    t.flush.round = ++round;
    t.flush.final = final;
    writer_post_all(&t);
}

void fini_writer(void)
{
    for (int i = 0; writers && i < writer_count(); i++)
        nw_exe_stop(writers[i]);
}

uint32_t writer_pending(void)
{
    uint32_t n = 0;
    for (int i = 0; writers && i < writer_count(); i++)
        n += nw_exe_pending(writers[i]);
    return n;
}
