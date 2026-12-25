/*
 * The server: the queries of K-lines, tickers and trades, over rpc.
 */

# ifndef _KR_SERVER_H_
# define _KR_SERVER_H_

/* make the worker threads, each with a pool of Redis, and listen. -1 on
 * failure */
int init_server(void);

/* close every connection and end the threads. A query under way gets no
 * answer */
void fini_server(void);

# endif
