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

# include <inttypes.h>
# include <math.h>
# include <stdlib.h>
# include <string.h>

# include "hr_config.h"
# include "hr_query.h"
# include "hr_server.h"

/* rows of a page at most */
# define LIMIT_MAX          100
/* seconds since the epoch, below which a time has to be: the year 5138 */
# define TIME_MAX           1e11

/* a query that waits for MySQL */
typedef struct pending_query {
    uint64_t      ses_id;           /* the connection to answer on */
    uint32_t      sequence;
    uint64_t      req_id;
    history_query query;
} pending_query;

/* made by the main thread before a request can come, then only read */
static rpc_svr *svr;

/* of each worker thread */
static __thread as_mysql_pool *pool;
static __thread json_writer    reply_json;

/*
 * The worker threads: the replies.
 */

static const char *error_text(int code)
{
    switch (code) {
    case ERR_INVALID_ARGUMENT:
        return "invalid argument";
    case ERR_SERVICE_UNAVAILABLE:
        return "service unavailable";
    case ERR_METHOD_NOT_FOUND:
        return "method not found";
    case ERR_SERVICE_TIMEOUT:
        return "service timeout";
    default:
        return "internal error";
    }
}

static void send_reply(const pending_query *pending, int code, const char *body, size_t size)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = pending->query.command;
    pkg.pkg_type = RPC_PKG_TYPE_REPLY;
    pkg.sequence = pending->sequence;
    pkg.req_id = pending->req_id;
    pkg.result = (uint32_t)code;
    pkg.body = (void *)body;
    pkg.body_size = (uint32_t)size;
    if (rpc_svr_send(svr, pending->ses_id, &pkg) < 0)
        log_debug("reply to connection %"PRIu64" not sent: the client is gone", pending->ses_id);
}

static void reply_error(const pending_query *pending, int code)
{
    json_writer *json = &reply_json;
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_obj(json, "error");
    json_add_int(json, "code", code);
    json_add_str(json, "message", error_text(code));
    json_end_obj(json);
    json_add_null(json, "result");
    json_add_uint(json, "id", pending->req_id);
    json_end_obj(json);
    size_t size;
    const char *body = json_writer_data(json, &size);
    if (body == NULL) {
        /* the client waits for its own timeout */
        log_error("no memory for the reply of an error");
        return;
    }
    send_reply(pending, code, body, size);
}

static void reply_rows(const pending_query *pending, MYSQL_RES *res)
{
    json_writer *json = &reply_json;
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_null(json, "error");
    json_put_key(json, "result");
    query_result(&pending->query, res, json);
    json_add_uint(json, "id", pending->req_id);
    json_end_obj(json);
    size_t size;
    const char *body = json_writer_data(json, &size);
    if (body == NULL) {
        log_error("command %u, user %u: the reply can't be made: %d", pending->query.command, pending->query.user_id,
                json_writer_error(json));
        reply_error(pending, ERR_INTERNAL);
        return;
    }
    send_reply(pending, 0, body, size);
}

/*
 * The worker threads: the parameters. Each check returns 0, or the code of
 * the error.
 */

