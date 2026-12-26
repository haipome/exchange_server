/*
 * The server: the queries of the history, over rpc. The body of a request
 * is a JSON array of parameters, the reply {"error", "result", "id"}, as
 * with the matching engine.
 *
 * Threads: the main thread accepts, and hands each connection to a worker
 * thread of rpc_svr. A worker has its own pool of connections to MySQL
 * (as_mysql), and waits for none of its queries: a request stays on its
 * thread from the first byte to the reply, with no lock.
 */

# include <errno.h>
# include <inttypes.h>
# include <math.h>
# include <stdlib.h>
# include <string.h>

# include "hr_config.h"
# include "hr_query.h"
# include "hr_server.h"
# include "ut_jsonrpc.h"
# include "ut_misc.h"

/* rows of a page at most */
# define LIMIT_MAX          100
/* seconds after which a query is slow, for the log */
# define SLOW_QUERY         1.0
/* seconds since the epoch, below which a time has to be: the year 5138 */
# define TIME_MAX           1e11

/* a query that waits for MySQL */
typedef struct pending_query {
    jsonrpc_request request;
    history_query   query;
} pending_query;

/* made by the main thread before a request can come, then only read */
static rpc_svr *svr;

/* of each worker thread */
static __thread as_mysql_pool *pool;
static __thread json_writer    reply_json;
static __thread log_limit      refused;        /* queries that did not go to MySQL */

/*
 * The worker threads: the replies.
 */

static void reply_error(const pending_query *pending, int code)
{
    jsonrpc_reply_error(svr, &pending->request, code, &reply_json);
}

static void reply_rows(const pending_query *pending, MYSQL_RES *res)
{
    json_writer *json = &reply_json;
    jsonrpc_begin_result(json);
    query_result(&pending->query, res, json);
    jsonrpc_end_result(json, pending->request.req_id);
    jsonrpc_reply_result(svr, &pending->request, json);
}

/*
 * The worker threads: the parameters. Each check returns 0, or the code of
 * the error.
 */

/* a time: seconds since the epoch, with decimals or not, as in the replies */
static int get_time(const json_val *params, size_t i, uint64_t *out)
{
    double seconds;
    if (json_arr_get_real(params, i, &seconds) < 0)
        return -1;
    if (!(seconds >= 0 && seconds < TIME_MAX))
        return -1;
    *out = (uint64_t)llround(seconds * 1e6);
    return 0;
}

