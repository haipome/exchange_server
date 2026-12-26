/*
 * JSON-RPC as every service here speaks it: the body of a request is an array
 * of parameters, and that of a reply is
 *
 *     {"error": null, "result": <the result>, "id": 7}
 *     {"error": {"code": 1, "message": "invalid argument"}, "result": null, "id": 7}
 *
 * accesshttp hands the reply of a service on as it is, so all of them have to
 * be alike.
 */

# ifndef _UT_JSONRPC_H_
# define _UT_JSONRPC_H_

# include <stddef.h>
# include <stdint.h>

# include "ut_json.h"
# include "ut_rpc_svr.h"

/* the message of an error code (ERR_ of ut_define.h), as a reply has it; for
 * logs too */
const char *jsonrpc_error_text(int code);

/*
 * A reply as text. Both ways start with a reset of the writer. A result is
 * written between begin and end, as one JSON value.
 */

void jsonrpc_begin_result(json_writer *json);
void jsonrpc_end_result(json_writer *json, uint64_t id);
/* id: NULL if the request had none that could be read */
void jsonrpc_put_error(json_writer *json, int code, const uint64_t *id);

/*
 * A reply over rpc.
 */

/* what is kept of a request until its reply */
typedef struct jsonrpc_request {
    uint64_t    ses_id;             /* the connection to answer on */
    uint32_t    command;
    uint32_t    sequence;
    uint64_t    req_id;
} jsonrpc_request;

void jsonrpc_set_request(jsonrpc_request *request, const nw_ses *ses, const rpc_pkg *pkg);
/* the result that json has, from any thread (rpc_svr_send). If it could not be
 * written, for want of memory say, the reply is ERR_INTERNAL. That the client is
 * gone is no error: it is logged */
void jsonrpc_reply_result(rpc_svr *svr, const jsonrpc_request *request, json_writer *json);
/* an error, written with json */
void jsonrpc_reply_error(rpc_svr *svr, const jsonrpc_request *request, int code, json_writer *json);

/*
 * Parameters. Each returns 0, or -1 if parameter i is missing or wrong.
 */

int jsonrpc_get_uint32(const json_val *params, size_t i, uint32_t *out);
/* a string, copied into the size bytes of out: it outlives params. One that does
 * not fit with its \0, or has a \0 in it, is wrong */
int jsonrpc_get_str(const json_val *params, size_t i, char *out, size_t size);

# endif
