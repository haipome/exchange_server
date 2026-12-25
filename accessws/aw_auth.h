/*
 * Who a client is: its token, checked by the web site.
 */

# ifndef _AW_AUTH_H_
# define _AW_AUTH_H_

# include "aw_client.h"

/* each worker thread, before it has connections, and after */
int auth_thread_start(void);
void auth_thread_stop(void);

/* check a token, and reply when the web site has said whose it is. Returns 0,
 * or the code of the error to reply with now */
int auth_start(client_t *client, uint64_t id, const char *token);

/* the connection is closed: nobody waits for the answer any more */
void auth_cancel(client_t *client);

# endif
