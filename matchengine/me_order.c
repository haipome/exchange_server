/*
 * The order books, see me_order.h and doc/matchengine_design.md, 7.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <inttypes.h>

# include "me_order.h"
# include "me_balance.h"
# include "me_binlog.h"
# include "me_fee.h"
# include "me_message.h"
# include "ut_misc.h"
# include "ut_log.h"

/* how a trade changes a balance, see settle */
typedef enum settle_op {
    SETTLE_ADD,
    SETTLE_SUB,
    SETTLE_SUB_FROZEN,
} settle_op;

/* a trade between two orders, and what each side pays */
typedef struct trade_info {
    uint64_t       id;
    double         time;
    market_t      *market;
    uint32_t       taker_side;
    order_t       *ask;
    order_t       *bid;
    dec_t          price;
    dec_t          amount;          /* at the precision of the market */
    dec_t          stock;           /* the amount, at the precision of the stock */
    dec_t          money;           /* price x amount, truncated */
    dec_t          ask_fee;         /* in the money */
    dec_t          bid_fee;         /* in bid_fee_asset */
    const asset_t *bid_fee_asset;
} trade_info;

uint64_t order_id_last;
uint64_t trade_id_last;

/*
 * The book.
 */

/* orders by id: by the time they came */
static int order_id_cmp(const order_t *a, const order_t *b)
{
    return (a->id > b->id) - (a->id < b->id);
}

/* asks: cheapest first; orders of a price in the order they came */
static int ask_compare(const void *v1, const void *v2)
{
    int c = dec_cmp(((const order_t *)v1)->price, ((const order_t *)v2)->price);
    return c ? c : order_id_cmp(v1, v2);
}

/* bids: dearest first */
static int bid_compare(const void *v1, const void *v2)
{
    int c = dec_cmp(((const order_t *)v2)->price, ((const order_t *)v1)->price);
    return c ? c : order_id_cmp(v1, v2);
}

/* the orders of a user: newest first */
static int user_compare(const void *v1, const void *v2)
{
    return order_id_cmp(v2, v1);
}

static uint32_t u64_hash(const void *key)
{
    return dict_hash_u64((uint64_t)(uintptr_t)key);
}

static int ptr_compare(const void *a, const void *b)
{
    return a != b;
}

static void skiplist_free(void *val)
{
    skiplist_release(val);
}

int order_init_market(market_t *m)
{
    skiplist_type ask = { NULL, NULL, ask_compare };
    skiplist_type bid = { NULL, NULL, bid_compare };
    dict_types orders = { u64_hash, ptr_compare, NULL, NULL, NULL, NULL };
    dict_types users = { u64_hash, ptr_compare, NULL, NULL, NULL, skiplist_free };
    m->asks = skiplist_create(&ask);
    if (m->asks == NULL)
        return -1;
    m->bids = skiplist_create(&bid);
    if (m->bids == NULL)
        return -1;
    m->orders = dict_create(&orders, 1024);
    if (m->orders == NULL)
        return -1;
    m->user_orders = dict_create(&users, 1024);
    if (m->user_orders == NULL)
        return -1;
    return 0;
}

/* the book changed: its depth is to be made again (me_depth.h) */
static void book_changed(market_t *m)
{
    __atomic_add_fetch(&m->book_version, 1, __ATOMIC_RELEASE);
}

/* the list of the orders of a user in the market, if it is empty: away */
static void drop_empty_list(market_t *m, void *uid, dict_entry *e)
{
    if (skiplist_len((skiplist_t *)e->val) == 0)
        dict_delete(m->user_orders, uid);
}

