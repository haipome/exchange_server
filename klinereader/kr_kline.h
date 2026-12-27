/*
 * The results of kline.query, kept for a moment: the same query in that time
 * is answered without Redis, and with no bar merged again.
 */

# ifndef _KR_KLINE_H_
# define _KR_KLINE_H_

# include <stddef.h>
# include <stdint.h>

# include "as_redis.h"
# include "kr_merge.h"

/* code: 0, and text is the result, JSON, good during the call; the code of an
 * error; or -1, the thread ends */
typedef void (*kline_callback)(int code, const char *text, size_t size, void *privdata);

/* each worker thread, before it has connections, and after its pool is
 * released. -1 without memory */
int kline_thread_start(as_redis_pool *pool);
void kline_thread_stop(void);

/* the bars of a range, not older than settings.kline_cache. callback is called
 * once, before this returns if they are kept. -1 if they can't be read: it is
 * not called then */
int kline_get(uint32_t market_id, const bar_range *range, kline_callback callback, void *privdata);

# endif
