/*
 * The tickers: from the K-line writer, those that have changed, to those who
 * are on the ticker of a market, or on all of them.
 */

# ifndef _AW_TICKER_H_
# define _AW_TICKER_H_

/* connect to the K-line writer, in the background. -1 without memory */
int init_ticker(void);

void fini_ticker(void);

# endif
