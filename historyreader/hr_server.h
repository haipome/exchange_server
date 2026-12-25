/*
 * The server: the queries of the history, over rpc.
 */

# ifndef _HR_SERVER_H_
# define _HR_SERVER_H_

/* make the worker threads, each with a pool of MySQL, and listen. -1 on
 * failure */
int init_server(void);

/* close every connection and end the threads. A query under way gets no
 * answer */
void fini_server(void);

# endif
