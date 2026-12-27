/*
 * The bars of a query: merged from the stored ones, the gaps filled.
 */

# ifndef _KR_MERGE_H_
# define _KR_MERGE_H_

# include <hiredis/hiredis.h>

# include "kr_interval.h"

/* the bars that are asked for: from the one that begins at first to the one
 * that begins at last */
typedef struct bar_range {
    const interval_t *interval;
    int64_t           first;
    int64_t           last;
} bar_range;

/* limit bars, the last of which is that of the time before end */
void merge_set_range(bar_range *range, const interval_t *interval, int64_t end, uint32_t limit, int tz);

/* the bars as a JSON array. kept_from: stored bars that begin before it may be
 * gone from Redis, all but the last of them; a bar that is merged from what is
 * left of its time is left out. before: the last stored bar before the range, or
 * none; stored: those in it, the oldest first. -1 if one of them is no bar */
int merge_put_bars(const bar_range *range, const redisReply *before, const redisReply *stored, int64_t kept_from,
        json_writer *json);

# endif
