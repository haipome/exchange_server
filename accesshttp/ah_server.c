/*
 * The server: HTTP JSON-RPC in, rpc to the services out.
 *
 *     POST / {"id": 7, "method": "order.cancel", "params": [1, 1, 1001]}
 *
 * The method gives the service and the rpc command, the params are the body
 * of the rpc request, the id its req_id. The reply of a service is a
 * JSON-RPC response already, {"error", "result", "id"}, with the req_id as
 * its id: it goes back as it is, and is not parsed.
 *
 * One more service: its methods in method_list, and its section in
 * "services" of the config. Nothing else here knows one from another.
 *
 * Threads: the main thread accepts, and hands each connection to a worker
 * thread of nw_http_svr. A worker has its own rpc_pool to each service, so a
 * request stays on its thread from the first byte to the reply, with no
 * lock. The table of methods is made before the threads, and only read
 * after.
 */

# include <errno.h>
# include <inttypes.h>
# include <stdlib.h>
# include <string.h>

# include "ah_config.h"
# include "ah_server.h"
# include "ut_define.h"
# include "ut_dict.h"
# include "ut_json.h"
# include "ut_jsonrpc.h"
# include "ut_misc.h"

/* seconds after which the reply of a service is slow, for the log */
# define SLOW_REPLY     1.0

/* a method of JSON-RPC, and where it goes */
typedef struct method_t {
    const char *name;
    const char *service;            /* its name in the config */
    uint32_t    command;            /* of the rpc of that service */
    uint32_t    service_index;      /* in settings.services, found at the start */
} method_t;

/* a request sent to a service, that waits for its reply */
typedef struct pending_request {
    uint64_t        ses_id;         /* the HTTP connection to answer on */
    uint64_t        id;             /* the id of the JSON-RPC request */
    const method_t *method;
    double          start;          /* nw_loop_monotonic() when it was sent */
} pending_request;

/* what a worker thread has of its own */
typedef struct worker {
    nw_http_svr *svr;
    rpc_pool   **pools;             /* one for each of settings.services */
    json_writer  json;
    log_limit    refused;           /* requests that did not go to their service */
    log_limit    slow;              /* replies that came late */
} worker;

/* service_index is filled by the main thread before the workers start */
static method_t method_list[] = {
    { "asset.list",             "matchengine",   CMD_ASSET_LIST, 0 },
    { "asset.query",            "matchengine",   CMD_ASSET_QUERY, 0 },
    { "asset.update",           "matchengine",   CMD_ASSET_UPDATE, 0 },
    { "order.put_limit",        "matchengine",   CMD_ORDER_PUT_LIMIT, 0 },
    { "order.put_market",       "matchengine",   CMD_ORDER_PUT_MARKET, 0 },
    { "order.cancel",           "matchengine",   CMD_ORDER_CANCEL, 0 },
    { "depth.query",            "matchengine",   CMD_DEPTH_QUERY, 0 },
    { "order.book",             "matchengine",   CMD_ORDER_BOOK, 0 },
    { "order.pending",          "matchengine",   CMD_ORDER_PENDING, 0 },
    { "order.pending_detail",   "matchengine",   CMD_ORDER_PENDING_DETAIL, 0 },
    { "market.list",            "matchengine",   CMD_MARKET_LIST, 0 },
    { "market.status",          "matchengine",   CMD_MARKET_STATUS, 0 },
    { "order.finished",         "historyreader", CMD_ORDER_FINISHED, 0 },
    { "order.finished_detail",  "historyreader", CMD_ORDER_FINISHED_DETAIL, 0 },
    { "trade.query_user",       "historyreader", CMD_TRADE_QUERY_USER, 0 },
    { "trade.query_order",      "historyreader", CMD_TRADE_QUERY_ORDER, 0 },
    { "asset.history",          "historyreader", CMD_ASSET_HISTORY, 0 },
    { "kline.query",            "klinereader",   CMD_KLINE_QUERY, 0 },
    { "ticker.query",           "klinereader",   CMD_TICKER_QUERY, 0 },
    { "ticker.list",            "klinereader",   CMD_TICKER_LIST, 0 },
    { "trade.query",            "klinereader",   CMD_TRADE_QUERY, 0 },
};

