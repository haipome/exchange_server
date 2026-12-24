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
 * thread of nw_http_svr. A worker has its own connections to each service
 * and its own table of the requests that wait (nw_state), so a request stays
 * on its thread from the first byte to the reply, with no lock. The table of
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

/* a method of JSON-RPC, and where it goes */
typedef struct method_t {
    const char *name;
    const char *service;            /* its name in the config */
    uint32_t    command;            /* of the rpc of that service */
    uint32_t    service_index;      /* in settings.services, found at the start */
} method_t;

/* the connections of a worker to a service */
typedef struct service_pool {
    rpc_clt   **clts;               /* pool_size of them */
    uint32_t    next;               /* they take turns */
} service_pool;

/* a request sent to a service, that waits for its reply. Its key in the
 * nw_state is the sequence of the rpc request */
typedef struct pending_request {
    uint64_t        ses_id;         /* the HTTP connection to answer on */
    uint64_t        id;             /* the id of the JSON-RPC request */
    const method_t *method;
    rpc_clt        *clt;            /* the connection it was sent on */
} pending_request;

/* what a worker thread has of its own */
typedef struct worker {
    nw_http_svr *svr;
    nw_state    *pending;           /* of pending_request */
    service_pool *pools;            /* one for each of settings.services */
    json_writer  json;
} worker;

/* service_index is filled by the main thread before the workers start */
static method_t method_list[] = {
    { "asset.list",            "matchengine", CMD_ASSET_LIST, 0 },
    { "asset.query",           "matchengine", CMD_ASSET_QUERY, 0 },
    { "asset.update",          "matchengine", CMD_ASSET_UPDATE, 0 },
    { "order.put_limit",       "matchengine", CMD_ORDER_PUT_LIMIT, 0 },
    { "order.put_market",      "matchengine", CMD_ORDER_PUT_MARKET, 0 },
    { "order.cancel",          "matchengine", CMD_ORDER_CANCEL, 0 },
    { "order.depth",           "matchengine", CMD_ORDER_DEPTH, 0 },
    { "order.pending",         "matchengine", CMD_ORDER_PENDING, 0 },
    { "order.pending_detail",  "matchengine", CMD_ORDER_PENDING_DETAIL, 0 },
    { "market.list",           "matchengine", CMD_MARKET_LIST, 0 },
    { "market.status",         "matchengine", CMD_MARKET_STATUS, 0 },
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

/* an error of accesshttp itself, in the form of theirs */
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
 * The worker threads: the services.
 */

static void on_service_connect(nw_ses *ses, bool result)
{
    const char *name = rpc_clt_of(ses)->name;
    if (result)
        log_info("%s: connected to %s", name, nw_sock_human_addr(&ses->peer_addr));
    else
        log_error("%s: can't connect", name);
}

/* the requests sent on this connection get no reply any more. Whether the
 * service did them is not known: they are answered so, not sent again */
static void on_service_close(nw_ses *ses)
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

static void on_service_error(nw_ses *ses, const char *msg)
{
    log_error("%s: %s", rpc_clt_of(ses)->name, msg);
}

static void on_service_reply(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->pkg_type != RPC_PKG_TYPE_REPLY)
        return;
    nw_state_entry *entry = nw_state_get(self->pending, pkg->sequence);
    if (entry == NULL) {
        log_warn("%s: a reply of command %u came after its timeout", rpc_clt_of(ses)->name, pkg->command);
        return;
    }
    pending_request *request = entry->data;
    log_debug("%s, id %"PRIu64": error code %u, %u bytes", request->method->name, request->id, pkg->result,
            pkg->body_size);
    reply_json(request->ses_id, pkg->body, pkg->body_size);
    nw_state_del(self->pending, entry->id);
}

static void on_request_timeout(nw_state_entry *entry)
{
    pending_request *request = entry->data;
    const service_cfg *service = &settings.services[request->method->service_index];
    log_error("%s, id %"PRIu64": no reply of %s in %.1f s", request->method->name, request->id, service->clt.name,
            service->timeout);
    reply_error(request->ses_id, request->id, ERR_SERVICE_TIMEOUT);
}

/* the next of the connections to a service that is up, NULL if none is */
static rpc_clt *pick_clt(uint32_t service_index)
{
    service_pool *pool = &self->pools[service_index];
    uint32_t pool_size = settings.services[service_index].pool_size;
    for (uint32_t i = 0; i < pool_size; i++) {
        rpc_clt *clt = pool->clts[pool->next];
        pool->next = (pool->next + 1) % pool_size;
        if (rpc_clt_connected(clt))
            return clt;
    }
    return NULL;
}

/* send a request to its service, to be answered when the reply comes.
 * Returns 0, or the code of the error to answer with now: the service has
 * not got it then */
static int forward(uint64_t ses_id, uint64_t id, const method_t *method, const json_val *params)
{
    rpc_clt *clt = pick_clt(method->service_index);
    if (clt == NULL)
        return ERR_SERVICE_UNAVAILABLE;

    json_writer *json = &self->json;
    json_writer_reset(json);
    json_put_val(json, params);
    size_t size;
    const char *body = json_writer_data(json, &size);
    if (body == NULL)
        return ERR_INTERNAL;

    nw_state_entry *entry = nw_state_add(self->pending, settings.services[method->service_index].timeout, 0);
    if (entry == NULL)
        return ERR_INTERNAL;
    pending_request *request = entry->data;
    request->ses_id = ses_id;
    request->id = id;
    request->method = method;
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
    /* params: an array, what is in it is for the service to check */
    const json_val *params = json_obj_get(root, "params");
    if (!json_is_arr(params))
        return -1;

    uint64_t id = json_get_uint(id_val);
    log_debug("%s, id %"PRIu64", from %s", name, id, nw_sock_human_addr(&ses->peer_addr));
    const method_t *method = find_method(name);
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

static void release_pool(service_pool *pool, uint32_t pool_size)
{
    if (pool->clts == NULL)
        return;
    for (uint32_t i = 0; i < pool_size; i++) {
        if (pool->clts[i] != NULL)
            rpc_clt_release(pool->clts[i]);
    }
    free(pool->clts);
}

/* also after a start that failed half way */
static void on_thread_stop(nw_http_svr *svr, uint32_t index)
{
    if (self == NULL)
        return;
    if (self->pools != NULL) {
        for (uint32_t i = 0; i < settings.service_count; i++)
            release_pool(&self->pools[i], settings.services[i].pool_size);
        free(self->pools);
    }
    if (self->pending != NULL)
        nw_state_release(self->pending);
    json_writer_clear(&self->json);
    free(self);
    self = NULL;
}

static int init_pool(service_pool *pool, service_cfg *service)
{
    rpc_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_connect = on_service_connect;
    type.on_close = on_service_close;
    type.on_error_msg = on_service_error;
    type.on_recv_pkg = on_service_reply;

    pool->clts = calloc(service->pool_size, sizeof(rpc_clt *));
    if (pool->clts == NULL)
        return -1;
    for (uint32_t i = 0; i < service->pool_size; i++) {
        pool->clts[i] = rpc_clt_create(&service->clt, &type, NULL);
        if (pool->clts[i] == NULL)
            return -1;
        rpc_clt_start(pool->clts[i]);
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

    self->pools = calloc(settings.service_count, sizeof(service_pool));
    if (self->pools == NULL)
        return -1;
    for (uint32_t i = 0; i < settings.service_count; i++) {
        if (init_pool(&self->pools[i], &settings.services[i]) < 0)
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
