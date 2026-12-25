/*
 * The intervals that can be asked for, and where their bars begin.
 */

# ifndef _KR_INTERVAL_H_
# define _KR_INTERVAL_H_

# include <stdbool.h>
# include <stdint.h>

# include "ut_kline.h"

typedef struct interval_t {
    const char  *name;
    kline_stored stored;            /* the stored bars it is merged from */
    int64_t      seconds;           /* 0 for a calendar month */
    int64_t      offset;            /* seconds that its bars begin before a multiple of seconds */
    bool         zoned;             /* they begin at a multiple from midnight of the time zone */
} interval_t;

/* NULL if there is none of that name */
const interval_t *interval_find(const char *name);

/* the start of the bar that a time is in. tz: hours of the time zone east of
 * UTC, which moves the bars of 2h to 12h only */
int64_t interval_start(const interval_t *interval, int64_t time, int tz);

/* the start of the bar count after the one that begins at start; before it, if
 * count is less than 0 */
int64_t interval_move(const interval_t *interval, int64_t start, int count);

# endif
