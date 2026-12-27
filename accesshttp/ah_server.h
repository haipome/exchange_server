/*
 * The server: HTTP JSON-RPC in, rpc to the services out.
 */

# ifndef _AH_SERVER_H_
# define _AH_SERVER_H_

/* make the table of methods and the worker threads, and listen. -1 on
 * failure */
int init_server(void);

/* take no more connections and requests, and end the loop in a second: until
 * then the requests that are on their way get their answers */
void stop_server(void);

/* close every connection and end the threads. A request that still waits for a
 * service gets no answer */
void fini_server(void);

# endif
