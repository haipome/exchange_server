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

uint64_t order_id_last;
uint64_t deal_id_last;

/*
 * The book.
 */

static int dec_cmp_order(const order_t *a, const order_t *b)
{
    return (a->id > b->id) - (a->id < b->id);
}

/* asks: cheapest first; orders of a price in the order they came */
static int ask_compare(const void *v1, const void *v2)
{
    int c = dec_cmp(((const order_t *)v1)->price, ((const order_t *)v2)->price);
    return c ? c : dec_cmp_order(v1, v2);
}

/* bids: dearest first */
static int bid_compare(const void *v1, const void *v2)
{
    int c = dec_cmp(((const order_t *)v2)->price, ((const order_t *)v1)->price);
    return c ? c : dec_cmp_order(v1, v2);
}

/* the orders of a user: newest first */
static int user_compare(const void *v1, const void *v2)
{
    return dec_cmp_order(v2, v1);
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
    m->bids = skiplist_create(&bid);
    m->orders = dict_create(&orders, 1024);
    m->user_orders = dict_create(&users, 1024);
    return m->asks && m->bids && m->orders && m->user_orders ? 0 : -1;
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
        if (skiplist_len((skiplist_t *)e->val) == 0)
            dict_delete(m->user_orders, uid);
    }
}

/*
 * Balances. Every change is checked: one that fails where it can't (a
 * frozen amount that is not there) is a bug, logged with log_fatal.
 */

static void must(int ret, const char *what, uint32_t user_id, const asset_t *asset, dec_t amount)
{
    if (ret != 0)
        log_fatal("bug: %s of user %u, %s %s failed: %d", what, user_id, asset->name, dec_str(amount), ret);
}

/* a deal or a fee may be 0 (truncated): nothing to change then */
static int change(int (*op)(balance_user *, const asset_t *, dec_t), balance_user *u, const asset_t *asset, dec_t v)
{
    if (dec_is_zero(v))
        return 0;
    return op(u, asset, v);
}

static dec_t neg(dec_t v)
{
    dec_t r = { -v.coef, v.scale };
    return r;
}

static void history(double now, uint32_t user_id, const asset_t *asset, const char *business,
        dec_t change_value, const balance_t *after, const market_t *m, uint64_t order_id, uint64_t deal_id)
{
    if (!dec_is_zero(change_value))
        message_trade_balance(now, user_id, asset, business, change_value, after->available, m, order_id, deal_id);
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
        log_fatal("out of memory: frozen %s %s of order %"PRIu64" not given back", dec_str(o->frozen), asset->name, o->id);
        return;
    }
    must(balance_unfreeze(&u, asset, o->frozen), "unfreeze", o->user_id, asset, o->frozen);
    balance_unlock(&u);
    dec_make(&o->frozen, 0, asset->prec);
}

/* an order that is done: out of the book (if it is there), frozen back,
 * to the output if it had deals. Freed */
static void finish_order(market_t *m, order_t *o, bool in_book)
{
    if (in_book) {
        book_remove(m, o);
        binlog_order_del(m, o->id);
    }
    unfreeze_left(o);
    if (!dec_is_zero(o->deal_stock))
        message_order(o);
    free(o);
}

/*
 * One deal between the taker and the order at the top of the other side,
 * at the price of that one.
 */
