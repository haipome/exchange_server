/*
 * A connection, as the parts of a worker thread see it (aw_server.c,
 * aw_auth.c, aw_private.c). Only the worker thread that has it touches it.
 */

# ifndef _AW_CLIENT_H_
# define _AW_CLIENT_H_

# include <stdint.h>

# include "nw_ws_svr.h"

struct auth_request;

/* a topic that a connection is on */
typedef struct subscription {
    uint32_t    topic;
    uint32_t    place;              /* in the list of the topic */
} subscription;

typedef struct client_t {
    nw_ses       *ses;
    subscription *subscriptions;
    uint32_t      count;
    uint32_t      room;
    uint32_t      user_id;          /* who it is, 0 until it has said so */
    uint32_t      channels;         /* of its user that it is on: a bit, 1 << private_channel, for each */
    struct auth_request *auth;      /* its token is being checked; NULL else */
} client_t;

/* the reply to a request. code 0: result, a text; else the error */
void client_reply(client_t *client, uint64_t id, int code, const char *result);
/* id: NULL for a request that had none */
void client_reply_error(client_t *client, const uint64_t *id, int code);

# endif
