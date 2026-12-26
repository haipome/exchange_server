/*
 * The server: the queries of K-lines, tickers and trades, over rpc. The body
 * of a request is a JSON array of parameters, the reply {"error", "result",
 * "id"}, as with the matching engine.
 *
 * Threads: the main thread accepts, and hands each connection to a worker
 * thread of rpc_svr. A worker has its own pool of connections to Redis
 * (as_redis), and waits for none of its queries: a request stays on its
 * thread from the first byte to the reply, with no lock.
 */

# include <inttypes.h>
# include <stdlib.h>
# include <string.h>

# include "kr_bars.h"
# include "kr_config.h"
# include "kr_server.h"
# include "kr_ticker.h"
# include "ut_define.h"

/* bars of a query at most */
# define BARS_MAX           1000
/* hours of the time zones there are */
# define TZ_MIN             (-12)
# define TZ_MAX             14
/* a time of a query, seconds since the epoch, is below this: the year 5138 */
# define TIME_MAX           INT64_C(100000000000)

/* a query that waits for Redis */
typedef struct pending_query {
    uint64_t    ses_id;             /* the connection to answer on */
    uint32_t    command;
    uint32_t    sequence;
    uint64_t    req_id;
    uint32_t    market_id;
    uint32_t    limit;
    bar_range   range;              /* of CMD_KLINE_QUERY */
} pending_query;

/* made by the main thread before a request can come, then only read */
static rpc_svr *svr;

/* of each worker thread */
static __thread as_redis_pool *pool;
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
    pkg.command = pending->command;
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

/*
 * The worker threads: the results, from the answers of Redis. Each returns -1
 * if the answers are not what the writer writes.
 */

/* the first answer of a transaction with last_id: 0 for a market with no trade */
static void put_last_id(json_writer *json, const redisReply *answer)
{
    uint64_t last_id = 0;
    if (answer->type == REDIS_REPLY_STRING)
        last_id = strtoull(answer->str, NULL, 10);
    json_add_uint(json, "last_id", last_id);
}

/* {"last_id", "bars": [...]}: last_id, the bar before the range, those in it */
static int put_bars(json_writer *json, const pending_query *pending, const redisReply *exec)
{
    if (exec->type != REDIS_REPLY_ARRAY || exec->elements != 3)
        return -1;
    json_begin_obj(json);
    put_last_id(json, exec->element[0]);
    json_put_key(json, "bars");
    int64_t kept_from = 0;
    int64_t keep = kline_intervals[pending->range.interval->stored].keep;
    if (keep > 0)
        kept_from = (int64_t)nw_loop_now() - keep;
    if (range_put_bars(&pending->range, exec->element[1], exec->element[2], kept_from, json) < 0)
        return -1;
    json_end_obj(json);
    return 0;
}

/* {"last_id", "trades": [...]}: last_id, the trades */
static int put_trades(json_writer *json, const redisReply *exec)
{
    if (exec->type != REDIS_REPLY_ARRAY || exec->elements != 2)
        return -1;
    const redisReply *trades = exec->element[1];
    json_begin_obj(json);
    put_last_id(json, exec->element[0]);
    json_add_arr(json, "trades");
    for (size_t i = 0; i < trades->elements; i++)
        json_put_raw(json, trades->element[i]->str, trades->element[i]->len);
    json_end_arr(json);
    json_end_obj(json);
    return 0;
}

/* a ticker as it is, null if there is none. This and the next are from what
 * kr_ticker.c keeps */
static int put_ticker(json_writer *json, uint32_t market_id)
{
    const char *text = ticker_of(market_id);
    if (text != NULL)
        json_put_raw(json, text, strlen(text));
    else
        json_put_null(json);
    return 0;
}

static int put_tickers(json_writer *json)
{
    size_t size;
    const char *text = ticker_all(&size);
    if (text == NULL)
        return -1;
    json_put_raw(json, text, size);
    return 0;
}

/* answer: that of Redis, NULL for tickers */
static int put_result(json_writer *json, const pending_query *pending, const redisReply *answer)
{
    switch (pending->command) {
    case CMD_KLINE_QUERY:
        return put_bars(json, pending, answer);
    case CMD_TICKER_QUERY:
        return put_ticker(json, pending->market_id);
    case CMD_TICKER_LIST:
        return put_tickers(json);
    case CMD_TRADE_QUERY:
        return put_trades(json, answer);
    default:
        return -1;
    }
}