/* the end of the parameters of every query of a page */
static int check_page(const json_val *params, size_t i, history_query *query)
{
    /* before_id: rows with a smaller id only, 0 for the newest */
    if (json_arr_get_uint(params, i, &query->before_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* limit: 1 to LIMIT_MAX rows */
    if (jsonrpc_get_uint32(params, i + 1, &query->limit) < 0)
        return ERR_INVALID_ARGUMENT;
    if (query->limit < 1 || query->limit > LIMIT_MAX)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

/* start_time and end_time, then the page */
static int check_time_page(const json_val *params, size_t i, history_query *query)
{
    /* start_time: from this time on, 0 for the oldest */
    if (get_time(params, i, &query->start_time) < 0)
        return ERR_INVALID_ARGUMENT;
    /* end_time: before this time, 0 for the newest */
    if (get_time(params, i + 1, &query->end_time) < 0)
        return ERR_INVALID_ARGUMENT;
    return check_page(params, i + 2, query);
}

/* order.finished and trade.query_user: user_id, market_id, side, start_time, end_time, before_id, limit */
static int check_market_page(const json_val *params, history_query *query)
{
    /* user_id */
    if (jsonrpc_get_uint32(params, 0, &query->user_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* market_id: 0 for all */
    if (jsonrpc_get_uint32(params, 1, &query->market_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* side: 1 ask, 2 bid, 0 for both */
    if (jsonrpc_get_uint32(params, 2, &query->side) < 0)
        return ERR_INVALID_ARGUMENT;
    if (query->side != 0 && query->side != MARKET_ORDER_SIDE_ASK && query->side != MARKET_ORDER_SIDE_BID)
        return ERR_INVALID_ARGUMENT;
    return check_time_page(params, 3, query);
}

/* user_id, order_id: the begin of order.finished_detail and trade.query_order */
static int check_order(const json_val *params, history_query *query)
{
    /* user_id */
    if (jsonrpc_get_uint32(params, 0, &query->user_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* order_id: not 0 */
    if (json_arr_get_uint(params, 1, &query->order_id) < 0)
        return ERR_INVALID_ARGUMENT;
    if (query->order_id == 0)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

/* trade.query_order: user_id, order_id, before_id, limit */
static int check_order_trades(const json_val *params, history_query *query)
{
    int code = check_order(params, query);
    if (code != 0)
        return code;
    return check_page(params, 2, query);
}

/* asset.history: user_id, asset_id, business, start_time, end_time, before_id, limit */
static int check_balances(const json_val *params, history_query *query)
{
    /* user_id */
    if (jsonrpc_get_uint32(params, 0, &query->user_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* asset_id: 0 for all */
    if (jsonrpc_get_uint32(params, 1, &query->asset_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* business: "" for all */
    if (jsonrpc_get_str(params, 2, query->business, sizeof(query->business)) < 0)
        return ERR_INVALID_ARGUMENT;
    return check_time_page(params, 3, query);
}

static int check_params(const json_val *params, history_query *query)
{
    switch (query->command) {
    case CMD_ORDER_FINISHED:
    case CMD_TRADE_QUERY_USER:
        return check_market_page(params, query);
    case CMD_ORDER_FINISHED_DETAIL:
        return check_order(params, query);
    case CMD_TRADE_QUERY_ORDER:
        return check_order_trades(params, query);
    case CMD_ASSET_HISTORY:
        return check_balances(params, query);
    default:
        return ERR_METHOD_NOT_FOUND;
    }
}

/*
 * The worker threads: the queries.
 */

static void on_rows(as_mysql_reply *reply, void *privdata)
{
    pending_query *pending = privdata;
    switch (reply->status) {
    case AS_MYSQL_OK:
        reply_rows(pending, reply->res);
        break;
    case AS_MYSQL_SQL_ERROR:
        reply_error(pending, ERR_INTERNAL);
        break;
    case AS_MYSQL_CONN_LOST:
        reply_error(pending, ERR_SERVICE_UNAVAILABLE);
        break;
    case AS_MYSQL_TIMEOUT:
        reply_error(pending, ERR_SERVICE_TIMEOUT);
        break;
    case AS_MYSQL_SHUTDOWN:
        /* the thread ends, its connections are closed already */
        break;
    }
    free(pending);
}

/* MySQL is away, or too many queries wait for it */
static void log_refused(void)
{
    uint32_t count = log_limit_add(&refused, nw_loop_monotonic());
    if (count > 0)
        log_warn("%u queries refused: MySQL is away, or too many wait for it", count);
}

/* 0, or the code of the error to answer with */
static int start_query(const pending_query *checked)
{
    char sql[QUERY_SQL_SIZE];
    query_sql(&checked->query, sql, sizeof(sql));
    const char *params[] = { checked->query.business };
    int param_count = 0;
    if (checked->query.business[0] != '\0')
        param_count = 1;

    pending_query *pending = malloc(sizeof(pending_query));
    if (pending == NULL)
        return ERR_INTERNAL;
    *pending = *checked;
    if (as_mysql_query(pool, sql, param_count, params, on_rows, pending) < 0) {
        /* MySQL is away, or too many queries wait for it */
        free(pending);
        log_refused();
        return ERR_SERVICE_UNAVAILABLE;
    }
    return 0;
}

static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->pkg_type != RPC_PKG_TYPE_REQUEST)
        return;
    pending_query pending;
    memset(&pending, 0, sizeof(pending));
    jsonrpc_set_request(&pending.request, ses, pkg);
    pending.query.command = pkg->command;

    log_trace("request: connection %"PRIu64", command %u, req_id %"PRIu64": %.*s", ses->id, pkg->command, pkg->req_id,
            (int)(pkg->body_size > 512 ? 512 : pkg->body_size), (const char *)pkg->body);
    json_val *params = json_parse(pkg->body, pkg->body_size, 0, NULL);
    int code = ERR_INVALID_ARGUMENT;
    if (json_is_arr(params))
        code = check_params(params, &pending.query);
    json_free(params);
    if (code == 0)
        code = start_query(&pending);
    if (code != 0) {
        log_debug("request: command %u from connection %"PRIu64" refused: %s", pkg->command, ses->id,
                jsonrpc_error_text(code));
        reply_error(&pending, code);
    }
}

static void on_open(nw_ses *ses)
{
    log_info("rpc: connection %"PRIu64" from %s", ses->id, nw_sock_human_addr(&ses->peer_addr));
}

static void on_close(nw_ses *ses)
{
    log_info("rpc: connection %"PRIu64" from %s closed", ses->id, nw_sock_human_addr(&ses->peer_addr));
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    log_error("rpc: %s: %s", nw_sock_human_addr(&ses->peer_addr), msg);
}

static void on_mysql_error(const char *message)
{
    log_error("mysql: %s", message);
}

/* every query. The caller of one that failed is told a code only */
static void on_mysql_done(as_mysql_status status, double seconds, const char *sql, const char *message)
{
    if (status == AS_MYSQL_SHUTDOWN)
        return;
    if (status != AS_MYSQL_OK)
        log_error("mysql: %s, after %.3f s: %s", message, seconds, sql);
    else if (seconds >= SLOW_QUERY)
        log_warn("mysql: slow, %.3f s: %s", seconds, sql);
    else
        log_debug("mysql: %.3f s: %s", seconds, sql);
}

/*
 * The worker threads: start and stop.
 */

static int on_thread_start(rpc_svr *server, uint32_t index)
{
    as_mysql_cfg cfg = settings.mysql;
    cfg.on_error = on_mysql_error;
    cfg.on_done = on_mysql_done;
    pool = as_mysql_create(&cfg);
    if (pool == NULL) {
        log_error("worker %u can't be started: no pool of MySQL", index);
        return -1;
    }
    json_writer_init(&reply_json, 0);
    log_info("worker %u started", index);
    return 0;
}

static void on_thread_stop(rpc_svr *server, uint32_t index)
{
    if (pool == NULL)
        return;
    as_mysql_release(pool);
    json_writer_clear(&reply_json);
    /* what the client library keeps for a thread */
    mysql_thread_end();
}

/*
 * The main thread.
 */

int init_server(void)
{
    /* before the threads: the first call of the library is for one thread only */
    if (mysql_library_init(0, NULL, NULL) != 0)
        return -1;
    rpc_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_recv_pkg;
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;
    type.on_thread_start = on_thread_start;
    type.on_thread_stop = on_thread_stop;
    svr = rpc_svr_create(&settings.svr, &type, NULL);
    if (svr == NULL)
        return -1;
    if (rpc_svr_start(svr) < 0) {
        log_error("can't listen: %s", strerror(errno));
        return -1;
    }
    for (uint32_t i = 0; i < settings.svr.bind_count; i++)
        log_info("rpc listens on %s", nw_sock_human_addr(&settings.svr.binds[i].addr));
    return 0;
}

void fini_server(void)
{
    rpc_svr_release(svr);
    mysql_library_end();
}
