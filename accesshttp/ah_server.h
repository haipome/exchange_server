/*
 * The server: HTTP JSON-RPC in, rpc to the matching engine out.
 */

# ifndef _AH_SERVER_H_
# define _AH_SERVER_H_

/* make the table of methods and the worker threads, and listen. -1 on
 * failure */
int init_server(void);

/* close every connection and end the threads. A request that waits for the
 * engine gets no answer */
void fini_server(void);

# endif