static int execute_deal(market_t *m, order_t *taker, order_t *maker, double now)
{
    order_t *ask = taker->side == MARKET_ORDER_SIDE_ASK ? taker : maker;
    order_t *bid = taker->side == MARKET_ORDER_SIDE_ASK ? maker : taker;
    const asset_t *stock = m->stock, *money = m->money;
    dec_t price = maker->price;
    dec_t amount = dec_cmp(taker->left, maker->left) < 0 ? taker->left : maker->left;
    book_changed(m);        /* the maker, in the book, has less left */

    /* the deal, truncated to the money: the same for both sides */
    dec_t deal, stock_amount;
    if (dec_mul(&deal, price, amount, money->prec, DEC_ROUND_DOWN) < 0 ||
            dec_rescale(&stock_amount, amount, stock->prec, DEC_ROUND_DOWN) < 0) {
        log_fatal("bug: overflow in a deal of %s: %s x %s", m->name, dec_str(price), dec_str(amount));
        return -1;
    }

    fee_rate ask_rates, bid_rates;
    fee_get(ask->user_id, &ask_rates);
    fee_get(bid->user_id, &bid_rates);
    dec_t ask_rate = ask == taker ? ask_rates.taker : ask_rates.maker;
    dec_t bid_rate = bid == taker ? bid_rates.taker : bid_rates.maker;
    uint64_t deal_id = __atomic_add_fetch(&deal_id_last, 1, __ATOMIC_RELAXED);

    balance_user u;
    balance_t after;

    /* the seller: gives the stock it froze, gets the money, pays its fee
     * in money (what it gets) */
    dec_t ask_fee;
    dec_mul(&ask_fee, deal, ask_rate, money->prec, DEC_ROUND_DOWN);
    if (balance_lock_write(&u, ask->user_id) == 0) {
        must(balance_sub_frozen(&u, stock, stock_amount), "trade", ask->user_id, stock, stock_amount);
        balance_get(&u, stock, &after);
        history(now, ask->user_id, stock, "trade", neg(stock_amount), &after, m, ask->id, deal_id);
        must(change(balance_add, &u, money, deal), "trade", ask->user_id, money, deal);
        balance_get(&u, money, &after);
        history(now, ask->user_id, money, "trade", deal, &after, m, ask->id, deal_id);
        must(change(balance_sub, &u, money, ask_fee), "fee", ask->user_id, money, ask_fee);
        balance_get(&u, money, &after);
        history(now, ask->user_id, money, "fee", neg(ask_fee), &after, m, ask->id, deal_id);
        balance_unlock(&u);
    } else {
        log_fatal("out of memory: deal %"PRIu64" not settled for user %u", deal_id, ask->user_id);
    }

    /* the buyer: pays the money it froze, gets the stock; its fee in money
     * if its available money covers it, else in the stock it gets */
    dec_t bid_fee, money_fee;
    const asset_t *bid_fee_asset = money;
    dec_mul(&money_fee, deal, bid_rate, money->prec, DEC_ROUND_DOWN);
    if (balance_lock_write(&u, bid->user_id) == 0) {
        must(change(balance_sub_frozen, &u, money, deal), "trade", bid->user_id, money, deal);
        balance_get(&u, money, &after);
        history(now, bid->user_id, money, "trade", neg(deal), &after, m, bid->id, deal_id);
        must(balance_add(&u, stock, stock_amount), "trade", bid->user_id, stock, stock_amount);
        balance_get(&u, stock, &after);
        history(now, bid->user_id, stock, "trade", stock_amount, &after, m, bid->id, deal_id);

        balance_get(&u, money, &after);
        if (dec_cmp(after.available, money_fee) >= 0) {
            bid_fee = money_fee;
        } else {
            bid_fee_asset = stock;
            dec_mul(&bid_fee, stock_amount, bid_rate, stock->prec, DEC_ROUND_DOWN);
        }
        must(change(balance_sub, &u, bid_fee_asset, bid_fee), "fee", bid->user_id, bid_fee_asset, bid_fee);
        balance_get(&u, bid_fee_asset, &after);
        history(now, bid->user_id, bid_fee_asset, "fee", neg(bid_fee), &after, m, bid->id, deal_id);
        balance_unlock(&u);
    } else {
        bid_fee = money_fee;
        log_fatal("out of memory: deal %"PRIu64" not settled for user %u", deal_id, bid->user_id);
    }

    /* the fees to the system user */
    if (!dec_is_zero(ask_fee) || !dec_is_zero(bid_fee)) {
        if (balance_lock_write(&u, SYSTEM_USER) == 0) {
            must(change(balance_add, &u, money, ask_fee), "fee income", SYSTEM_USER, money, ask_fee);
            must(change(balance_add, &u, bid_fee_asset, bid_fee), "fee income", SYSTEM_USER, bid_fee_asset, bid_fee);
            balance_unlock(&u);
        }
    }

    /* the orders */
    dec_sub(&ask->left, ask->left, amount);
    dec_sub(&bid->left, bid->left, amount);
    dec_sub(&ask->frozen, ask->frozen, stock_amount);
    dec_sub(&bid->frozen, bid->frozen, deal);
    dec_add(&ask->deal_stock, ask->deal_stock, amount);
    dec_add(&bid->deal_stock, bid->deal_stock, amount);
    dec_add(&ask->deal_money, ask->deal_money, deal);
    dec_add(&bid->deal_money, bid->deal_money, deal);
    dec_add(&ask->money_fee, ask->money_fee, ask_fee);
    if (bid_fee_asset == money)
        dec_add(&bid->money_fee, bid->money_fee, bid_fee);
    else
        dec_add(&bid->stock_fee, bid->stock_fee, bid_fee);
    ask->update_time = bid->update_time = now;
    m->last = price;

    message_deal(now, deal_id, m, taker->side, ask, bid, price, amount, deal,
            ask_fee, money, bid_fee, bid_fee_asset);
    return 0;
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
    balance_user u;
    if (balance_lock_write(&u, user_id) < 0)
        return ERR_INTERNAL;
    int ret = balance_freeze(&u, asset, frozen);
    balance_unlock(&u);
    if (ret == -1)
        return ERR_BALANCE_NOT_ENOUGH;
    if (ret < 0)
        return ERR_INTERNAL;

    order_t *o = calloc(1, sizeof(order_t));
    if (o == NULL) {
        if (balance_lock_write(&u, user_id) == 0) {
            balance_unfreeze(&u, asset, frozen);
            balance_unlock(&u);
        }
        return ERR_INTERNAL;
    }
    double now = current_timestamp();
    o->id = __atomic_add_fetch(&order_id_last, 1, __ATOMIC_RELAXED);
    o->market = m;
    o->user_id = user_id;
    o->side = side;
    o->option = option;
    o->create_time = o->update_time = now;
    o->price = price;
    o->amount = amount;
    o->left = amount;
    o->frozen = frozen;
    dec_make(&o->deal_stock, 0, m->amount_prec);
    dec_make(&o->deal_money, 0, m->money->prec);
    dec_make(&o->money_fee, 0, m->money->prec);
    dec_make(&o->stock_fee, 0, m->stock->prec);
    sstrncpy(o->source, source ? source : "", sizeof(o->source));

    /* match against the other side, best price first */
    skiplist_t *other = side == MARKET_ORDER_SIDE_ASK ? m->bids : m->asks;
    bool dealt = false;
    bool stuck = false;
    while (!dec_is_zero(o->left)) {
        skiplist_node *node = skiplist_first(other);
        if (node == NULL)
            break;      /* the other side is empty */
        order_t *maker = node->value;
        int c = dec_cmp(maker->price, o->price);
        if ((side == MARKET_ORDER_SIDE_ASK && c < 0) || (side == MARKET_ORDER_SIDE_BID && c > 0))
            break;
        if (execute_deal(m, o, maker, now) < 0) {
            /* the deal can't be made (its value overflows): the taker
             * stops here, and is done with what it dealt so far, rather
             * than meet the same maker again for ever */
            stuck = true;
            break;
        }
        dealt = true;
        if (dec_is_zero(maker->left))
            finish_order(m, maker, true);
        else
            binlog_order(maker);
    }
    if (dealt)
        binlog_market(m);

    if (dec_is_zero(o->left) || stuck) {
        /* all done at once, or it can't go on: never in the book */
        *result = *o;
        dec_make(&result->frozen, 0, asset->prec);
        finish_order(m, o, false);
        return 0;
    }
    if (book_insert(m, o) < 0) {
        log_fatal("out of memory: order %"PRIu64" can't be put in the book, it is cancelled", o->id);
        *result = *o;
        dec_make(&result->frozen, 0, asset->prec);      /* given back by finish_order */
        finish_order(m, o, false);
        return 0;
    }
    binlog_order(o);
    *result = *o;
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
    *result = *o;
    dec_make(&result->frozen, 0, o->frozen.scale);
    finish_order(m, o, true);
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
        /* changed by a deal: the place in the book (price, id) is the same */
        order_t *o = e->val;
        o->left = order->left;
        o->frozen = order->frozen;
        o->deal_stock = order->deal_stock;
        o->deal_money = order->deal_money;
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