static void reply_result(const pending_query *pending, const redisReply *answer)
{
    json_writer *json = &reply_json;
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_null(json, "error");
    json_put_key(json, "result");
    int ret = put_result(json, pending, answer);
    json_add_uint(json, "id", pending->req_id);
    json_end_obj(json);
    size_t size;
    const char *body = NULL;
    if (ret == 0)
        body = json_writer_data(json, &size);
    if (body == NULL) {
        log_error("command %u, market %u: the reply can't be made", pending->command, pending->market_id);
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

static int check_market(const json_val *params, pending_query *query)
{
    /* market_id */
    if (get_uint32(params, 0, &query->market_id) < 0)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

/* kline.query: market_id, interval, end_time, limit[, tz] */
static int check_bars(const json_val *params, pending_query *query)
{
    int code = check_market(params, query);
    if (code != 0)
        return code;
    /* interval: "1s" ... "1M" */
    char name[8];
    if (get_name(params, 1, name, sizeof(name)) < 0)
        return ERR_INVALID_ARGUMENT;
    const interval_t *interval = interval_find(name);
    if (interval == NULL)
        return ERR_INVALID_ARGUMENT;
    /* end_time: bars that begin before it, 0 for now */
    int64_t end;
    if (json_arr_get_int(params, 2, &end) < 0)
        return ERR_INVALID_ARGUMENT;
    if (end < 0 || end > TIME_MAX)
        return ERR_INVALID_ARGUMENT;
    /* limit: 1 to BARS_MAX */
    uint32_t limit;
    if (get_uint32(params, 3, &limit) < 0)
        return ERR_INVALID_ARGUMENT;
    if (limit < 1 || limit > BARS_MAX)
        return ERR_INVALID_ARGUMENT;
    /* tz: whole hours east of UTC, 0 if it is not given */
    int64_t tz = 0;
    if (json_arr_size(params) > 4 && json_arr_get_int(params, 4, &tz) < 0)
        return ERR_INVALID_ARGUMENT;
    if (tz < TZ_MIN || tz > TZ_MAX)
        return ERR_INVALID_ARGUMENT;

    /* no bar begins later than now */
    int64_t now = (int64_t)nw_loop_now() + 1;
    if (end == 0 || end > now)
        end = now;
    range_set(&query->range, interval, end, limit, (int)tz);
    return 0;
}

/* trade.query: market_id, limit */
static int check_trades(const json_val *params, pending_query *query)
{
    int code = check_market(params, query);
    if (code != 0)
        return code;
    /* limit: 1 to trades_max */
    if (get_uint32(params, 1, &query->limit) < 0)
        return ERR_INVALID_ARGUMENT;
    if (query->limit < 1 || query->limit > settings.trades_max)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_params(const json_val *params, pending_query *query)
{
    switch (query->command) {
    case CMD_KLINE_QUERY:
        return check_bars(params, query);
    case CMD_TICKER_QUERY:
        return check_market(params, query);
    case CMD_TICKER_LIST:
        return 0;
    case CMD_TRADE_QUERY:
        return check_trades(params, query);
    default:
        return ERR_METHOD_NOT_FOUND;
    }
}

/*
 * The worker threads: the queries.
 */

static void on_answer(as_redis_reply *reply, void *privdata)
{
    pending_query *pending = privdata;
    switch (reply->status) {
    case AS_REDIS_OK:
        reply_result(pending, reply->reply);
        break;
    case AS_REDIS_ERROR:
        reply_error(pending, ERR_INTERNAL);
        break;
    case AS_REDIS_CONN_LOST:
        reply_error(pending, ERR_SERVICE_UNAVAILABLE);
        break;
    case AS_REDIS_TIMEOUT:
        reply_error(pending, ERR_SERVICE_TIMEOUT);
        break;
    case AS_REDIS_SHUTDOWN:
        /* the thread ends, its connections are closed already */
        break;
    }
    free(pending);
}

/* last_id and the bars in one transaction: so they agree. With them the last
 * bar before the range, whose close fills a gap at its start */
static int send_bars(pending_query *pending)
{
    const bar_range *range = &pending->range;
    char id_key[KLINE_KEY_SIZE];
    char key[KLINE_KEY_SIZE];
    kline_key(id_key, sizeof(id_key), pending->market_id, "last_id");
    kline_key(key, sizeof(key), pending->market_id, kline_intervals[range->interval->stored].name);
    long long first = range->first;
    long long end = interval_move(range->interval, range->last, 1);
    as_redis_batch *batch = as_redis_batch_new();
    if (batch == NULL)
        return -1;
    as_redis_batch_add(batch, "MULTI");
    as_redis_batch_add(batch, "GET %s", id_key);
    as_redis_batch_add(batch, "ZREVRANGEBYSCORE %s (%lld -inf LIMIT 0 1", key, first);
    as_redis_batch_add(batch, "ZRANGEBYSCORE %s %lld (%lld", key, first, end);
    as_redis_batch_add(batch, "EXEC");
    return as_redis_batch_send(pool, batch, on_answer, pending);
}

static int send_trades(pending_query *pending)
{
    char id_key[KLINE_KEY_SIZE];
    char key[KLINE_KEY_SIZE];
    kline_key(id_key, sizeof(id_key), pending->market_id, "last_id");
    kline_key(key, sizeof(key), pending->market_id, "trades");
    as_redis_batch *batch = as_redis_batch_new();
    if (batch == NULL)
        return -1;
    as_redis_batch_add(batch, "MULTI");
    as_redis_batch_add(batch, "GET %s", id_key);
    as_redis_batch_add(batch, "LRANGE %s 0 %u", key, pending->limit - 1);
    as_redis_batch_add(batch, "EXEC");
    return as_redis_batch_send(pool, batch, on_answer, pending);
}

static void on_tickers_there(int code, void *privdata)
{
    pending_query *pending = privdata;
    if (code == 0)
        reply_result(pending, NULL);
    else if (code > 0)
        reply_error(pending, code);
    free(pending);
}

static int send_tickers(pending_query *pending)
{
    int ret = ticker_refresh(on_tickers_there, pending);
    if (ret == 1) {
        on_tickers_there(0, pending);
        return 0;
    }
    return ret;
}

static int send_query(pending_query *pending)
{
    switch (pending->command) {
    case CMD_KLINE_QUERY:
        return send_bars(pending);
    case CMD_TICKER_QUERY:
    case CMD_TICKER_LIST:
        return send_tickers(pending);
    case CMD_TRADE_QUERY:
        return send_trades(pending);
    default:
        return -1;
    }
}

/* 0, or the code of the error to answer with */
static int start_query(const pending_query *request)
{
    pending_query *pending = malloc(sizeof(pending_query));
    if (pending == NULL)
        return ERR_INTERNAL;
    *pending = *request;
    if (send_query(pending) < 0) {
        /* Redis is away, or too many queries wait for it */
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
    request.command = pkg->command;
    request.sequence = pkg->sequence;
    request.req_id = pkg->req_id;

    json_val *params = json_parse(pkg->body, pkg->body_size, 0, NULL);
    int code = ERR_INVALID_ARGUMENT;
    if (json_is_arr(params))
        code = check_params(params, &request);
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

static void on_redis_error(const char *message)
{
    log_error("redis: %s", message);
}

/* a query that failed: its caller is told a code only */
static void on_redis_done(as_redis_status status, double seconds, const char *command, const char *message)
{
    if (status == AS_REDIS_OK)
        log_debug("redis: %.3f s: %s", seconds, command);
    else if (status != AS_REDIS_SHUTDOWN)
        log_error("redis: %s, after %.3f s: %s", message, seconds, command);
}

/*
 * The worker threads: start and stop.
 */

static int on_thread_start(rpc_svr *server, uint32_t index)
{
    as_redis_cfg cfg = settings.redis;
    cfg.on_error = on_redis_error;
    cfg.on_done = on_redis_done;
    pool = as_redis_create(&cfg);
    if (pool == NULL) {
        log_error("worker %u can't be started: no pool of Redis", index);
        return -1;
    }
    ticker_thread_start(pool);
    json_writer_init(&reply_json, 0);
    log_info("worker %u started", index);
    return 0;
}

static void on_thread_stop(rpc_svr *server, uint32_t index)
{
    if (pool == NULL)
        return;
    as_redis_release(pool);
    ticker_thread_stop();
    json_writer_clear(&reply_json);
}

/*
 * The main thread.
 */

int init_server(void)
{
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
}
