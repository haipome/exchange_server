/*
 * The bars of a query: merged from the stored ones, the gaps filled.
 */

# ifndef _KR_BARS_H_
# define _KR_BARS_H_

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
void range_set(bar_range *range, const interval_t *interval, int64_t end, uint32_t limit, int tz);

/* the bars as a JSON array. before: the last stored bar before the range, or
 * none; stored: those in it, the oldest first. -1 if one of them is no bar */
int range_put_bars(const bar_range *range, const redisReply *before, const redisReply *stored, json_writer *json);

# endif