static int book_insert(market_t *m, order_t *o)
{
    skiplist_t *side = o->side == MARKET_ORDER_SIDE_ASK ? m->asks : m->bids;
    void *uid = (void *)(uintptr_t)o->user_id;
    dict_entry *e = dict_find(m->user_orders, uid);
    if (e == NULL) {
        skiplist_type type = { NULL, NULL, user_compare };
        skiplist_t *list = skiplist_create(&type);
        if (list == NULL)
            return -1;
        e = dict_add(m->user_orders, uid, list);
        if (e == NULL) {
            skiplist_release(list);
            return -1;
        }
    }
    if (skiplist_insert(side, o) == NULL) {
        drop_empty_list(m, uid, e);
        return -1;
    }
    if (dict_add(m->orders, (void *)(uintptr_t)o->id, o) == NULL) {
        skiplist_remove(side, o);
        drop_empty_list(m, uid, e);
        return -1;
    }
    if (skiplist_insert(e->val, o) == NULL) {
        skiplist_remove(side, o);
        dict_delete(m->orders, (void *)(uintptr_t)o->id);
        drop_empty_list(m, uid, e);
        return -1;
    }
    book_changed(m);
    return 0;
}

static void book_remove(market_t *m, order_t *o)
{
    book_changed(m);
    skiplist_remove(o->side == MARKET_ORDER_SIDE_ASK ? m->asks : m->bids, o);
    dict_delete(m->orders, (void *)(uintptr_t)o->id);
    void *uid = (void *)(uintptr_t)o->user_id;
    dict_entry *e = dict_find(m->user_orders, uid);
    if (e) {
        skiplist_remove(e->val, o);
        drop_empty_list(m, uid, e);
    }
}

/*
 * Balances. Every change is checked: one that fails where it can't (a
 * frozen amount that is not there) is a bug, logged with log_fatal.
 */

static dec_t neg(dec_t v)
{
    dec_t r = { -v.coef, v.scale };
    return r;
}

/* the frozen amount an order has left goes back to available */
static void unfreeze_left(order_t *o)
{
    if (dec_is_zero(o->frozen))
        return;
    market_t *m = o->market;
    const asset_t *asset = o->side == MARKET_ORDER_SIDE_ASK ? m->stock : m->money;
    balance_user u;
    if (balance_lock_write(&u, o->user_id) < 0) {
        log_fatal("out of memory: frozen %s %s of order %"PRIu64" not given back",
                dec_str(o->frozen, false), asset->name, o->id);
        return;
    }
    int ret = balance_unfreeze(&u, asset, o->frozen);
    if (ret != 0)
        log_fatal("bug: unfreeze of user %u, %s %s failed: %d", o->user_id, asset->name, dec_str(o->frozen, false), ret);
    balance_unlock(&u);
    dec_make(&o->frozen, 0, asset->prec);
}

/* an order that is done: out of the book (if it is there), frozen back,
 * to the output if it was filled at all, into *result as it ends (if result
 * is not NULL: the taker or the order cancelled, not a maker). Freed */
static void finish_order(market_t *m, order_t *o, bool in_book, order_t *result)
{
    if (in_book) {
        book_remove(m, o);
        binlog_order_del(m, o->id);
    }
    unfreeze_left(o);
    if (!dec_is_zero(o->filled_stock))
        message_order(o);
    if (result)
        *result = *o;
    free(o);
}

/*
 * A trade.
 */

/* the fee rate of the user of an order in a trade: as the taker or the maker */
static dec_t trade_fee_rate(const order_t *o, const order_t *taker)
{
    fee_rate rates;
    fee_get(o->user_id, &rates);
    if (o == taker)
        return rates.taker;
    return rates.maker;
}

/* whether sum + more goes past ME_MAX_COEF, in the scale of sum */
static bool beyond_max(dec_t sum, dec_t more)
{
    dec_t total;
    if (dec_add(&total, sum, more) < 0)
        return true;
    return total.coef > ME_MAX_COEF;
}

/* the trade between the taker and the maker, at the price of the maker,
 * of want of the stock at most (amount_prec); -1 if its value overflows (a
 * bug, logged) */
