/*
 * The order books: limit orders, matching, settlement, and the queries of
 * a book. See doc/matchengine_design.md, 7.
 */

# ifndef _ME_MATCH_H_
# define _ME_MATCH_H_

# include <stdint.h>
# include <stddef.h>

# include "me_market.h"

typedef struct order_t {
    uint64_t    id;
    market_t   *market;
    uint32_t    user_id;
    uint32_t    side;           /* MARKET_ORDER_SIDE_ASK or _BID */
    uint32_t    option;         /* not used yet */
    double      create_time;
    double      update_time;
    dec_t       price;          /* price_prec */
    dec_t       amount;         /* amount_prec */
    dec_t       left;           /* amount_prec */
    dec_t       frozen;         /* ask: of stock, bid: of money, in its prec */
    dec_t       deal_stock;     /* amount_prec */
    dec_t       deal_money;     /* money prec */
    dec_t       money_fee;      /* money prec */
    dec_t       stock_fee;      /* stock prec */
    char        source[SOURCE_MAX_LEN + 1];
} order_t;

/* the last order id and deal id given, atomic */
extern uint64_t order_id_last;
extern uint64_t deal_id_last;

/* the book of a market */
int match_init_market(market_t *m);

/*
 * With the write lock of the market, in a writer thread. amount and price
 * are checked already (scale, minimum, maximum). Return 0 and the order as
 * it is after matching in *result, or an ERR_xxx code.
 */
int match_put_limit(market_t *m, uint32_t user_id, uint32_t side, dec_t amount, dec_t price,
        const char *source, uint32_t option, order_t *result);
int match_cancel(market_t *m, uint32_t user_id, uint64_t order_id, order_t *result);

/*
 * Queries, with the read lock of the market.
 */
const order_t *match_order_get(market_t *m, uint64_t order_id);

typedef struct depth_level {
    dec_t price;
    dec_t amount;
} depth_level;
/* the price levels of a side, best first, made of its first max_orders
 * orders at most; a last level that may have more orders than these is
 * left out. levels has room for max_orders */
size_t match_depth(market_t *m, uint32_t side, depth_level *levels, size_t max_orders);
/* the orders of a user in a market, newest first, from offset on */
size_t match_pending(market_t *m, uint32_t user_id, size_t offset, size_t limit, order_t *out, size_t *total);

/*
 * Restore, from a snapshot and the binlog: put an order in its book, or
 * change the one with its id; take one out.
 */
int match_restore_order(const order_t *order);
int match_restore_delete(market_t *m, uint64_t order_id);

/* every order of every book, for the snapshot */
void match_walk(void (*fn)(const order_t *order, void *arg), void *arg);
size_t match_order_count(void);

# endif
