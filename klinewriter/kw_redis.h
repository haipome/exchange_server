/*
 * Redis: what the markets have, read once at the start, and written every
 * flush_interval.
 */

# ifndef _KW_REDIS_H_
# define _KW_REDIS_H_

# include <stdbool.h>

/* connect, and read the markets. on_loaded is called once they are all there,
 * and writes begin; on_failed if they can't be read, or if Redis has not what
 * this writer has put there: it has to begin again then, from what Redis has.
 * -1 without memory */
int init_redis(void (*on_loaded)(void), void (*on_failed)(void));

/* write what has changed, if no write is under way */
void redis_flush(void);

/* Redis has all there is */
bool redis_idle(void);

void fini_redis(void);

# endif