static int trade_init(trade_info *d, market_t *m, order_t *taker, order_t *maker, dec_t want, double now)
{
    d->market = m;
    d->time = now;
    d->taker_side = taker->side;
    if (taker->side == MARKET_ORDER_SIDE_ASK) {
        d->ask = taker;
        d->bid = maker;
    } else {
        d->ask = maker;
        d->bid = taker;
    }
    d->price = maker->price;
    if (dec_cmp(want, maker->left) < 0)
        d->amount = want;
    else
        d->amount = maker->left;

    /* its value, truncated to the money: the same for both sides */
    if (dec_mul(&d->money, d->price, d->amount, m->money->prec, DEC_ROUND_DOWN) < 0) {
        log_fatal("bug: overflow in a trade of %s: %s x %s", m->name, dec_str(d->price, false), dec_str(d->amount, false));
        return -1;
    }
    if (dec_rescale(&d->stock, d->amount, m->stock->prec, DEC_ROUND_DOWN) < 0) {
        log_fatal("bug: overflow in a trade of %s: amount %s", m->name, dec_str(d->amount, false));
        return -1;
    }
    /* what the taker adds up stays within ME_MAX_COEF: trading at the
     * prices of others, an ask may take in more money than it asked for,
     * and a market bid more stock. A maker trades at its own price, within
     * what it was checked for */
    if (beyond_max(taker->filled_money, d->money) || beyond_max(taker->filled_stock, d->amount)) {
        log_warn("order %"PRIu64" of %s stops: what it filled reaches the most an order may add up",
                taker->id, m->name);
        return -1;
    }
    d->id = __atomic_add_fetch(&trade_id_last, 1, __ATOMIC_RELAXED);
    return 0;
}

/*
 * A change of a balance of the user of an order in a trade, and its line in
 * the output. amount is positive: SETTLE_SUB and SETTLE_SUB_FROZEN take it
 * away. An amount of 0 (a trade or a fee truncated) changes nothing.
 */
static void settle(balance_user *u, const trade_info *d, const order_t *o, settle_op op,
        const asset_t *asset, dec_t amount, const char *business)
{
    if (dec_is_zero(amount))
        return;
    int ret = 0;
    dec_t change = amount;
    switch (op) {
    case SETTLE_ADD:
        ret = balance_add(u, asset, amount);
        break;
    case SETTLE_SUB:
        ret = balance_sub(u, asset, amount);
        change = neg(amount);
        break;
    case SETTLE_SUB_FROZEN:
        ret = balance_sub_frozen(u, asset, amount);
        change = neg(amount);
        break;
    }
    if (ret != 0) {
        log_fatal("bug: %s of user %u, %s %s failed: %d", business, o->user_id, asset->name, dec_str(amount, false), ret);
        return;
    }
    balance_t after;
    balance_get(u, asset, &after);
    balance_line line;
    line.time = d->time;
    line.user_id = o->user_id;
    line.asset = asset;
    line.business = business;
    line.change = change;
    line.balance = after.available;
    line.detail = NULL;
    line.market = d->market;
    line.order_id = o->id;
    line.trade_id = d->id;
    message_balance(&line);
}

/* the seller: gives the stock it froze, gets the money, pays its fee in
 * money (what it gets) */
static void settle_seller(trade_info *d, dec_t rate)
{
    order_t *ask = d->ask;
    const asset_t *stock = d->market->stock;
    const asset_t *money = d->market->money;
    dec_mul(&d->ask_fee, d->money, rate, money->prec, DEC_ROUND_DOWN);

    balance_user u;
    if (balance_lock_write(&u, ask->user_id) < 0) {
        log_fatal("out of memory: trade %"PRIu64" not settled for user %u", d->id, ask->user_id);
        return;
    }
    settle(&u, d, ask, SETTLE_SUB_FROZEN, stock, d->stock, "trade");
    settle(&u, d, ask, SETTLE_ADD, money, d->money, "trade");
    settle(&u, d, ask, SETTLE_SUB, money, d->ask_fee, "fee");
    balance_unlock(&u);
}

/* the buyer: pays the money it froze, gets the stock; its fee in money if
 * its available money covers it, else in the stock it gets */
