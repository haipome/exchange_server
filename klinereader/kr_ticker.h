/*
 * The tickers of all markets, kept for a moment: every query of tickers in
 * that time is answered without Redis.
 */

# ifndef _KR_TICKER_H_
# define _KR_TICKER_H_

# include <stddef.h>
# include <stdint.h>

# include "as_redis.h"

/* code: 0, the tickers can be read now; the code of an error; or -1, the
 * thread ends */
typedef void (*ticker_callback)(int code, void *privdata);

/* each worker thread, before it has connections, and after its pool is
 * released */
void ticker_thread_start(as_redis_pool *pool);
void ticker_thread_stop(void);

/* have tickers that are not older than settings.ticker_cache. Returns 1 if
 * they are there: callback is not called; 0 if they are being read: it is
 * called once; -1 if they can't be: it is not called */
int ticker_refresh(ticker_callback callback, void *privdata);

/* as they were read last: JSON. The ticker of a market, NULL if it has none */
const char *ticker_of(uint32_t market_id);
/* an array of all */
const char *ticker_all(size_t *size);

# endif
