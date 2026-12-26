/*
 * The order books: limit and market orders, matching, settlement, and the
 * queries of a book. See doc/matchengine_design.md, 7.
 */

# ifndef _ME_ORDER_H_
# define _ME_ORDER_H_

# include <stdint.h>
# include <stddef.h>

# include "me_market.h"

typedef struct order_t {
    uint64_t    id;
    market_t   *market;
    uint32_t    user_id;
    uint32_t    type;           /* MARKET_ORDER_TYPE_LIMIT or _MARKET */
    uint32_t    side;           /* MARKET_ORDER_SIDE_ASK or _BID */
    uint32_t    option;         /* not used yet */
    double      create_time;
    double      update_time;
    dec_t       price;          /* price_prec; of a market order: the worst price it takes */
    dec_t       amount;         /* amount_prec; of a market bid: the money to spend, money prec */
    dec_t       left;           /* as amount */
    dec_t       frozen;         /* ask: of stock, bid: of money, in its prec */
    dec_t       filled_stock;   /* amount_prec */
    dec_t       filled_money;   /* money prec */
    dec_t       money_fee;      /* money prec */
    dec_t       stock_fee;      /* stock prec */
    char        source[SOURCE_MAX_LEN + 1];

    /* in the book only (book_insert), so that taking it out needs no
     * search: its node in the side of the book (a skip list) and in the
     * orders of its user (a list, newest first). A copy of an order carries
     * them, and never uses them */
    skiplist_node *book_node;
    list_node     *user_node;
} order_t;

/* the last order id and trade id given, atomic */
extern uint64_t order_id_last;
extern uint64_t trade_id_last;

/* the markets each user has orders in, for order_pending_all */
int init_order(void);
/* the book of a market */
int order_init_market(market_t *m);

/*
 * Changes, with the write lock of the market, in a writer thread; what they
 * are given is checked already (scale, minimum, maximum). Each returns 0
 * and the order as it is after it in *result, or an ERR_ code.
 */

/* a limit order: matched up to its price, the rest in the book */
int order_put_limit(market_t *m, uint32_t user_id, uint32_t side, dec_t amount, dec_t price,
        const char *source, uint32_t option, order_t *result);
/* a market order: an ask sells amount of the stock (amount_prec), a bid
 * spends amount of the money (its prec), at the prices of the other side,
 * best first, as far as that side goes and no worse than m->protect from
 * its best price now: that worst price is the price of the order. What is
 * left is given back; it is never in the book. ERR_NO_LIQUIDITY if the
 * other side is empty */
int order_put_market(market_t *m, uint32_t user_id, uint32_t side, dec_t amount,
        const char *source, uint32_t option, order_t *result);
/* an order of the user out of the book, what it froze given back;
 * ERR_ORDER_NOT_FOUND, ERR_USER_NOT_MATCH */
int order_cancel(market_t *m, uint32_t user_id, uint64_t order_id, order_t *result);

/*
 * Queries, with the read lock of the market.
 */
const order_t *order_get(market_t *m, uint64_t order_id);
/* an order that finished in the last finished_keep_seconds, filled or not;
 * NULL if it is not one, or no longer kept */
const order_t *order_get_finished(market_t *m, uint64_t order_id);

/* the orders of a side of the book, the best price first, and of a price in
 * the order they came; *total in all. With start, those after it: the place of
 * its side, price and id, whether that order is in the book or not. So a page
 * takes no longer however far down it begins */
size_t order_book(market_t *m, uint32_t side, const order_t *start, size_t limit, order_t *out, size_t *total);

/* the orders of a user in a market, newest first, from offset on */
size_t order_pending(market_t *m, uint32_t user_id, size_t offset, size_t limit, order_t *out, size_t *total);
/* the orders of a user in every market, newest first, from offset on, *count
 * of them; *total in all. It takes the read locks of the markets the user
 * has orders in, all at once: the result is of one moment. -1 if memory
 * ran out */
int order_pending_all(uint32_t user_id, size_t offset, size_t limit, order_t *out, size_t *count, size_t *total);

/*
 * Restore, from a snapshot and the binlog: put an order in its book, or
 * change the one with its id; take one out.
 */
int order_restore(const order_t *order);
int order_restore_delete(market_t *m, uint64_t order_id);

/* every order of every book, for the snapshot: the orders of a market by
 * id, oldest first, so that a restore puts each one before the ones of its
 * user it finds there. -1 if memory ran out */
int order_walk(void (*fn)(const order_t *order, void *arg), void *arg);
size_t order_count(void);

# endif
