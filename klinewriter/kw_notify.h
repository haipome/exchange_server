/*
 * The tickers, pushed: all of them, to all who are connected.
 */

# ifndef _KW_NOTIFY_H_
# define _KW_NOTIFY_H_

/* listen. -1 on failure */
int init_notify(void);

/* push the tickers as they are now */
void notify_tickers(void);

void fini_notify(void);

# endif
