/*
 * JSON-RPC as every service here speaks it, see ut_jsonrpc.h.
 */

# include <inttypes.h>
# include <string.h>

# include "nw_log.h"
# include "ut_define.h"
# include "ut_jsonrpc.h"

const char *jsonrpc_error_text(int code)
{
    switch (code) {
    case ERR_INVALID_ARGUMENT:      return "invalid argument";
    case ERR_INTERNAL:              return "internal error";
    case ERR_SERVICE_UNAVAILABLE:   return "service unavailable";
    case ERR_METHOD_NOT_FOUND:      return "method not found";
    case ERR_SERVICE_TIMEOUT:       return "service timeout";
    case ERR_AUTH_REQUIRED:         return "authentication required";
    case ERR_AUTH_FAILED:           return "authentication failed";
    case ERR_SERVICE_BUSY:          return "service busy";
    case ERR_TOO_MANY:              return "too many subscriptions";
    case ERR_BALANCE_NOT_ENOUGH:    return "balance not enough";
    case ERR_AMOUNT_TOO_SMALL:      return "amount too small";
    case ERR_ORDER_NOT_FOUND:       return "order not found";
    case ERR_USER_NOT_MATCH:        return "user not match";
    case ERR_REPEAT_UPDATE:         return "repeat update";
    case ERR_MARKET_SUSPENDED:      return "market suspended";
    case ERR_NO_LIQUIDITY:          return "no liquidity";
    default:                        return "internal error";
    }
}

/*
 * A reply as text.
 */

void jsonrpc_begin_result(json_writer *json)
{
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_null(json, "error");
    json_put_key(json, "result");
}

void jsonrpc_end_result(json_writer *json, uint64_t id)
{
    json_add_uint(json, "id", id);
    json_end_obj(json);
}

void jsonrpc_put_error(json_writer *json, int code, const uint64_t *id)
{
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_obj(json, "error");
    json_add_int(json, "code", code);
    json_add_str(json, "message", jsonrpc_error_text(code));
    json_end_obj(json);
    json_add_null(json, "result");
    if (id != NULL)
        json_add_uint(json, "id", *id);
    else
        json_add_null(json, "id");
    json_end_obj(json);
}

/*
 * A reply over rpc.
 */

void jsonrpc_set_request(jsonrpc_request *request, const nw_ses *ses, const rpc_pkg *pkg)
{
    request->ses_id = ses->id;
    request->command = pkg->command;
    request->sequence = pkg->sequence;
    request->req_id = pkg->req_id;
}

static void send_reply(rpc_svr *svr, const jsonrpc_request *request, int code, const char *body, size_t size)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = request->command;
    pkg.pkg_type = RPC_PKG_TYPE_REPLY;
    pkg.sequence = request->sequence;
    pkg.req_id = request->req_id;
    pkg.result = (uint32_t)code;
    pkg.body = (void *)body;
    pkg.body_size = (uint32_t)size;
    if (rpc_svr_send(svr, request->ses_id, &pkg) < 0)
        log_debug("reply to connection %"PRIu64" not sent: gone or its queue is full", request->ses_id);
}

void jsonrpc_reply_result(rpc_svr *svr, const jsonrpc_request *request, json_writer *json)
{
    size_t size;
    const char *body = json_writer_data(json, &size);
    if (body == NULL) {
        log_error("the reply of command %u can't be written: %d", request->command, json_writer_error(json));
        jsonrpc_reply_error(svr, request, ERR_INTERNAL, json);
        return;
    }
    send_reply(svr, request, 0, body, size);
}

void jsonrpc_reply_error(rpc_svr *svr, const jsonrpc_request *request, int code, json_writer *json)
{
    jsonrpc_put_error(json, code, &request->req_id);
    size_t size;
    const char *body = json_writer_data(json, &size);
    if (body == NULL) {
        /* the client waits for its own timeout */
        log_error("no memory for the reply of an error to command %u", request->command);
        return;
    }
    send_reply(svr, request, code, body, size);
}

/*
 * Parameters.
 */

int jsonrpc_get_uint32(const json_val *params, size_t i, uint32_t *out)
{
    uint64_t v;
    if (json_arr_get_uint(params, i, &v) < 0)
        return -1;
    if (v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

int jsonrpc_get_name(const json_val *params, size_t i, char *out, size_t size)
{
    const char *s;
    if (json_arr_get_str(params, i, &s) < 0)
        return -1;
    size_t len = json_get_len(json_arr_get(params, i));
    if (len >= size)
        return -1;
    if (strlen(s) != len)
        return -1;
    memcpy(out, s, len + 1);
    return 0;
}
