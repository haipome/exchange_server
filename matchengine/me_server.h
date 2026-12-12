/*
 * The rpc server: the IO threads read a request, check its parameters,
 * and hand it to a writer (by user) or a reader thread as a task.
 */

# ifndef _ME_SERVER_H_
# define _ME_SERVER_H_

# include <stdint.h>
# include <stdbool.h>

# include "ut_rpc_svr.h"
# include "ut_json.h"
# include "me_market.h"
# include "me_match.h"

enum {
    TASK_REQUEST = 1,       /* a request of a client */
    TASK_FLUSH,             /* hand the binlog over: writers */
    TASK_SNAPSHOT,          /* wait at the barrier of a snapshot: writers and readers */
    TASK_MARKET_STATUS,     /* suspend or resume a market (cli): a writer */
};

/* a request, checked, as the IO thread hands it to a writer or a reader */
typedef struct me_task {
    uint32_t       type;
    uint32_t       command;
    uint64_t       ses_id;
    uint32_t       sequence;
    uint64_t       req_id;
    uint32_t       user_id;
    market_t      *market;
    const asset_t *asset;
    union {
        struct {
            char     business[BUSINESS_NAME_MAX_LEN + 1];
            uint64_t business_id;
            dec_t    amount;        /* update: signed, the change */
        } funds;
        struct {
            uint32_t side;
            uint32_t option;
            dec_t    amount;
            dec_t    price;
            char     source[SOURCE_MAX_LEN + 1];
        } put;
        struct {
            uint64_t order_id;
        } order;
        struct {
            uint32_t limit;
        } depth;
        struct {
            uint64_t offset;
            uint64_t limit;
        } pending;
        struct {
            uint32_t count;         /* asset ids in tail, 0 for all */
        } query;
        struct {
            uint64_t round;
            bool     final;
        } flush;
        struct {
            uint32_t status;
        } status;
    };
    uint32_t tail_len;
    char     tail[];               /* detail of an update, asset ids of a query */
} me_task;

# define ME_TASK_TAIL_MAX 4096

int init_server(void);
/* no more requests: new ones are refused (service unavailable), no new
 * connection is taken */
void stop_server(void);
/* close the connections and free the server, once the writers and readers
 * are stopped: they send replies through it */
void fini_server(void);

/*
 * Replies, from any thread. A result is written with the writer that
 * reply_begin gives (of the calling thread), as one JSON value, and sent
 * by reply_end; reply_error, reply_success and reply_order hand the
 * values to the IO thread of the connection instead.
 */
void reply_error(const me_task *task, int code);
json_writer *reply_begin(void);
void reply_end(const me_task *task, json_writer *w);
/* "success", or an order: the values go to the IO thread of the
 * connection, which writes the JSON (writers send these: their time is the
 * scarce one) */
void reply_success(const me_task *task);
void reply_order(const me_task *task, const order_t *order);

/* an order as JSON */
void write_order(json_writer *w, const order_t *order);

# endif
