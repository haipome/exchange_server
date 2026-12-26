/*
 * The rpc server: the IO threads read a request, check its parameters,
 * and hand it as a task to a writer (the writer of its market; asset.update
 * a shared writer by user) or to a reader.
 */

# ifndef _ME_SERVER_H_
# define _ME_SERVER_H_

# include <stdint.h>
# include <stdbool.h>

# include "ut_rpc_svr.h"
# include "ut_json.h"
# include "me_market.h"
# include "me_order.h"

/* the most levels of a side depth.query gives, and orders order.pending */
# define ME_DEPTH_LIMIT_MAX     1000
# define ME_PENDING_LIMIT_MAX   100
/* and in a reply of order.book */
# define ME_BOOK_LIMIT_MAX      100

enum {
    TASK_REQUEST = 1,       /* a request of a client */
    TASK_FLUSH,             /* hand the binlog over: writers */
    TASK_SNAPSHOT,          /* wait at the barrier of a snapshot: writers and readers */
    TASK_SET_MARKET_STATUS, /* suspend or resume a market (cli): its writer */
    TASK_DURABLE,           /* the binlog was written further: let go of what waits for it, writers */
};

/*
 * The parameters of each kind of task, a struct each. A new command that
 * needs parameters of its own adds a struct here and a member to the union
 * of me_task.
 */

/* asset.update */
typedef struct task_funds {
    char     business[BUSINESS_NAME_MAX_LEN + 1];
    uint64_t business_id;
    dec_t    amount;            /* the change, signed */
} task_funds;

/* order.put_limit, order.put_market */
typedef struct task_put {
    uint32_t side;
    uint32_t option;
    dec_t    amount;            /* of the stock; of a market bid: the money to spend */
    dec_t    price;             /* a limit order only */
    char     source[SOURCE_MAX_LEN + 1];
} task_put;

/* order.cancel, order.pending_detail */
typedef struct task_order {
    uint64_t order_id;
} task_order;

/* depth.query */
typedef struct task_depth {
    uint32_t limit;
    dec_t    interval;          /* the step of prices to merge into, 0 for none */
    uint64_t version;           /* the one the asker has, if has_version */
    bool     has_version;
} task_depth;

/* order.pending */
typedef struct task_pending {
    uint64_t offset;
    uint32_t limit;
} task_pending;

/* order.book */
typedef struct task_book {
    uint32_t side;
    uint32_t limit;
    bool     has_start;
    dec_t    price;             /* with has_start: from this price on */
    uint64_t order_id;          /* and there after this order, 0 for from the first */
} task_book;

/* asset.query: the asset ids are in the tail */
typedef struct task_query {
    uint32_t count;             /* 0 for all */
} task_query;

/* TASK_FLUSH */
typedef struct task_flush {
    bool     final;             /* the last one, before the stop */
} task_flush;

/* TASK_SET_MARKET_STATUS */
typedef struct task_status {
    uint32_t status;
} task_status;

/*
 * A task for a writer or a reader thread: a request, checked, as the IO
 * thread hands it over, or work of the server itself. What every task has,
 * then the parameters of its kind.
 */
typedef struct me_task {
    uint32_t       type;            /* TASK_ */
    uint32_t       command;         /* CMD_ of a request */

    /* where the reply goes */
    uint64_t       ses_id;
    uint32_t       sequence;
    uint64_t       req_id;

    /* who and what, for the requests that have them */
    uint32_t       user_id;
    market_t      *market;
    const asset_t *asset;

    union {
        task_funds   funds;
        task_put     put;
        task_order   order;
        task_depth   depth;
        task_pending pending;
        task_book    book;
        task_query   query;
        task_flush   flush;
        task_status  status;
    };

    uint32_t       tail_len;
    char           tail[];          /* asset.update: detail; asset.query: asset ids */
} me_task;

# define ME_TASK_TAIL_MAX 4096

int init_server(void);
/* no more requests: new ones are refused (service unavailable), no new
 * connection is taken. Returns once no IO thread is handing a request
 * over: what was taken is in the queues of the writers and readers */
void stop_server(void);
/* close the connections and free the server, once the writers and readers
 * are stopped: they send replies through it */
void fini_server(void);

/* whether the requests that change the state are refused, as busy, for the
 * binlog or the output is behind (why: for the log). The main thread looks
 * every tick (on_tick in me_main.c); the IO threads read the answer, one flag */
void server_refuse_changes(bool refuse, const char *why);
/* how many changes were refused so, since the start */
uint64_t server_changes_refused(void);

/* a reply a writer kept until the binlog held its request (me_writer.h):
 * as it is, or as "service unavailable" when the binlog broke first */
void reply_release(const void *data, size_t size);
void reply_release_failed(const void *data, size_t size);

/*
 * Replies, from any thread. A result is written with the JSON writer that
 * reply_begin gives (of the calling thread), as one JSON value, and sent
 * by reply_end. reply_error, reply_success and reply_order hand the values
 * to the IO thread of the connection instead; from a writer, once the
 * binlog holds the request (writer_defer).
 */
void reply_error(const me_task *task, int code);
/* the message of an error code, as a reply has it; for logs too */
const char *reply_error_text(int code);
json_writer *reply_begin(void);
void reply_end(const me_task *task, json_writer *w);
/* the JSON writer of reply_begin freed: called by a thread that replied,
 * as it ends */
void reply_thread_fini(void);
/* "success", or an order: the values go to the IO thread of the
 * connection, which writes the JSON (writers send these: their time is the
 * scarce one) */
void reply_success(const me_task *task);
void reply_order(const me_task *task, const order_t *order);

/* an order as JSON, in a reply (the output has text_order in me_message.c,
 * with short names) */
void write_order(json_writer *json, const order_t *order);
/* the reply of order.pending_detail: an order, open or finished lately */
void write_order_detail(json_writer *json, const order_t *order, bool finished);

# endif
