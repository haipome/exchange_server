/*
 * The depth of a market, served without its lock.
 *
 * A snapshot is the book in short: the price levels of each side, best
 * first, made of the first depth_max_orders orders of the side at most. It
 * is made by a reader, under the read lock of the market, when one is asked
 * for and the one there is older than the book (its version) and than
 * depth_refresh_ms; otherwise the one there is given. The busiest market
 * then takes its lock for the depth once in depth_refresh_ms at most, and a
 * market nobody asks about never.
 *
 * A snapshot is never changed once made, and is shared by counting its
 * references: depth_get gives one, depth_put gives it back.
 *
 * Its version is the one of the book it was made of: whoever asks again
 * with the version it has learns whether anything changed. Versions start
 * at the microseconds of the start of the process, so that they do not
 * repeat after a restart.
 */

# ifndef _ME_DEPTH_H_
# define _ME_DEPTH_H_

# include <stdint.h>
# include <stddef.h>

# include "me_market.h"

/* a price level: the orders of a price added up */
typedef struct depth_level {
    dec_t price;
    dec_t amount;
} depth_level;

typedef struct depth_snap {
    uint64_t    version;        /* of the book it was made of */
    double      time;           /* when it was made, seconds since 1970 */
    double      made;           /* the same, on the monotonic clock (nw_loop_monotonic) */
    uint32_t    refs;
    uint32_t    nasks;
    uint32_t    nbids;
    depth_level levels[];       /* the asks, from the lowest, then the bids, from the highest */
} depth_snap;

/* a snapshot of the market, recent as said above, with a reference; NULL
 * if memory ran out. In a reader thread, holding no lock */
depth_snap *depth_get(market_t *m);
void depth_put(depth_snap *s);

/*
 * The levels of a side merged into steps of `interval` (a price of the
 * scale of the market; 0 keeps them as they are), best first, up to
 * `limit`: an ask goes to the step above its price, a bid to the one
 * below. out has room for limit levels. Returns how many there are.
 */
size_t depth_merge(const depth_level *levels, size_t n, uint32_t side, dec_t interval,
        depth_level *out, size_t limit);

# endif
