/*
 * The markets, from markets.json: read once at the start. The
 * configuration of a market never changes and is read without a lock; its
 * status, last price and book are behind the lock of the market.
 */

# ifndef _ME_MARKET_H_
# define _ME_MARKET_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>
# include <pthread.h>

# include "ut_define.h"
# include "ut_dec.h"
# include "ut_dict.h"
# include "ut_skiplist.h"
# include "ut_list.h"
# include "ut_rwlock.h"
# include "me_asset.h"

# define MARKET_STATUS_NORMAL       0
# define MARKET_STATUS_SUSPENDED    1

/*
 * The biggest coefficient of an amount or a value (price x amount) an order
 * may have, in the scale of its asset: 10^18, a ninth of what an int64
 * holds (10 billion of an asset of 8 decimals). What an order adds up
 * stays within it: a maker trades at its own price, as checked, and a
 * taker stops before a trade that would pass it (trade_init). A sum over
 * orders (a level of the depth) may not, and is capped there.
 */
# define ME_MAX_COEF 1000000000000000000LL

/* the price steps of a market to merge its depth by (markets.json
 * "depth_steps"), at most */
# define DEPTH_STEPS_MAX 7

/* the name of a writer group (markets.json "writer"): the thread is named
 * me_w and the group, 15 characters at most */
# define WRITER_GROUP_MAX_LEN 11

/* an order that finished lately, and when */
typedef struct finished_slot {
    struct order_t *order;
    double          time;
} finished_slot;

/* the orders that finished lately, oldest first: a ring of cap slots,
 * count of them from head */
typedef struct finished_queue {
    finished_slot *slots;
    size_t         cap;
    size_t         head;
    size_t         count;
} finished_queue;

typedef struct market_t {
    /* configuration */
    uint32_t        id;             /* what requests, the binlog and the snapshot name it by */
    char            name[MARKET_NAME_MAX_LEN + 1];  /* for people: logs, output, the cli */
    const asset_t  *stock;
    const asset_t  *money;
    int             price_prec;
    int             amount_prec;
    dec_t           min_amount;
    dec_t           protect;        /* a market order goes this far from the best price (market_order_protect) */
    dec_t           depth_steps[DEPTH_STEPS_MAX];   /* the price steps that clients may merge the depth by, from small to big */
    int             depth_step_count;
    char            writer_group[WRITER_GROUP_MAX_LEN + 1];    /* its writer thread with the others of the group, "" for the shared writers */
    int             writer;         /* the writer thread of its orders (me_writer.h) */

    /* the lock of the market: a request holds it while it works on the
     * market, a write lock to change it, a read lock to look. Held a few
     * microseconds: a thread that finds it taken spins before it sleeps */
    rwlock_t        lock;

    /* under the lock */
    uint32_t        status;
    dec_t           last;           /* last price, 0 before the first trade */
    skiplist_t     *asks;           /* by price up, then by id */
    skiplist_t     *bids;           /* by price down, then by id */
    dict_t         *orders;         /* order id -> order_t */
    dict_t         *user_orders;    /* user id -> list_t (ut_list) of its orders, newest first */
    /* the orders that finished in the last finished_keep_seconds, at most
     * finished_keep_max of them, filled or not, for order.pending_detail
     * until the history has them (me_order.c); not in the binlog nor in
     * snapshots */
    dict_t         *finished;       /* order id -> order_t */
    finished_queue  finished_queue;

    /* the depth, see me_depth.h. book_version changes, under the write
     * lock, whenever the book does, and is read without a lock; depth is
     * the last snapshot of the levels, behind depth_lock (a moment) */
    uint64_t            book_version;
    struct depth_snap  *depth;
    pthread_spinlock_t  depth_lock;
} market_t;

/* read and check markets.json; the assets are loaded already. -1 on
 * failure, with the reason on stderr */
int init_market(const char *path);

market_t *market_get(const char *name);
market_t *market_get_id(uint32_t id);
size_t market_count(void);
/* the writer groups: writers 0 .. this - 1, one for each */
int market_group_count(void);
market_t *market_at(size_t index);
/* the place of a market in the order of the file: market_at(market_index(m)) == m */
size_t market_index(const market_t *market);

static inline void market_lock_write(market_t *m) { rwlock_wrlock(&m->lock); }
static inline void market_lock_read(market_t *m)  { rwlock_rdlock(&m->lock); }
static inline void market_unlock(market_t *m)     { rwlock_unlock(&m->lock); }

/* with the write lock, in a writer thread: suspend or resume trading */
void market_set_status(market_t *m, uint32_t status);

/* the status and last price of a market, while the state is restored */
int market_restore(uint32_t id, uint32_t status, dec_t last);

# endif
