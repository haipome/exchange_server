/*
 * The tickers: from the K-line reader, those that have changed, to those who
 * are on the ticker of a market, or on all of them.
 */

# ifndef _AW_TICKER_H_
# define _AW_TICKER_H_

# include "ut_rpc_pool.h"

/* reader: the pool of the K-line reader. -1 without memory */
int init_ticker(rpc_pool *reader);

void fini_ticker(void);

# endif