static void settle_buyer(trade_info *d, dec_t rate)
{
    order_t *bid = d->bid;
    const asset_t *stock = d->market->stock;
    const asset_t *money = d->market->money;
    d->bid_fee_asset = money;
    dec_mul(&d->bid_fee, d->money, rate, money->prec, DEC_ROUND_DOWN);

    balance_user u;
    if (balance_lock_write(&u, bid->user_id) < 0) {
        log_fatal("out of memory: trade %"PRIu64" not settled for user %u", d->id, bid->user_id);
        return;
    }
    settle(&u, d, bid, SETTLE_SUB_FROZEN, money, d->money, "trade");
    settle(&u, d, bid, SETTLE_ADD, stock, d->stock, "trade");

    balance_t now;
    balance_get(&u, money, &now);
    if (dec_cmp(now.available, d->bid_fee) < 0) {
        d->bid_fee_asset = stock;
        dec_mul(&d->bid_fee, d->stock, rate, stock->prec, DEC_ROUND_DOWN);
    }
    settle(&u, d, bid, SETTLE_SUB, d->bid_fee_asset, d->bid_fee, "fee");
    balance_unlock(&u);
}

/* a fee to the system user; a fee of 0 changes nothing */
static void add_fee_income(balance_user *u, const asset_t *asset, dec_t fee)
{
    if (dec_is_zero(fee))
        return;
    int ret = balance_add(u, asset, fee);
    if (ret != 0)
        log_fatal("bug: fee income of the system user, %s %s failed: %d", asset->name, dec_str(fee, false), ret);
}

/* the fees of both sides to the system user */
static void collect_fees(const trade_info *d)
{
    if (dec_is_zero(d->ask_fee) && dec_is_zero(d->bid_fee))
        return;
    balance_user u;
    if (balance_lock_write(&u, SYSTEM_USER) < 0) {
        log_fatal("out of memory: the fees of trade %"PRIu64" not given to the system user", d->id);
        return;
    }
    add_fee_income(&u, d->market->money, d->ask_fee);
    add_fee_income(&u, d->bid_fee_asset, d->bid_fee);
    balance_unlock(&u);
}

/* what the trade did to both orders, and the last price of the market. A
 * market bid has the money it may still spend left, not the stock */
static void update_orders(const trade_info *d)
{
    order_t *ask = d->ask;
    order_t *bid = d->bid;
    dec_sub(&ask->left, ask->left, d->amount);
    if (bid->type == MARKET_ORDER_TYPE_MARKET)
        dec_sub(&bid->left, bid->left, d->money);
    else
        dec_sub(&bid->left, bid->left, d->amount);
    dec_sub(&ask->frozen, ask->frozen, d->stock);
    dec_sub(&bid->frozen, bid->frozen, d->money);
    dec_add(&ask->filled_stock, ask->filled_stock, d->amount);
    dec_add(&bid->filled_stock, bid->filled_stock, d->amount);
    dec_add(&ask->filled_money, ask->filled_money, d->money);
    dec_add(&bid->filled_money, bid->filled_money, d->money);
    dec_add(&ask->money_fee, ask->money_fee, d->ask_fee);
    if (d->bid_fee_asset == d->market->money)
        dec_add(&bid->money_fee, bid->money_fee, d->bid_fee);
    else
        dec_add(&bid->stock_fee, bid->stock_fee, d->bid_fee);
    ask->update_time = d->time;
    bid->update_time = d->time;
    d->market->last = d->price;
}

/*
 * One trade between the taker and the order at the top of the other side,
 * at the price of that one, of want of the stock at most: both users
 * settled, the fees to the system user, both orders updated, the trade to
 * the output. -1 if it can't be made (its value overflows, or the taker
 * would add up more than ME_MAX_COEF): nothing is changed then.
 */
static int execute_trade(market_t *m, order_t *taker, order_t *maker, dec_t want, double now)
{
    trade_info d;
    if (trade_init(&d, m, taker, maker, want, now) < 0)
        return -1;
    book_changed(m);        /* the maker, in the book, has less left */

    dec_t ask_rate = trade_fee_rate(d.ask, taker);
    dec_t bid_rate = trade_fee_rate(d.bid, taker);
    settle_seller(&d, ask_rate);
    settle_buyer(&d, bid_rate);
    collect_fees(&d);
    update_orders(&d);

    message_trade(now, d.id, m, d.taker_side, d.ask, d.bid, d.price, d.amount, d.money,
            d.ask_fee, m->money, d.bid_fee, d.bid_fee_asset);
    return 0;
}

