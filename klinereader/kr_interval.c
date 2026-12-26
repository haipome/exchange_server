/*
 * The intervals, see kr_interval.h.
 */

# include <string.h>
# include <time.h>

# include "kr_interval.h"

# define MINUTE     60
# define HOUR       3600
# define DAY        86400
/* the epoch was a Thursday: a week began three days before */
# define MONDAY     (3 * DAY)

static const interval_t intervals[] = {
    { "1s",  KLINE_1S,  1,           0,      false },
    { "1m",  KLINE_1M,  MINUTE,      0,      false },
    { "3m",  KLINE_1M,  3 * MINUTE,  0,      false },
    { "5m",  KLINE_1M,  5 * MINUTE,  0,      false },
    { "15m", KLINE_15M, 15 * MINUTE, 0,      false },
    { "30m", KLINE_15M, 30 * MINUTE, 0,      false },
    { "1h",  KLINE_1H,  HOUR,        0,      false },
    { "2h",  KLINE_1H,  2 * HOUR,    0,      true },
    { "4h",  KLINE_1H,  4 * HOUR,    0,      true },
    { "6h",  KLINE_1H,  6 * HOUR,    0,      true },
    { "12h", KLINE_1H,  12 * HOUR,   0,      true },
    { "1d",  KLINE_1D,  DAY,         0,      false },
    { "1w",  KLINE_1D,  7 * DAY,     MONDAY, false },
    { "1M",  KLINE_1D,  0,           0,      false },
};

const interval_t *interval_find(const char *name)
{
    for (size_t i = 0; i < sizeof(intervals) / sizeof(intervals[0]); i++) {
        if (strcmp(intervals[i].name, name) == 0)
            return &intervals[i];
    }
    return NULL;
}

/* the first of the month count after the one of a time */
static int64_t month_start(int64_t time, int count)
{
    time_t t = time;
    struct tm tm;
    gmtime_r(&t, &tm);
    struct tm first;
    memset(&first, 0, sizeof(first));
    first.tm_year = tm.tm_year;
    first.tm_mon = tm.tm_mon + count;   /* timegm takes any month */
    first.tm_mday = 1;
    return timegm(&first);
}

int64_t interval_start(const interval_t *interval, int64_t time, int tz)
{
    if (interval->seconds == 0)
        return month_start(time, 0);
    int64_t offset = interval->offset;
    if (interval->zoned)
        offset = tz * HOUR;
    int64_t moved = time + offset;
    int64_t into = moved % interval->seconds;
    if (into < 0)
        into += interval->seconds;
    return time - into;
}

int64_t interval_move(const interval_t *interval, int64_t start, int count)
{
    if (interval->seconds == 0)
        return month_start(start, count);
    return start + interval->seconds * count;
}