static int get_uint32(const json_val *params, size_t i, uint32_t *out)
{
    uint64_t v;
    if (json_arr_get_uint(params, i, &v) < 0 || v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static int get_name(const json_val *params, size_t i, char *out, size_t size)
{
    const char *s;
    if (json_arr_get_str(params, i, &s) < 0)
        return -1;
    size_t len = json_get_len(json_arr_get(params, i));
    if (len >= size || strlen(s) != len)
        return -1;
    memcpy(out, s, len + 1);
    return 0;
}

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
    if (get_uint32(params, i + 1, &query->limit) < 0)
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

/* history.orders and history.trades: user_id, market_id, side, start_time, end_time, before_id, limit */
static int check_market_page(const json_val *params, history_query *query)
{
    /* user_id */
    if (get_uint32(params, 0, &query->user_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* market_id: 0 for all */
    if (get_uint32(params, 1, &query->market_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* side: 1 ask, 2 bid, 0 for both */
    if (get_uint32(params, 2, &query->side) < 0)
        return ERR_INVALID_ARGUMENT;
    if (query->side != 0 && query->side != MARKET_ORDER_SIDE_ASK && query->side != MARKET_ORDER_SIDE_BID)
        return ERR_INVALID_ARGUMENT;
    return check_time_page(params, 3, query);
}

/* user_id, order_id: the begin of history.order_detail and history.order_trades */
static int check_order(const json_val *params, history_query *query)
{
    /* user_id */
    if (get_uint32(params, 0, &query->user_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* order_id: not 0 */
    if (json_arr_get_uint(params, 1, &query->order_id) < 0)
        return ERR_INVALID_ARGUMENT;
    if (query->order_id == 0)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

/* history.order_trades: user_id, order_id, before_id, limit */
static int check_order_trades(const json_val *params, history_query *query)
{
    int code = check_order(params, query);
    if (code != 0)
        return code;
    return check_page(params, 2, query);
}

/* history.balances: user_id, asset_id, business, start_time, end_time, before_id, limit */
static int check_balances(const json_val *params, history_query *query)
{
    /* user_id */
    if (get_uint32(params, 0, &query->user_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* asset_id: 0 for all */
    if (get_uint32(params, 1, &query->asset_id) < 0)
        return ERR_INVALID_ARGUMENT;
    /* business: "" for all */
    if (get_name(params, 2, query->business, sizeof(query->business)) < 0)
        return ERR_INVALID_ARGUMENT;
    return check_time_page(params, 3, query);
}

static int check_params(const json_val *params, history_query *query)
{
    switch (query->command) {
    case CMD_HISTORY_ORDERS:
    case CMD_HISTORY_TRADES:
        return check_market_page(params, query);
    case CMD_HISTORY_ORDER_DETAIL:
        return check_order(params, query);
    case CMD_HISTORY_ORDER_TRADES:
        return check_order_trades(params, query);
    case CMD_HISTORY_BALANCES:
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

/* 0, or the code of the error to answer with */
static int start_query(const pending_query *request)
{
    char sql[QUERY_SQL_SIZE];
    query_sql(&request->query, sql, sizeof(sql));
    const char *params[] = { request->query.business };
    int param_count = 0;
    if (request->query.business[0] != '\0')
        param_count = 1;

    pending_query *pending = malloc(sizeof(pending_query));
    if (pending == NULL)
        return ERR_INTERNAL;
    *pending = *request;
    if (as_mysql_query(pool, sql, param_count, params, on_rows, pending) < 0) {
        /* MySQL is away, or too many queries wait for it */
        free(pending);
        return ERR_SERVICE_UNAVAILABLE;
    }
    return 0;
}

static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->pkg_type != RPC_PKG_TYPE_REQUEST)
        return;
    pending_query request;
    memset(&request, 0, sizeof(request));
    request.ses_id = ses->id;
    request.sequence = pkg->sequence;
    request.req_id = pkg->req_id;
    request.query.command = pkg->command;

    json_val *params = json_parse(pkg->body, pkg->body_size, 0, NULL);
    int code = ERR_INVALID_ARGUMENT;
    if (json_is_arr(params))
        code = check_params(params, &request.query);
    json_free(params);
    if (code == 0)
        code = start_query(&request);
    if (code != 0)
        reply_error(&request, code);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    log_error("rpc: %s: %s", nw_sock_human_addr(&ses->peer_addr), msg);
}

static void on_mysql_error(const char *message)
{
    log_error("mysql: %s", message);
}

/* a query that failed: its caller is told a code only */
static void on_mysql_done(as_mysql_status status, double seconds, const char *sql, const char *message)
{
    if (status == AS_MYSQL_OK)
        log_debug("mysql: %.3f s: %s", seconds, sql);
    else if (status != AS_MYSQL_SHUTDOWN)
        log_error("mysql: %s, after %.3f s: %s", message, seconds, sql);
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
    type.on_error_msg = on_error_msg;
    type.on_thread_start = on_thread_start;
    type.on_thread_stop = on_thread_stop;
    svr = rpc_svr_create(&settings.svr, &type, NULL);
    if (svr == NULL)
        return -1;
    return rpc_svr_start(svr);
}

void fini_server(void)
{
    rpc_svr_release(svr);
    mysql_library_end();
}