# define METHOD_COUNT (sizeof(method_list) / sizeof(method_list[0]))

/* made by the main thread before the workers, then only read */
static dict_t      *methods;        /* name -> method_t, of method_list */
static nw_http_svr *http_svr;

/* the worker this thread is */
static __thread worker *self;

/*
 * The table of methods.
 */

static uint32_t method_hash(const void *key)
{
    return dict_hash_str(key);
}

static int method_compare(const void *key1, const void *key2)
{
    return strcmp(key1, key2);
}

/* the service of that name in the config, -1 if there is none */
static int find_service(const char *name)
{
    for (uint32_t i = 0; i < settings.service_count; i++) {
        if (strcmp(settings.services[i].clt.name, name) == 0)
            return (int)i;
    }
    return -1;
}

static int init_methods(void)
{
    dict_types type;
    memset(&type, 0, sizeof(type));
    type.hash_function = method_hash;
    type.key_compare = method_compare;
    methods = dict_create(&type, METHOD_COUNT);
    if (methods == NULL)
        return -1;
    for (size_t i = 0; i < METHOD_COUNT; i++) {
        method_t *method = &method_list[i];
        int index = find_service(method->service);
        if (index < 0) {
            log_fatal("config: services: no \"%s\", which the method %s needs", method->service, method->name);
            return -1;
        }
        method->service_index = (uint32_t)index;
        if (dict_add(methods, (void *)method->name, method) == NULL)
            return -1;
    }
    return 0;
}

static const method_t *find_method(const char *name)
{
    dict_entry *entry = dict_find(methods, name);
    if (entry == NULL)
        return NULL;
    return entry->val;
}

/*
 * The worker threads: the answers to the client.
 */

static void reply_json(uint64_t ses_id, const void *body, size_t size)
{
    nw_http_response rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.status = 200;
    rsp.body = body;
    rsp.body_size = size;
    nw_http_add_header(&rsp, "Content-Type", "application/json");
    if (nw_http_reply_id(self->svr, ses_id, &rsp) < 0)
        log_debug("reply to connection %"PRIu64" not sent: the client is gone", ses_id);
}

/* an error of accesshttp itself, in the form of theirs */
static void reply_error(uint64_t ses_id, uint64_t id, int code)
{
    json_writer *json = &self->json;
    jsonrpc_put_error(json, code, &id);
    size_t size;
    const char *text = json_writer_data(json, &size);
    if (text == NULL) {
        /* the client waits for its own timeout */
        log_error("no memory for the reply of an error");
        return;
    }
    reply_json(ses_id, text, size);
}

/*
 * The worker threads: the services.
 */

static void on_service_connect(rpc_pool *pool, nw_ses *ses)
{
    log_info("%s: connected to %s", pool->name, nw_sock_human_addr(&ses->peer_addr));
}

static void on_service_close(rpc_pool *pool, nw_ses *ses)
{
    log_error("%s: connection to %s lost", pool->name, nw_sock_human_addr(&ses->peer_addr));
}

static void on_service_error(rpc_pool *pool, const char *message)
{
    log_error("%s: %s", pool->name, message);
}

static void log_reply(const pending_request *request, const rpc_pkg *pkg)
{
    const char *name = request->method->name;
    double now = nw_loop_monotonic();
    double seconds = now - request->start;
    log_debug("%s, id %"PRIu64": error code %u, %u bytes, %.3f s", name, request->id, pkg->result, pkg->body_size,
            seconds);
    if (seconds < SLOW_REPLY)
        return;
    uint32_t count = log_limit_add(&self->slow, now);
    if (count > 0)
        log_warn("%u slow replies, the last: %s, id %"PRIu64", %s: %.3f s", count, name, request->id,
                request->method->service, seconds);
}

