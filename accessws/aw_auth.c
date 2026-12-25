/*
 * Who a client is: its token, checked by the web site.
 *
 *     GET <auth_url>
 *     Authorization: <token>
 *
 *     {"code": 0, "message": "", "data": {"user_id": 1001}}
 *
 * Another code is a token that is not good. What a token is, and for how long
 * it is good, is the matter of the web site: a client that is let in stays so
 * until it goes.
 *
 * Each worker thread has a HTTP client of its own (nw_http_clt), which does
 * not wait: many tokens are checked at a time, on connections that are kept.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "aw_auth.h"
# include "aw_config.h"
# include "aw_private.h"
# include "nw_http_clt.h"
# include "ut_define.h"
# include "ut_json.h"

/* bytes of the answer of the web site at most */
# define ANSWER_MAX     65536

/* a token that is being checked */
typedef struct auth_request {
    client_t   *client;             /* NULL once it is gone */
    uint64_t    id;                 /* of its request */
} auth_request;

/* of each worker thread */
static __thread nw_http_clt *http;

/* the user of an answer. 0, or the code of the error */
static int read_answer(const nw_http_clt_reply *reply, uint32_t *user_id)
{
    json_val *root = json_parse(reply->body, reply->body_size, 0, NULL);
    int64_t code;
    uint64_t user = 0;
    int ret = 0;
    if (json_obj_get_int(root, "code", &code) < 0) {
        ret = ERR_SERVICE_UNAVAILABLE;
    } else if (code != 0) {
        ret = ERR_AUTH_FAILED;
    } else {
        json_obj_get_uint(json_obj_get(root, "data"), "user_id", &user);
        if (user == 0 || user > UINT32_MAX)
            ret = ERR_SERVICE_UNAVAILABLE;
    }
    json_free(root);
    if (ret == ERR_SERVICE_UNAVAILABLE)
        log_error("auth: status %d, and not an answer: %.*s", reply->code, (int)reply->body_size, reply->body);
    *user_id = (uint32_t)user;
    return ret;
}

static int check_reply(const nw_http_clt_reply *reply, uint32_t *user_id)
{
    switch (reply->status) {
    case NW_HTTP_CLT_OK:
        return read_answer(reply, user_id);
    case NW_HTTP_CLT_TIMEOUT:
        log_error("auth: no answer in time: %s", reply->message);
        return ERR_SERVICE_TIMEOUT;
    default:
        log_error("auth: %s", reply->message);
        return ERR_SERVICE_UNAVAILABLE;
    }
}

static void on_answer(nw_http_clt_reply *reply, void *privdata)
{
    auth_request *request = privdata;
    client_t *client = request->client;
    if (client == NULL || reply->status == NW_HTTP_CLT_SHUTDOWN) {
        free(request);
        return;
    }
    client->auth = NULL;
    uint32_t user_id;
    int code = check_reply(reply, &user_id);
    if (code == 0) {
        /* what is the user's before is not for this one */
        if (client->user_id != user_id)
            private_leave_all(client);
        client->user_id = user_id;
        log_debug("auth: %s is user %u", nw_sock_human_addr(&client->ses->peer_addr), user_id);
    }
    client_reply(client, &request->id, code, "success");
    free(request);
}

/* as it goes into a header: no blanks at its ends, no line break */
static bool is_token(const char *token)
{
    if (token[0] == '\0')
        return false;
    for (const char *p = token; *p != '\0'; p++) {
        if (*p < ' ' || *p > '~')
            return false;
    }
    return true;
}

int auth_start(client_t *client, uint64_t id, const char *token)
{
    if (settings.auth_url == NULL)
        return ERR_SERVICE_UNAVAILABLE;
    if (!is_token(token))
        return ERR_INVALID_ARGUMENT;
    if (client->auth != NULL)
        return ERR_SERVICE_BUSY;

    size_t size = strlen(token) + 32;
    char *header = malloc(size);
    auth_request *request = malloc(sizeof(auth_request));
    if (header == NULL || request == NULL) {
        free(header);
        free(request);
        return ERR_INTERNAL;
    }
    snprintf(header, size, "Authorization: %s", token);
    request->client = client;
    request->id = id;
    const char *headers[] = { header, "Accept: application/json", NULL };
    nw_http_clt_req req;
    memset(&req, 0, sizeof(req));
    req.url = settings.auth_url;
    req.headers = headers;
    int ret = nw_http_clt_request(http, &req, on_answer, request);
    free(header);
    if (ret < 0) {
        log_error("auth: the request can't be sent: too many are under way, or a bad auth_url");
        free(request);
        return ERR_SERVICE_UNAVAILABLE;
    }
    client->auth = request;
    return 0;
}

void auth_cancel(client_t *client)
{
    if (client->auth != NULL)
        client->auth->client = NULL;
    client->auth = NULL;
}

static void on_http_error(const char *message)
{
    log_error("auth: %s", message);
}

int auth_thread_start(void)
{
    nw_http_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.timeout = settings.auth_timeout;
    cfg.max_body_size = ANSWER_MAX;
    /* when accessws was restarted, all users come at once */
    cfg.max_connections = settings.auth_connections;
    cfg.max_host_connections = settings.auth_connections;
    cfg.on_error = on_http_error;
    http = nw_http_clt_create(&cfg);
    if (http == NULL)
        return -1;
    return 0;
}

void auth_thread_stop(void)
{
    if (http != NULL)
        nw_http_clt_release(http);
}