/* a maker after a trade: out of the book once filled, else what it has
 * left to the binlog */
static void maker_traded(market_t *m, order_t *maker)
{
    if (dec_is_zero(maker->left))
        finish_order(m, maker, true, NULL);
    else
        binlog_order(maker);
}

/* whether a maker's price is worse for the taker than limit: below it for
 * an ask, above it for a bid */
static bool past_price(uint32_t side, dec_t maker_price, dec_t limit)
{
    int c = dec_cmp(maker_price, limit);
    if (side == MARKET_ORDER_SIDE_ASK)
        return c < 0;
    return c > 0;
}

/* what a new order freezes: of the asset it gives, the stock of an ask or
 * the money of a bid. 0, or an ERR_ code */
static int freeze_for_order(uint32_t user_id, const asset_t *asset, dec_t frozen)
{
    balance_user u;
    if (balance_lock_write(&u, user_id) < 0)
        return ERR_INTERNAL;
    int ret = balance_freeze(&u, asset, frozen);
    balance_unlock(&u);
    if (ret == -1)
        return ERR_BALANCE_NOT_ENOUGH;
    if (ret < 0)
        return ERR_INTERNAL;
    return 0;
}

/* a new order with what it froze, nothing filled; NULL if memory ran out,
 * and then what it froze is given back */
static order_t *new_order(market_t *m, uint32_t user_id, uint32_t type, uint32_t side, dec_t price, dec_t amount,
        dec_t frozen, const char *source, uint32_t option, double now)
{
    order_t *o = calloc(1, sizeof(order_t));
    if (o == NULL) {
        const asset_t *asset = side == MARKET_ORDER_SIDE_ASK ? m->stock : m->money;
        balance_user u;
        if (balance_lock_write(&u, user_id) == 0) {
            balance_unfreeze(&u, asset, frozen);
            balance_unlock(&u);
        }
        return NULL;
    }
    o->id = __atomic_add_fetch(&order_id_last, 1, __ATOMIC_RELAXED);
    o->market = m;
    o->user_id = user_id;
    o->type = type;
    o->side = side;
    o->option = option;
    o->create_time = now;
    o->update_time = now;
    o->price = price;
    o->amount = amount;
    o->left = amount;
    o->frozen = frozen;
    dec_make(&o->filled_stock, 0, m->amount_prec);
    dec_make(&o->filled_money, 0, m->money->prec);
    dec_make(&o->money_fee, 0, m->money->prec);
    dec_make(&o->stock_fee, 0, m->stock->prec);
    sstrncpy(o->source, source ? source : "", sizeof(o->source));
    return o;
}