/* the end of a request: its reply, or none. Without one it is not known
 * whether the service did it: it is answered so, not sent again */
static void on_service_reply(rpc_pool_reply *reply, void *privdata)
{
    pending_request *request = privdata;
    const char *name = request->method->name;
    switch (reply->status) {
    case RPC_POOL_OK:
        log_reply(request, reply->pkg);
        reply_json(request->ses_id, reply->pkg->body, reply->pkg->body_size);
        break;
    case RPC_POOL_TIMEOUT:
    case RPC_POOL_CONN_LOST:
        log_error("%s, id %"PRIu64": %s: %s", name, request->id, request->method->service, reply->message);
        reply_error(request->ses_id, request->id, ERR_SERVICE_TIMEOUT);
        break;
    case RPC_POOL_SHUTDOWN:
        /* the thread ends, its HTTP connections are closed already */
        break;
    }
    free(request);
}

/* a service is away, or too many requests wait for it */
static void log_refused(const method_t *method)
{
    uint32_t count = log_limit_add(&self->refused, nw_loop_monotonic());
    if (count > 0)
        log_warn("%u requests not sent, the last: %s: %s is away, or too many wait for it", count, method->name,
                method->service);
}

/* send a request to its service, to be answered when the reply comes.
 * Returns 0, or the code of the error to answer with now: the service has
 * not got it then */
static int forward(uint64_t ses_id, uint64_t id, const method_t *method, const json_val *params)
{
    json_writer *json = &self->json;
    json_writer_reset(json);
    json_put_val(json, params);
    size_t size;
    const char *body = json_writer_data(json, &size);
    if (body == NULL)
        return ERR_INTERNAL;

    pending_request *request = malloc(sizeof(pending_request));
    if (request == NULL)
        return ERR_INTERNAL;
    request->ses_id = ses_id;
    request->id = id;
    request->method = method;
    request->start = nw_loop_monotonic();

    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = method->command;
    pkg.req_id = id;
    pkg.body = (void *)body;
    pkg.body_size = (uint32_t)size;
    /* key 0: the connections of the pool take turns */
    if (rpc_pool_call(self->pools[method->service_index], 0, &pkg, on_service_reply, request) < 0) {
        free(request);
        log_refused(method);
        return ERR_SERVICE_UNAVAILABLE;
    }
    return 0;
}

/*
 * The worker threads: the requests.
 */

/* a JSON-RPC request; -1 if it is none, and nothing was answered */
static int on_json_rpc(nw_ses *ses, const json_val *root)
{
    /* id: an integer of 0 or more, it is the req_id of the rpc */
    const json_val *id_val = json_obj_get(root, "id");
    if (!json_is_uint(id_val))
        return -1;
    /* method: a name */
    const char *name = json_get_str(json_obj_get(root, "method"));
    if (name == NULL)
        return -1;
    /* params: an array, what is in it is for the service to check */
    const json_val *params = json_obj_get(root, "params");
    if (!json_is_arr(params))
        return -1;

    uint64_t id = json_get_uint(id_val);
    const method_t *method = find_method(name);
    if (method == NULL) {
        log_debug("%s, id %"PRIu64", from %s refused: no such method", name, id, nw_sock_human_addr(&ses->peer_addr));
        reply_error(ses->id, id, ERR_METHOD_NOT_FOUND);
        return 0;
    }
    int code = forward(ses->id, id, method, params);
    if (code != 0) {
        log_debug("%s, id %"PRIu64", from %s refused: %s", name, id, nw_sock_human_addr(&ses->peer_addr),
                jsonrpc_error_text(code));
        reply_error(ses->id, id, code);
    }
    return 0;
}

