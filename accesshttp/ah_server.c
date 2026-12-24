/*
 * The server: HTTP JSON-RPC in, rpc to the matching engine out.
 *
 *     POST / {"id": 7, "method": "order.cancel", "params": [1, 1, 1001]}
 *
 * The method gives the rpc command, the params are the body of the rpc
 * request, the id its req_id. The engine's reply is a JSON-RPC response
 * already, {"error", "result", "id"}, with the req_id as its id: it goes
 * back as it is, and is not parsed.
 *
 * Threads: the main thread accepts, and hands each connection to a worker
 * thread of nw_http_svr. A worker has its own connections to the engine and
 * its own table of the requests that wait (nw_state), so a request stays on
 * its thread from the first byte to the reply, with no lock. The table of
 * methods is made before the threads, and only read after.
 */

# include <errno.h>
# include <inttypes.h>
# include <stdlib.h>
# include <string.h>

# include "ah_config.h"
# include "ah_server.h"
# include "nw_state.h"
# include "ut_define.h"
# include "ut_dict.h"
# include "ut_json.h"

/* a method of JSON-RPC, and the command of the engine it is */
typedef struct method_command {
    const char *method;
    uint32_t    command;
} method_command;

/* a request sent to the engine, that waits for its reply. Its key in the
 * nw_state is the sequence of the rpc request */
typedef struct pending_request {
    uint64_t    ses_id;             /* the HTTP connection to answer on */
    uint64_t    id;                 /* the id of the JSON-RPC request */
    const char *method;             /* for the log */
    rpc_clt    *clt;                /* the connection it was sent on */
} pending_request;

/* what a worker thread has of its own */
typedef struct worker {
    nw_http_svr *svr;
    nw_state    *pending;           /* of pending_request */
    rpc_clt    **clts;              /* pool_size of them */
    uint32_t     next_clt;          /* they take turns */
    json_writer  json;
} worker;

static const method_command method_list[] = {
    { "asset.list",             CMD_ASSET_LIST },
    { "asset.query",            CMD_ASSET_QUERY },
    { "asset.update",           CMD_ASSET_UPDATE },
    { "order.put_limit",        CMD_ORDER_PUT_LIMIT },
    { "order.put_market",       CMD_ORDER_PUT_MARKET },
    { "order.cancel",           CMD_ORDER_CANCEL },
    { "order.depth",            CMD_ORDER_DEPTH },
    { "order.pending",          CMD_ORDER_PENDING },
    { "order.pending_detail",   CMD_ORDER_PENDING_DETAIL },
    { "market.list",            CMD_MARKET_LIST },
    { "market.status",          CMD_MARKET_STATUS },
};

# define METHOD_COUNT (sizeof(method_list) / sizeof(method_list[0]))

/* made by the main thread before the workers, then only read */
static dict_t      *methods;        /* method -> its method_command */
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
        const method_command *entry = &method_list[i];
        if (dict_add(methods, (void *)entry->method, (void *)entry) == NULL)
            return -1;
    }
    return 0;
}

static const method_command *find_method(const char *name)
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