int order_put_limit(market_t *m, uint32_t user_id, uint32_t side, dec_t amount, dec_t price,
        const char *source, uint32_t option, order_t *result)
{
    if (m->status != MARKET_STATUS_NORMAL)
        return ERR_MARKET_SUSPENDED;

    /* freeze: the stock to sell, or the money to pay, rounded up */
    const asset_t *asset = side == MARKET_ORDER_SIDE_ASK ? m->stock : m->money;
    dec_t frozen;
    if (side == MARKET_ORDER_SIDE_ASK) {
        if (dec_rescale(&frozen, amount, asset->prec, DEC_ROUND_DOWN) < 0)
            return ERR_INVALID_ARGUMENT;
    } else {
        if (dec_mul(&frozen, price, amount, asset->prec, DEC_ROUND_UP) < 0)
            return ERR_INVALID_ARGUMENT;
    }
    int ret = freeze_for_order(user_id, asset, frozen);
    if (ret != 0)
        return ret;
    double now = current_timestamp();
    order_t *o = new_order(m, user_id, MARKET_ORDER_TYPE_LIMIT, side, price, amount, frozen, source, option, now);
    if (o == NULL)
        return ERR_INTERNAL;

    /* match against the other side, best price first, up to its price */
    skiplist_t *other = side == MARKET_ORDER_SIDE_ASK ? m->bids : m->asks;
    bool filled = false;
    bool stuck = false;
    while (!dec_is_zero(o->left)) {
        skiplist_node *node = skiplist_first(other);
        if (node == NULL)
            break;      /* the other side is empty */
        order_t *maker = node->value;
        if (past_price(side, maker->price, o->price))
            break;
        if (execute_trade(m, o, maker, o->left, now) < 0) {
            /* the trade can't be made: the taker stops here, and is done
             * with what it was filled so far, rather than meet the same
             * maker again for ever */
            stuck = true;
            break;
        }
        filled = true;
        maker_traded(m, maker);
    }
    if (filled)
        binlog_market(m);

    if (dec_is_zero(o->left) || stuck) {
        /* all done at once, or it can't go on: never in the book */
        finish_order(m, o, false, result);
        return 0;
    }
    if (book_insert(m, o) < 0) {
        log_fatal("out of memory: order %"PRIu64" can't be put in the book, it is cancelled", o->id);
        finish_order(m, o, false, result);
        return 0;
    }
    binlog_order(o);
    *result = *o;
    return 0;
}

/* what a market order takes from the maker at the top: the stock left of
 * an ask; for a bid, the stock its money left pays at the maker's price,
 * truncated to the amount of the market, 0 once it pays for none */
static int market_want(const market_t *m, const order_t *o, const order_t *maker, dec_t *want)
{
    if (o->side == MARKET_ORDER_SIDE_ASK) {
        *want = o->left;
        return 0;
    }
    return dec_div(want, o->left, maker->price, m->amount_prec, DEC_ROUND_DOWN);
}

/* the worst price a market order takes: the best of the other side, less
 * m->protect for an ask (rounded up) or plus it for a bid (rounded down),
 * at the price_prec of the market */
static int worst_price(const market_t *m, uint32_t side, dec_t best, dec_t *worst)
{
    dec_t one = DEC_INIT(1, 0);
    dec_t factor;
    if (side == MARKET_ORDER_SIDE_ASK) {
        if (dec_sub(&factor, one, m->protect) < 0)
            return -1;
        return dec_mul(worst, best, factor, m->price_prec, DEC_ROUND_UP);
    }
    if (dec_add(&factor, one, m->protect) < 0)
        return -1;
    return dec_mul(worst, best, factor, m->price_prec, DEC_ROUND_DOWN);
}

int order_put_market(market_t *m, uint32_t user_id, uint32_t side, dec_t amount,
        const char *source, uint32_t option, order_t *result)
{
    if (m->status != MARKET_STATUS_NORMAL)
        return ERR_MARKET_SUSPENDED;
    skiplist_t *other = side == MARKET_ORDER_SIDE_ASK ? m->bids : m->asks;
    skiplist_node *top = skiplist_first(other);
    if (top == NULL)
        return ERR_NO_LIQUIDITY;
    /* the worst price it takes, from the best of the other side now */
    dec_t worst;
    if (worst_price(m, side, ((const order_t *)top->value)->price, &worst) < 0)
        return ERR_INVALID_ARGUMENT;

    /* freeze: the stock to sell, or all the money to spend */
    const asset_t *asset = side == MARKET_ORDER_SIDE_ASK ? m->stock : m->money;
    dec_t frozen;
    if (dec_rescale(&frozen, amount, asset->prec, DEC_ROUND_DOWN) < 0)
        return ERR_INVALID_ARGUMENT;
    int ret = freeze_for_order(user_id, asset, frozen);
    if (ret != 0)
        return ret;
    /* its price is the worst it takes, for whoever reads the order */
    double now = current_timestamp();
    order_t *o = new_order(m, user_id, MARKET_ORDER_TYPE_MARKET, side, worst, amount, frozen, source, option, now);
    if (o == NULL)
        return ERR_INTERNAL;

    /* take the other side, best price first, as far as it goes and the
     * worst price allows */
    bool filled = false;
    while (!dec_is_zero(o->left)) {
        skiplist_node *node = skiplist_first(other);
        if (node == NULL)
            break;      /* the other side is used up */
        order_t *maker = node->value;
        if (past_price(side, maker->price, worst))
            break;
        dec_t want;
        if (market_want(m, o, maker, &want) < 0)
            break;
        if (dec_is_zero(want))
            break;      /* a bid whose money left pays for no unit at this price */
        if (execute_trade(m, o, maker, want, now) < 0)
            break;      /* the trade can't be made: done with what it has */
        filled = true;
        maker_traded(m, maker);
    }
    if (filled)
        binlog_market(m);

    /* never in the book: what it did not take is given back */
    finish_order(m, o, false, result);
    return 0;
}