static void on_request(nw_ses *ses, nw_http_request *req)
{
    /* the check of a load balancer */
    if (strcmp(req->method, "GET") == 0) {
        nw_http_reply_body(ses, 200, "text/plain", "ok\n", 3);
        return;
    }
    if (strcmp(req->method, "POST") != 0) {
        nw_http_reply_body(ses, 405, NULL, NULL, 0);
        return;
    }
    log_trace("request: connection %"PRIu64", from %s: %.*s", ses->id, nw_sock_human_addr(&ses->peer_addr),
            (int)(req->body_size > 512 ? 512 : req->body_size), (const char *)req->body);
    json_val *root = json_parse(req->body, req->body_size, 0, NULL);
    int ret = on_json_rpc(ses, root);
    json_free(root);
    if (ret < 0) {
        log_warn("a request of %zu bytes from %s is not JSON-RPC", req->body_size, nw_sock_human_addr(&ses->peer_addr));
        nw_http_reply_body(ses, 400, NULL, NULL, 0);
    }
}

static void on_open(nw_ses *ses)
{
    log_debug("http: connection %"PRIu64" from %s", ses->id, nw_sock_human_addr(&ses->peer_addr));
}

static void on_close(nw_ses *ses)
{
    log_debug("http: connection %"PRIu64" from %s closed", ses->id, nw_sock_human_addr(&ses->peer_addr));
}

static void on_http_error(nw_ses *ses, const char *msg)
{
    log_warn("http: %s: %s", nw_sock_human_addr(&ses->peer_addr), msg);
}

/*
 * The worker threads: start and stop.
 */

/* also after a start that failed half way */
static void on_thread_stop(nw_http_svr *svr, uint32_t index)
{
    if (self == NULL)
        return;
    for (uint32_t i = 0; self->pools != NULL && i < settings.service_count; i++) {
        if (self->pools[i] != NULL)
            rpc_pool_release(self->pools[i]);
    }
    free(self->pools);
    json_writer_clear(&self->json);
    free(self);
    self = NULL;
}

static int init_worker(nw_http_svr *svr)
{
    self = calloc(1, sizeof(worker));
    if (self == NULL)
        return -1;
    self->svr = svr;
    json_writer_init(&self->json, 0);

    self->pools = calloc(settings.service_count, sizeof(rpc_pool *));
    if (self->pools == NULL)
        return -1;
    for (uint32_t i = 0; i < settings.service_count; i++) {
        rpc_pool_cfg cfg = settings.services[i];
        cfg.on_connect = on_service_connect;
        cfg.on_close = on_service_close;
        cfg.on_error = on_service_error;
        self->pools[i] = rpc_pool_create(&cfg);
        if (self->pools[i] == NULL)
            return -1;
    }
    return 0;
}

static int on_thread_start(nw_http_svr *svr, uint32_t index)
{
    if (init_worker(svr) < 0) {
        log_error("worker %u can't be started: out of memory, or a bad cfg of a service", index);
        on_thread_stop(svr, index);
        return -1;
    }
    log_info("worker %u started", index);
    return 0;
}

/*
 * The main thread.
 */

int init_server(void)
{
    if (init_methods() < 0)
        return -1;

    nw_http_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_request = on_request;
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_error_msg = on_http_error;
    type.on_thread_start = on_thread_start;
    type.on_thread_stop = on_thread_stop;
    http_svr = nw_http_svr_create(&settings.svr, &type, NULL);
    if (http_svr == NULL)
        return -1;
    if (nw_http_svr_start(http_svr) < 0) {
        log_error("can't listen: %s", strerror(errno));
        return -1;
    }
    for (uint32_t i = 0; i < settings.svr.bind_count; i++)
        log_info("http listens on %s", nw_sock_human_addr(&settings.svr.binds[i].addr));
    return 0;
}

void stop_server(void)
{
    if (nw_http_svr_shutdown(http_svr) < 0) {
        log_error("no memory to stop in good order: the requests on their way get no answer");
        nw_loop_break();
        return;
    }
    nw_loop_break_later(NW_HTTP_SHUTDOWN_TIMEOUT);
}

void fini_server(void)
{
    nw_http_svr_release(http_svr);
    dict_release(methods);
}
