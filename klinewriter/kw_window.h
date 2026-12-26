/*
 * The last 24 hours of a market, to the second: what its ticker is made of.
 */

# ifndef _KW_WINDOW_H_
# define _KW_WINDOW_H_

# include <stdbool.h>
# include <stdint.h>

# include "ut_kline.h"

/* prices, each with the start of the bar it is of, one after the other in
 * time */
typedef struct price_at {
    int64_t     start;
    dec_t       price;
} price_at;

typedef struct price_queue {
    price_at   *items;
    uint32_t    first;
    uint32_t    end;                /* one after the last */
    uint32_t    room;
} price_queue;

typedef struct window_t {
    /* the bars in the window: of a second each, but for those that were read
     * from Redis as bars of a minute (kw_redis.c). A second with no trade has
     * none */
    kline_bar  *bars;
    uint32_t    first;
    uint32_t    end;                /* one after the last */
    uint32_t    room;
    /* the sums of them */
    dec128_t    volume;
    dec128_t    value;
    uint64_t    count;
    price_queue highs;
    price_queue lows;
    /* the close of the last bar that left it */
    bool        has_before;
    dec_t       before;
} window_t;

/* add what is later than all that is in it: a bar, or a trade as the bar of
 * its second. One from a time before the last bar goes into that. -1 without
 * memory, or if a sum does not fit */
int window_add(window_t *window, const kline_bar *bar);

/* the window begins at start now: the bars before that leave it. True if there
 * were any */
bool window_move(window_t *window, int64_t start);

/* all of it as one bar: open is the price at its start, close the last price.
 * With no bar in it, all are the last price. False if there never was a bar */
bool window_sum(const window_t *window, kline_bar *sum);

void window_clear(window_t *window);

# endif
