/*
 * The depth of a market, served without its lock, and the notification
 * of its changes.
 *
 * A snapshot is the book in short: the price levels of each side, best
 * first, made of the first depth_max_orders orders of the side at most. If
 * the best level alone has more orders than that, its amount is that of these
 * orders: the price is right, and there is more of it than is told. The
 * depth thread makes them, every depth_interval_ms for each market, and
 * only for a market whose book changed (its version). The markets are
 * spread over the interval: a tick every DEPTH_TICK_MS, and market i is
 * looked at in the ticks of slot i % (depth_interval_ms / DEPTH_TICK_MS).
 * So the depth of every market moves at the same pace, and whatever is
 * asked of it in between (any interval, any limit) comes from the same
 * snapshot.
 *
 * Every tick that made snapshots sends one CMD_DEPTH_NOTIFY push to all
 * the connections of the depth_notify server: [[market_id, version,
 * time], ...], the markets whose depth is new. Whoever wants the depth
 * then asks for it (depth.query), with the version as told. A connection
 * that can't take what is sent (buf_limit) is closed: after a connection,
 * ask for the depth of all the markets, then follow the pushes.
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

/* the tick of the depth thread */
# define DEPTH_TICK_MS  10

/* a price level: the orders of a price added up */
typedef struct depth_level {
    dec_t price;
    dec_t amount;
} depth_level;

typedef struct depth_snap {
    uint64_t    version;        /* of the book it was made of */
    double      time;           /* when it was made, seconds since 1970 */
    uint32_t    refs;
    uint32_t    nasks;
    uint32_t    nbids;
    depth_level levels[];       /* the asks, from the lowest, then the bids, from the highest */
} depth_snap;

/* a snapshot of every market, then the depth thread and its server. -1 on
 * failure, said in the log */
int init_depth(void);

/* stop the depth thread and close its connections */
void fini_depth(void);

/* the snapshot of the market, with a reference. Never NULL after
 * init_depth. Holding no lock */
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

/* for the status: snapshots made since the start, connections now */
void depth_stats(uint64_t *made, uint32_t *connections);

# endif