int order_cancel(market_t *m, uint32_t user_id, uint64_t order_id, order_t *result)
{
    dict_entry *e = dict_find(m->orders, (void *)(uintptr_t)order_id);
    if (e == NULL)
        return ERR_ORDER_NOT_FOUND;
    order_t *o = e->val;
    if (o->user_id != user_id)
        return ERR_USER_NOT_MATCH;
    o->update_time = current_timestamp();
    finish_order(m, o, true, result);
    return 0;
}

const order_t *order_get(market_t *m, uint64_t order_id)
{
    dict_entry *e = dict_find(m->orders, (void *)(uintptr_t)order_id);
    return e ? e->val : NULL;
}

size_t order_pending(market_t *m, uint32_t user_id, size_t offset, size_t limit, order_t *out, size_t *total)
{
    dict_entry *e = dict_find(m->user_orders, (void *)(uintptr_t)user_id);
    *total = e ? skiplist_len((skiplist_t *)e->val) : 0;
    if (e == NULL)
        return 0;
    skiplist_iter iter;
    size_t i = 0, n = 0;
    skiplist_iter_init(&iter, e->val);
    while (n < limit) {
        skiplist_node *node = skiplist_next(&iter);
        if (node == NULL)
            break;
        if (i < offset) {
            i++;
            continue;
        }
        out[n] = *(const order_t *)node->value;
        n++;
    }
    return n;
}

int order_restore(const order_t *order)
{
    market_t *m = order->market;
    dict_entry *e = dict_find(m->orders, (void *)(uintptr_t)order->id);
    if (e) {
        /* changed by a trade: the place in the book (price, id) is the same */
        order_t *o = e->val;
        o->left = order->left;
        o->frozen = order->frozen;
        o->filled_stock = order->filled_stock;
        o->filled_money = order->filled_money;
        o->money_fee = order->money_fee;
        o->stock_fee = order->stock_fee;
        o->update_time = order->update_time;
    } else {
        order_t *o = malloc(sizeof(order_t));
        if (o == NULL)
            return -1;
        *o = *order;
        if (book_insert(m, o) < 0) {
            free(o);
            return -1;
        }
    }
    if (order->id > order_id_last)
        order_id_last = order->id;
    return 0;
}

int order_restore_delete(market_t *m, uint64_t order_id)
{
    dict_entry *e = dict_find(m->orders, (void *)(uintptr_t)order_id);
    if (e == NULL)
        return 0;
    order_t *o = e->val;
    book_remove(m, o);
    free(o);
    return 0;
}

void order_walk(void (*fn)(const order_t *order, void *arg), void *arg)
{
    for (size_t i = 0; i < market_count(); i++) {
        market_t *m = market_at(i);
        dict_iterator iter;
        dict_entry *e;
        dict_iter_init(&iter, m->orders);
        while ((e = dict_next(&iter)) != NULL)
            fn(e->val, arg);
    }
}

size_t order_count(void)
{
    size_t n = 0;
    for (size_t i = 0; i < market_count(); i++) {
        market_t *m = market_at(i);
        market_lock_read(m);
        n += dict_size(m->orders);
        market_unlock(m);
    }
    return n;
}