static const char *error_text(int code)
{
    switch (code) {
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

/* an error of accesshttp itself, in the form of the engine's */
static void reply_error(uint64_t ses_id, uint64_t id, int code)
{
    json_writer *json = &self->json;
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_obj(json, "error");
    json_add_int(json, "code", code);
    json_add_str(json, "message", error_text(code));
    json_end_obj(json);
    json_add_null(json, "result");
    json_add_uint(json, "id", id);
    json_end_obj(json);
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
 * The worker threads: the engine.
 */

static void on_engine_connect(nw_ses *ses, bool result)
{
    const char *name = rpc_clt_of(ses)->name;
    if (result)
        log_info("%s: connected to %s", name, nw_sock_human_addr(&ses->peer_addr));
    else
        log_error("%s: can't connect", name);
}

/* the requests sent on this connection get no reply any more. Whether the
 * engine did them is not known: they are answered so, not sent again */
static void on_engine_close(nw_ses *ses)
{
    rpc_clt *clt = rpc_clt_of(ses);
    uint32_t count = 0;
    nw_state_iterator iter;
    nw_state_entry *entry;
    nw_state_iter_init(&iter, self->pending);
    while ((entry = nw_state_next(&iter)) != NULL) {
        pending_request *request = entry->data;
        if (request->clt != clt)
            continue;
        reply_error(request->ses_id, request->id, ERR_SERVICE_TIMEOUT);
        nw_state_del(self->pending, entry->id);
        count++;
    }
    log_error("%s: connection lost, %u requests without a reply", clt->name, count);
}

static void on_engine_error(nw_ses *ses, const char *msg)
{
    log_error("%s: %s", rpc_clt_of(ses)->name, msg);
}

static void on_engine_reply(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->pkg_type != RPC_PKG_TYPE_REPLY)
        return;
    nw_state_entry *entry = nw_state_get(self->pending, pkg->sequence);
    if (entry == NULL) {
        log_warn("a reply of command %u came after its timeout", pkg->command);
        return;
    }
    pending_request *request = entry->data;
    log_debug("%s, id %"PRIu64": error code %u, %u bytes", request->method, request->id, pkg->result, pkg->body_size);
    reply_json(request->ses_id, pkg->body, pkg->body_size);
    nw_state_del(self->pending, entry->id);
}

static void on_request_timeout(nw_state_entry *entry)
{
    pending_request *request = entry->data;
    log_error("%s, id %"PRIu64": no reply in %.1f s", request->method, request->id, settings.timeout);
    reply_error(request->ses_id, request->id, ERR_SERVICE_TIMEOUT);
}

/* the next of the connections to the engine that is up, NULL if none is */
static rpc_clt *pick_clt(void)
{
    for (uint32_t i = 0; i < settings.pool_size; i++) {
        rpc_clt *clt = self->clts[self->next_clt];
        self->next_clt = (self->next_clt + 1) % settings.pool_size;
        if (rpc_clt_connected(clt))
            return clt;
    }
    return NULL;
}

/* send a request to the engine, to be answered when the reply comes.
 * Returns 0, or the code of the error to answer with now: the engine has
 * not got it then */
static int forward(uint64_t ses_id, uint64_t id, const method_command *method, const json_val *params)
{
    rpc_clt *clt = pick_clt();
    if (clt == NULL)
        return ERR_SERVICE_UNAVAILABLE;

    json_writer *json = &self->json;
    json_writer_reset(json);
    json_put_val(json, params);
    size_t size;
    const char *body = json_writer_data(json, &size);
    if (body == NULL)
        return ERR_INTERNAL;

    nw_state_entry *entry = nw_state_add(self->pending, settings.timeout, 0);
    if (entry == NULL)
        return ERR_INTERNAL;
    pending_request *request = entry->data;
    request->ses_id = ses_id;
    request->id = id;
    request->method = method->method;
    request->clt = clt;

    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = method->command;
    pkg.pkg_type = RPC_PKG_TYPE_REQUEST;
    pkg.sequence = entry->id;
    pkg.req_id = id;
    pkg.body = (void *)body;
    pkg.body_size = (uint32_t)size;
    if (rpc_clt_send(clt, &pkg) < 0) {
        nw_state_del(self->pending, entry->id);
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
    /* params: an array, what is in it is for the engine to check */
    const json_val *params = json_obj_get(root, "params");
    if (!json_is_arr(params))
        return -1;

    uint64_t id = json_get_uint(id_val);
    log_debug("%s, id %"PRIu64", from %s", name, id, nw_sock_human_addr(&ses->peer_addr));
    const method_command *method = find_method(name);
    if (method == NULL) {
        reply_error(ses->id, id, ERR_METHOD_NOT_FOUND);
        return 0;
    }
    int code = forward(ses->id, id, method, params);
    if (code != 0)
        reply_error(ses->id, id, code);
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
    json_val *root = json_parse(req->body, req->body_size, 0, NULL);
    int ret = on_json_rpc(ses, root);
    json_free(root);
    if (ret < 0) {
        log_warn("a request of %zu bytes from %s is not JSON-RPC", req->body_size, nw_sock_human_addr(&ses->peer_addr));
        nw_http_reply_body(ses, 400, NULL, NULL, 0);
    }
}

static void on_http_error(nw_ses *ses, const char *msg)
{
    log_warn("http: %s: %s", nw_sock_human_addr(&ses->peer_addr), msg);
}

/*
 * The worker threads: start and stop.
 */

static void on_thread_stop(nw_http_svr *svr, uint32_t index)
{
    if (self == NULL)
        return;
    for (uint32_t i = 0; self->clts != NULL && i < settings.pool_size; i++) {
        if (self->clts[i] != NULL)
            rpc_clt_release(self->clts[i]);
    }
    free(self->clts);
    if (self->pending != NULL)
        nw_state_release(self->pending);
    json_writer_clear(&self->json);
    free(self);
    self = NULL;
}

static int init_clts(void)
{
    rpc_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_connect = on_engine_connect;
    type.on_close = on_engine_close;
    type.on_error_msg = on_engine_error;
    type.on_recv_pkg = on_engine_reply;

    self->clts = calloc(settings.pool_size, sizeof(rpc_clt *));
    if (self->clts == NULL)
        return -1;
    for (uint32_t i = 0; i < settings.pool_size; i++) {
        self->clts[i] = rpc_clt_create(&settings.matchengine, &type, NULL);
        if (self->clts[i] == NULL)
            return -1;
        rpc_clt_start(self->clts[i]);
    }
    return 0;
}

static int init_worker(nw_http_svr *svr)
{
    self = calloc(1, sizeof(worker));
    if (self == NULL)
        return -1;
    self->svr = svr;
    json_writer_init(&self->json, 0);

    nw_state_type type;
    memset(&type, 0, sizeof(type));
    type.on_timeout = on_request_timeout;
    self->pending = nw_state_create(&type, sizeof(pending_request));
    if (self->pending == NULL)
        return -1;
    return init_clts();
}

static int on_thread_start(nw_http_svr *svr, uint32_t index)
{
    if (init_worker(svr) < 0) {
        log_error("worker %u can't be started: out of memory, or a bad cfg of the engine's connection", index);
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
    return 0;
}

void fini_server(void)
{
    nw_http_svr_release(http_svr);
    dict_release(methods);
}
