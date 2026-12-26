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
# include "ut_dict_mt.h"
# include "nw_log.h"
# include "me_config.h"
# include "nw_loop.h"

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

/*
 * The markets a user has orders in, sorted by market id. It changes only
 * when the user's first order goes into a market or its last one leaves,
 * under the write lock of that market. Kept when it is empty: a user who
 * has traded comes back, and the table lock is not taken each time.
 */
typedef struct user_markets {
    size_t     count;
    size_t     cap;
    market_t **list;
} user_markets;

/* a market in order_pending_all: the orders of the user there, newest first */
typedef struct pending_cursor {
    list_node     *next;        /* the node of head, NULL when none */
    const order_t *head;        /* the newest one not taken yet, NULL when none */
} pending_cursor;

uint64_t order_id_last;
uint64_t trade_id_last;

static dict_mt_t *dict_user_markets;    /* user_id -> user_markets */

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

static uint32_t u64_hash(const void *key)
{
    return dict_hash_u64((uint64_t)(uintptr_t)key);
}

static int ptr_compare(const void *a, const void *b)
{
    return a != b;
}

static void list_free(void *val)
{
    list_release(val);
}

/*
 * The markets of the users. Their entry lock is taken by a writer with the
 * write lock of a market, and by a reader with no market lock; with it held,
 * no other lock is taken.
 */

static void user_markets_free(void *val)
{
    user_markets *markets = val;
    free(markets->list);
    free(markets);
}

int init_order(void)
{
    dict_types type = { u64_hash, ptr_compare, NULL, NULL, NULL, user_markets_free };
    dict_user_markets = dict_mt_create(&type, 1 << 16);
    if (dict_user_markets == NULL)
        return -1;
    return 0;
}

/* the entry of a user, write locked; made if it is not there. NULL if
 * memory ran out */
static dict_mt_entry *user_markets_lock(uint32_t user_id)
{
    void *key = (void *)(uintptr_t)user_id;
    dict_mt_entry *entry = dict_mt_get_wlock(dict_user_markets, key);
    if (entry)
        return entry;

    /* made outside the lock: another thread may add the user first */
    user_markets *markets = calloc(1, sizeof(user_markets));
    if (markets == NULL)
        return NULL;
    bool exist;
    entry = dict_mt_add_wlock(dict_user_markets, key, markets, &exist);
    if (entry == NULL || exist)
        free(markets);
    return entry;
}

/* the first order of the user in the market. -1 if memory ran out */
static int user_markets_add(market_t *market, uint32_t user_id)
{
    dict_mt_entry *entry = user_markets_lock(user_id);
    if (entry == NULL)
        return -1;
    user_markets *markets = entry->val;
    if (markets->count == markets->cap) {
        size_t cap = markets->cap ? markets->cap * 2 : 4;
        market_t **list = realloc(markets->list, cap * sizeof(market_t *));
        if (list == NULL) {
            dict_mt_restore(dict_user_markets, entry);
            return -1;
        }
        markets->list = list;
        markets->cap = cap;
    }

    /* kept sorted by id: a reader takes the locks of the markets in that order */
    size_t pos = markets->count;
    while (pos > 0 && markets->list[pos - 1]->id > market->id) {
        markets->list[pos] = markets->list[pos - 1];
        pos--;
    }
    markets->list[pos] = market;
    markets->count++;
    dict_mt_restore(dict_user_markets, entry);
    return 0;
}

/* the last order of the user in the market is gone */
static void user_markets_remove(market_t *market, uint32_t user_id)
{
    dict_mt_entry *entry = dict_mt_get_wlock(dict_user_markets, (void *)(uintptr_t)user_id);
    if (entry == NULL)
        return;
    user_markets *markets = entry->val;
    size_t pos = 0;
    while (pos < markets->count && markets->list[pos] != market)
        pos++;
    if (pos < markets->count) {
        memmove(&markets->list[pos], &markets->list[pos + 1], (markets->count - pos - 1) * sizeof(market_t *));
        markets->count--;
    }
    if (markets->count == 0) {
        free(markets->list);
        markets->list = NULL;
        markets->cap = 0;
    }
    dict_mt_restore(dict_user_markets, entry);
}

/* the markets of the user, copied into *copy (malloc'ed), *count of them;
 * *copy NULL if it has none. -1 if memory ran out */
static int user_markets_copy(uint32_t user_id, market_t ***copy, size_t *count)
{
    *copy = NULL;
    *count = 0;
    dict_mt_entry *entry = dict_mt_get_rlock(dict_user_markets, (void *)(uintptr_t)user_id);
    if (entry == NULL)
        return 0;
    const user_markets *markets = entry->val;
    int ret = 0;
    if (markets->count > 0) {
        *copy = malloc(markets->count * sizeof(market_t *));
        if (*copy) {
            memcpy(*copy, markets->list, markets->count * sizeof(market_t *));
            *count = markets->count;
        } else {
            ret = -1;
        }
    }
    dict_mt_restore(dict_user_markets, entry);
    return ret;
}

int order_init_market(market_t *market)
{
    skiplist_type ask = { NULL, NULL, ask_compare };
    skiplist_type bid = { NULL, NULL, bid_compare };
    dict_types orders = { u64_hash, ptr_compare, NULL, NULL, NULL, NULL };
    dict_types users = { u64_hash, ptr_compare, NULL, NULL, NULL, list_free };
    market->asks = skiplist_create(&ask);
    if (market->asks == NULL)
        return -1;
    market->bids = skiplist_create(&bid);
    if (market->bids == NULL)
        return -1;
    market->orders = dict_create(&orders, 1024);
    if (market->orders == NULL)
        return -1;
    market->user_orders = dict_create(&users, 1024);
    if (market->user_orders == NULL)
        return -1;
    market->finished = dict_create(&orders, 1024);
    if (market->finished == NULL)
        return -1;
    memset(&market->finished_queue, 0, sizeof(finished_queue));
    return 0;
}

/* the book changed: its depth is to be made again (me_depth.h) */
static void book_changed(market_t *m)
{
    __atomic_add_fetch(&m->book_version, 1, __ATOMIC_RELEASE);
}

/* the list of the orders of a user in the market, if it is empty: away, and
 * the market from the markets of the user */
static void drop_empty_list(market_t *market, void *uid, dict_entry *entry)
{
    if (list_len((list_t *)entry->val) > 0)
        return;
    dict_delete(market->user_orders, uid);
    user_markets_remove(market, (uint32_t)(uintptr_t)uid);
}

/*
 * The order into the orders of its user, newest first. A new order is the
 * newest: one market is worked on by one writer, which gives ids in
 * order, so it goes at the head. A restore gives them oldest first too
 * (order_walk, and the binlog in its order); one that is not newer than
 * the head is put in its place all the same.
 */
static list_node *user_list_add(list_t *list, order_t *order)
{
    list_node *head = list_head(list);
    if (head == NULL || ((order_t *)head->value)->id < order->id)
        return list_add_head(list, order);
    list_node *node = head;
    while (node->next && ((order_t *)node->next->value)->id > order->id)
        node = node->next;
    return list_insert(list, node, order, 0);      /* after node */
}

static int book_insert(market_t *market, order_t *order)
{
    skiplist_t *side = order->side == MARKET_ORDER_SIDE_ASK ? market->asks : market->bids;
    void *uid = (void *)(uintptr_t)order->user_id;
    dict_entry *entry = dict_find(market->user_orders, uid);
    if (entry == NULL) {
        list_t *list = list_create(NULL);
        if (list == NULL)
            return -1;
        entry = dict_add(market->user_orders, uid, list);
        if (entry == NULL) {
            list_release(list);
            return -1;
        }
        /* the first order of the user here */
        if (user_markets_add(market, order->user_id) < 0) {
            dict_delete(market->user_orders, uid);
            return -1;
        }
    }
    order->book_node = skiplist_insert(side, order);
    if (order->book_node == NULL) {
        drop_empty_list(market, uid, entry);
        return -1;
    }
    if (dict_add(market->orders, (void *)(uintptr_t)order->id, order) == NULL) {
        skiplist_delete(side, order->book_node);
        order->book_node = NULL;
        drop_empty_list(market, uid, entry);
        return -1;
    }
    order->user_node = user_list_add(entry->val, order);
    if (order->user_node == NULL) {
        skiplist_delete(side, order->book_node);
        order->book_node = NULL;
        dict_delete(market->orders, (void *)(uintptr_t)order->id);
        drop_empty_list(market, uid, entry);
        return -1;
    }
    book_changed(market);
    return 0;
}

/* the order out of the book, by its nodes: no search of the skip lists */
static void book_remove(market_t *market, order_t *order)
{
    book_changed(market);
    skiplist_t *side = order->side == MARKET_ORDER_SIDE_ASK ? market->asks : market->bids;
    skiplist_delete(side, order->book_node);
    order->book_node = NULL;
    dict_delete(market->orders, (void *)(uintptr_t)order->id);
    void *uid = (void *)(uintptr_t)order->user_id;
    dict_entry *entry = dict_find(market->user_orders, uid);
    if (entry) {
        list_del(entry->val, order->user_node);
        order->user_node = NULL;
        drop_empty_list(market, uid, entry);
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
static void unfreeze_left(order_t *order)
{
    if (dec_is_zero(order->frozen))
        return;
    market_t *m = order->market;
    const asset_t *asset = order->side == MARKET_ORDER_SIDE_ASK ? m->stock : m->money;
    balance_user u;
    if (balance_lock_write(&u, order->user_id) < 0) {
        log_fatal("out of memory: frozen %s %s of order %"PRIu64" not given back",
                dec_str(order->frozen, false), asset->name, order->id);
        return;
    }
    int ret = balance_unfreeze(&u, asset, order->frozen);
    if (ret != 0)
        log_fatal("bug: unfreeze of user %u, %s %s failed: %d", order->user_id, asset->name, dec_str(order->frozen, false), ret);
    balance_unlock(&u);
    dec_make(&order->frozen, 0, asset->prec);
}

/*
 * The orders that finished lately: kept by the market, under its lock, for
 * order.pending_detail, until the history has them. Oldest first in the
 * ring of the market, by id in its dict; the oldest go when they are older
 * than finished_keep_seconds, or to make room past finished_keep_max.
 */

/* the oldest one out, and freed */
static void finished_drop_oldest(market_t *m)
{
    finished_queue *q = &m->finished_queue;
    order_t *order = q->slots[q->head].order;
    dict_delete(m->finished, (void *)(uintptr_t)order->id);
    free(order);
    q->head = (q->head + 1) % q->cap;
    q->count--;
}

/* room for one more slot: twice the slots, up to finished_keep_max; -1 if
 * memory ran out */
static int finished_grow(finished_queue *q)
{
    if (q->count < q->cap)
        return 0;
    size_t cap = q->cap ? q->cap * 2 : 1024;
    if (cap > (size_t)settings.finished_keep_max)
        cap = (size_t)settings.finished_keep_max;
    finished_slot *slots = malloc(cap * sizeof(finished_slot));
    if (slots == NULL)
        return -1;
    /* in order from 0: the ring unrolled */
    for (size_t i = 0; i < q->count; i++)
        slots[i] = q->slots[(q->head + i) % q->cap];
    free(q->slots);
    q->slots = slots;
    q->cap = cap;
    q->head = 0;
    return 0;
}

/* keep a finished order (it is the market's now), or free it if none are
 * kept or memory ran out */
static void finished_keep(market_t *m, order_t *order)
{
    if (settings.finished_keep_max == 0) {
        free(order);
        return;
    }
    finished_queue *q = &m->finished_queue;
    double now = nw_loop_now();
    while (q->count > 0 && q->slots[q->head].time < now - settings.finished_keep_seconds)
        finished_drop_oldest(m);
    while (q->count >= (size_t)settings.finished_keep_max)
        finished_drop_oldest(m);
    if (finished_grow(q) < 0) {
        free(order);
        return;
    }
    if (dict_add(m->finished, (void *)(uintptr_t)order->id, order) == NULL) {
        free(order);
        return;
    }
    /* out of the book: its nodes there are gone */
    order->book_node = NULL;
    order->user_node = NULL;
    size_t tail = (q->head + q->count) % q->cap;
    q->slots[tail].order = order;
    q->slots[tail].time = now;
    q->count++;
}

/* an order that is done: out of the book (if it is there), frozen back,
 * to the output if it was filled at all, into *result as it ends (if result
 * is not NULL: the taker or the order cancelled, not a maker). Then kept a
 * while with the finished orders of the market */
static void finish_order(market_t *m, order_t *order, bool in_book, order_t *result)
{
    if (in_book) {
        book_remove(m, order);
        binlog_order_del(m, order->id);
    }
    unfreeze_left(order);
    if (!dec_is_zero(order->filled_stock))
        message_order(order);
    if (result)
        *result = *order;
    finished_keep(m, order);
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
static int trade_init(trade_info *trade, market_t *market, order_t *taker, order_t *maker, dec_t want, double now)
{
    trade->market = market;
    trade->time = now;
    trade->taker_side = taker->side;
    if (taker->side == MARKET_ORDER_SIDE_ASK) {
        trade->ask = taker;
        trade->bid = maker;
    } else {
        trade->ask = maker;
        trade->bid = taker;
    }
    trade->price = maker->price;
    if (dec_cmp(want, maker->left) < 0)
        trade->amount = want;
    else
        trade->amount = maker->left;

    /* its value, truncated to the money: the same for both sides */
    if (dec_mul(&trade->money, trade->price, trade->amount, market->money->prec, DEC_ROUND_DOWN) < 0) {
        log_fatal("bug: overflow in a trade of %s: %s x %s", market->name,
                dec_str(trade->price, false), dec_str(trade->amount, false));
        return -1;
    }
    if (dec_rescale(&trade->stock, trade->amount, market->stock->prec, DEC_ROUND_DOWN) < 0) {
        log_fatal("bug: overflow in a trade of %s: amount %s", market->name, dec_str(trade->amount, false));
        return -1;
    }
    /* what the taker adds up stays within ME_MAX_COEF: trading at the
     * prices of others, an ask may take in more money than it asked for,
     * and a market bid more stock. A maker trades at its own price, within
     * what it was checked for */
    if (beyond_max(taker->filled_money, trade->money) || beyond_max(taker->filled_stock, trade->amount)) {
        log_warn("order %"PRIu64" of %s stops: what it filled reaches the most an order may add up",
                taker->id, market->name);
        return -1;
    }
    trade->id = __atomic_add_fetch(&trade_id_last, 1, __ATOMIC_RELAXED);
    return 0;
}

/*
 * A change of a balance of the user of an order in a trade, and its line in
 * the output. amount is positive: SETTLE_SUB and SETTLE_SUB_FROZEN take it
 * away. An amount of 0 (a trade or a fee truncated) changes nothing.
 */
static void settle(balance_user *user, const trade_info *trade, const order_t *order, settle_op op,
        const asset_t *asset, dec_t amount, const char *business)
{
    if (dec_is_zero(amount))
        return;
    int ret = 0;
    dec_t change = amount;
    switch (op) {
    case SETTLE_ADD:
        ret = balance_add(user, asset, amount);
        break;
    case SETTLE_SUB:
        ret = balance_sub(user, asset, amount);
        change = neg(amount);
        break;
    case SETTLE_SUB_FROZEN:
        ret = balance_sub_frozen(user, asset, amount);
        change = neg(amount);
        break;
    }
    if (ret != 0) {
        log_fatal("bug: %s of user %u, %s %s failed: %d", business, order->user_id, asset->name, dec_str(amount, false), ret);
        return;
    }
    balance_t after;
    balance_get(user, asset, &after);
    balance_line line;
    line.time = trade->time;
    line.user_id = order->user_id;
    line.asset = asset;
    line.business = business;
    line.business_id = trade->id;
    line.change = change;
    line.balance = balance_total(&after);
    line.detail = NULL;
    line.market = trade->market;
    line.order_id = order->id;
    message_balance(&line);
}

/* the seller: gives the stock it froze, gets the money, pays its fee in
 * money (what it gets) */
static void settle_seller(trade_info *trade, dec_t rate)
{
    order_t *ask = trade->ask;
    const asset_t *stock = trade->market->stock;
    const asset_t *money = trade->market->money;
    dec_mul(&trade->ask_fee, trade->money, rate, money->prec, DEC_ROUND_DOWN);

    balance_user u;
    if (balance_lock_write(&u, ask->user_id) < 0) {
        log_fatal("out of memory: trade %"PRIu64" not settled for user %u", trade->id, ask->user_id);
        return;
    }
    settle(&u, trade, ask, SETTLE_SUB_FROZEN, stock, trade->stock, "trade");
    settle(&u, trade, ask, SETTLE_ADD, money, trade->money, "trade");
    settle(&u, trade, ask, SETTLE_SUB, money, trade->ask_fee, "fee");
    balance_unlock(&u);
}

/* the buyer: pays the money it froze, gets the stock; its fee in money if
 * its available money covers it, else in the stock it gets */
static void settle_buyer(trade_info *trade, dec_t rate)
{
    order_t *bid = trade->bid;
    const asset_t *stock = trade->market->stock;
    const asset_t *money = trade->market->money;
    trade->bid_fee_asset = money;
    dec_mul(&trade->bid_fee, trade->money, rate, money->prec, DEC_ROUND_DOWN);

    balance_user user;
    if (balance_lock_write(&user, bid->user_id) < 0) {
        log_fatal("out of memory: trade %"PRIu64" not settled for user %u", trade->id, bid->user_id);
        return;
    }
    settle(&user, trade, bid, SETTLE_SUB_FROZEN, money, trade->money, "trade");
    settle(&user, trade, bid, SETTLE_ADD, stock, trade->stock, "trade");

    balance_t now;
    balance_get(&user, money, &now);
    if (dec_cmp(now.available, trade->bid_fee) < 0) {
        trade->bid_fee_asset = stock;
        dec_mul(&trade->bid_fee, trade->stock, rate, stock->prec, DEC_ROUND_DOWN);
    }
    settle(&user, trade, bid, SETTLE_SUB, trade->bid_fee_asset, trade->bid_fee, "fee");
    balance_unlock(&user);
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
static void update_orders(const trade_info *trade)
{
    order_t *ask = trade->ask;
    order_t *bid = trade->bid;
    dec_sub(&ask->left, ask->left, trade->amount);
    if (bid->type == MARKET_ORDER_TYPE_MARKET)
        dec_sub(&bid->left, bid->left, trade->money);
    else
        dec_sub(&bid->left, bid->left, trade->amount);
    dec_sub(&ask->frozen, ask->frozen, trade->stock);
    dec_sub(&bid->frozen, bid->frozen, trade->money);
    dec_add(&ask->filled_stock, ask->filled_stock, trade->amount);
    dec_add(&bid->filled_stock, bid->filled_stock, trade->amount);
    dec_add(&ask->filled_money, ask->filled_money, trade->money);
    dec_add(&bid->filled_money, bid->filled_money, trade->money);
    dec_add(&ask->money_fee, ask->money_fee, trade->ask_fee);
    if (trade->bid_fee_asset == trade->market->money)
        dec_add(&bid->money_fee, bid->money_fee, trade->bid_fee);
    else
        dec_add(&bid->stock_fee, bid->stock_fee, trade->bid_fee);
    ask->update_time = trade->time;
    bid->update_time = trade->time;
    trade->market->last = trade->price;
}

/*
 * One trade between the taker and the order at the top of the other side,
 * at the price of that one, of want of the stock at most: both users
 * settled, the fees to the system user, both orders updated, the trade to
 * the output. -1 if it can't be made (its value overflows, or the taker
 * would add up more than ME_MAX_COEF): nothing is changed then.
 */
static int execute_trade(market_t *market, order_t *taker, order_t *maker, dec_t want, double now)
{
    trade_info trade;
    if (trade_init(&trade, market, taker, maker, want, now) < 0)
        return -1;
    book_changed(market);        /* the maker, in the book, has less left */

    dec_t ask_rate = trade_fee_rate(trade.ask, taker);
    dec_t bid_rate = trade_fee_rate(trade.bid, taker);
    settle_seller(&trade, ask_rate);
    settle_buyer(&trade, bid_rate);
    collect_fees(&trade);
    update_orders(&trade);

    message_trade(now, trade.id, market, trade.taker_side, trade.ask, trade.bid, trade.price, trade.amount, trade.money,
            trade.ask_fee, market->money, trade.bid_fee, trade.bid_fee_asset);
    log_trace("trade %"PRIu64": market %s, price %s, amount %s, ask order %"PRIu64" of user %u, bid order %"PRIu64
            " of user %u, taker %s", trade.id, market->name, dec_str(trade.price, false), dec_str(trade.amount, false),
            trade.ask->id, trade.ask->user_id, trade.bid->id, trade.bid->user_id,
            trade.taker_side == MARKET_ORDER_SIDE_ASK ? "ask" : "bid");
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
static order_t *new_order(market_t *market, uint32_t user_id, uint32_t type, uint32_t side, dec_t price, dec_t amount,
        dec_t frozen, const char *source, uint32_t option, double now)
{
    order_t *order = calloc(1, sizeof(order_t));
    if (order == NULL) {
        const asset_t *asset = side == MARKET_ORDER_SIDE_ASK ? market->stock : market->money;
        balance_user u;
        if (balance_lock_write(&u, user_id) == 0) {
            balance_unfreeze(&u, asset, frozen);
            balance_unlock(&u);
        }
        return NULL;
    }
    order->id = __atomic_add_fetch(&order_id_last, 1, __ATOMIC_RELAXED);
    order->market = market;
    order->user_id = user_id;
    order->type = type;
    order->side = side;
    order->option = option;
    order->create_time = now;
    order->update_time = now;
    order->price = price;
    order->amount = amount;
    order->left = amount;
    order->frozen = frozen;
    dec_make(&order->filled_stock, 0, market->amount_prec);
    dec_make(&order->filled_money, 0, market->money->prec);
    dec_make(&order->money_fee, 0, market->money->prec);
    dec_make(&order->stock_fee, 0, market->stock->prec);
    sstrncpy(order->source, source ? source : "", sizeof(order->source));
    return order;
}

int order_put_limit(market_t *market, uint32_t user_id, uint32_t side, dec_t amount, dec_t price,
        const char *source, uint32_t option, order_t *result)
{
    if (market->status != MARKET_STATUS_NORMAL)
        return ERR_MARKET_SUSPENDED;

    /* freeze: the stock to sell, or the money to pay, rounded up */
    const asset_t *asset = side == MARKET_ORDER_SIDE_ASK ? market->stock : market->money;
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
    double now = nw_loop_now();     /* the time of this turn of the loop: no clock read for each order */
    order_t *order = new_order(market, user_id, MARKET_ORDER_TYPE_LIMIT, side, price, amount, frozen, source, option, now);
    if (order == NULL)
        return ERR_INTERNAL;

    /* match against the other side, best price first, up to its price */
    skiplist_t *other = side == MARKET_ORDER_SIDE_ASK ? market->bids : market->asks;
    bool filled = false;
    bool stuck = false;
    while (!dec_is_zero(order->left)) {
        skiplist_node *node = skiplist_first(other);
        if (node == NULL)
            break;      /* the other side is empty */
        order_t *maker = node->value;
        if (past_price(side, maker->price, order->price))
            break;
        if (execute_trade(market, order, maker, order->left, now) < 0) {
            /* the trade can't be made: the taker stops here, and is done
             * with what it was filled so far, rather than meet the same
             * maker again for ever */
            stuck = true;
            break;
        }
        filled = true;
        maker_traded(market, maker);
    }
    if (filled)
        binlog_market(market);

    if (dec_is_zero(order->left) || stuck) {
        /* all done at once, or it can't go on: never in the book */
        finish_order(market, order, false, result);
        return 0;
    }
    if (book_insert(market, order) < 0) {
        log_fatal("out of memory: order %"PRIu64" can't be put in the book, it is cancelled", order->id);
        finish_order(market, order, false, result);
        return 0;
    }
    binlog_order(order);
    *result = *order;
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
static int worst_price(const market_t *market, uint32_t side, dec_t best, dec_t *worst)
{
    dec_t one = DEC_INIT(1, 0);
    dec_t factor;
    if (side == MARKET_ORDER_SIDE_ASK) {
        if (dec_sub(&factor, one, market->protect) < 0)
            return -1;
        return dec_mul(worst, best, factor, market->price_prec, DEC_ROUND_UP);
    }
    if (dec_add(&factor, one, market->protect) < 0)
        return -1;
    return dec_mul(worst, best, factor, market->price_prec, DEC_ROUND_DOWN);
}

int order_put_market(market_t *market, uint32_t user_id, uint32_t side, dec_t amount,
        const char *source, uint32_t option, order_t *result)
{
    if (market->status != MARKET_STATUS_NORMAL)
        return ERR_MARKET_SUSPENDED;
    skiplist_t *other = side == MARKET_ORDER_SIDE_ASK ? market->bids : market->asks;
    skiplist_node *top = skiplist_first(other);
    if (top == NULL)
        return ERR_NO_LIQUIDITY;
    /* the worst price it takes, from the best of the other side now */
    dec_t worst;
    if (worst_price(market, side, ((const order_t *)top->value)->price, &worst) < 0)
        return ERR_INVALID_ARGUMENT;

    /* freeze: the stock to sell, or all the money to spend */
    const asset_t *asset = side == MARKET_ORDER_SIDE_ASK ? market->stock : market->money;
    dec_t frozen;
    if (dec_rescale(&frozen, amount, asset->prec, DEC_ROUND_DOWN) < 0)
        return ERR_INVALID_ARGUMENT;
    int ret = freeze_for_order(user_id, asset, frozen);
    if (ret != 0)
        return ret;
    /* its price is the worst it takes, for whoever reads the order */
    double now = nw_loop_now();     /* the time of this turn of the loop: no clock read for each order */
    order_t *order = new_order(market, user_id, MARKET_ORDER_TYPE_MARKET, side, worst, amount, frozen, source, option, now);
    if (order == NULL)
        return ERR_INTERNAL;

    /* take the other side, best price first, as far as it goes and the
     * worst price allows */
    bool filled = false;
    while (!dec_is_zero(order->left)) {
        skiplist_node *node = skiplist_first(other);
        if (node == NULL)
            break;      /* the other side is used up */
        order_t *maker = node->value;
        if (past_price(side, maker->price, worst))
            break;
        dec_t want;
        if (market_want(market, order, maker, &want) < 0)
            break;
        if (dec_is_zero(want))
            break;      /* a bid whose money left pays for no unit at this price */
        if (execute_trade(market, order, maker, want, now) < 0)
            break;      /* the trade can't be made: done with what it has */
        filled = true;
        maker_traded(market, maker);
    }
    if (filled)
        binlog_market(market);

    /* never in the book: what it did not take is given back */
    finish_order(market, order, false, result);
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
    o->update_time = nw_loop_now();
    finish_order(m, o, true, result);
    return 0;
}

const order_t *order_get(market_t *m, uint64_t order_id)
{
    dict_entry *e = dict_find(m->orders, (void *)(uintptr_t)order_id);
    return e ? e->val : NULL;
}

const order_t *order_get_finished(market_t *m, uint64_t order_id)
{
    dict_entry *e = dict_find(m->finished, (void *)(uintptr_t)order_id);
    return e ? e->val : NULL;
}

size_t order_book(market_t *m, uint32_t side, const order_t *start, size_t limit, order_t *out, size_t *total)
{
    skiplist_t *book = m->bids;
    if (side == MARKET_ORDER_SIDE_ASK)
        book = m->asks;
    *total = skiplist_len(book);

    skiplist_node *node = skiplist_first(book);
    if (start != NULL)
        node = skiplist_find_ge(book, start);
    skiplist_iter iter;
    skiplist_iter_from(&iter, node);
    size_t count = 0;
    while (count < limit) {
        node = skiplist_next(&iter);
        if (node == NULL)
            break;
        const order_t *order = node->value;
        if (start != NULL && order->id == start->id)
            continue;       /* the last of the page before */
        out[count] = *order;
        count++;
    }
    return count;
}

size_t order_pending(market_t *m, uint32_t user_id, size_t offset, size_t limit, order_t *out, size_t *total)
{
    dict_entry *e = dict_find(m->user_orders, (void *)(uintptr_t)user_id);
    *total = e ? list_len((list_t *)e->val) : 0;
    if (e == NULL)
        return 0;
    list_iter iter;
    size_t i = 0, n = 0;
    list_iter_init(&iter, e->val, LIST_START_HEAD);
    while (n < limit) {
        list_node *node = list_next(&iter);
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

/* the cursor whose next order is the newest of all, or -1 when all are done */
static int newest_cursor(const pending_cursor *cursors, size_t count)
{
    int newest = -1;
    for (size_t i = 0; i < count; i++) {
        if (cursors[i].head == NULL)
            continue;
        if (newest < 0 || cursors[i].head->id > cursors[newest].head->id)
            newest = (int)i;
    }
    return newest;
}

static void cursor_set(pending_cursor *cursor, list_node *node)
{
    cursor->next = node;
    if (node)
        cursor->head = node->value;
    else
        cursor->head = NULL;
}

static void cursor_advance(pending_cursor *cursor)
{
    cursor_set(cursor, cursor->next->next);
}

int order_pending_all(uint32_t user_id, size_t offset, size_t limit, order_t *out, size_t *count, size_t *total)
{
    *count = 0;
    *total = 0;
    market_t **markets;
    size_t nmarkets;
    if (user_markets_copy(user_id, &markets, &nmarkets) < 0)
        return -1;
    if (nmarkets == 0)
        return 0;
    pending_cursor *cursors = calloc(nmarkets, sizeof(pending_cursor));
    if (cursors == NULL) {
        free(markets);
        return -1;
    }

    /* by market id: two readers that both wait for a market can't hold
     * each other's, and a writer holds one market at a time */
    for (size_t i = 0; i < nmarkets; i++)
        market_lock_read(markets[i]);
    for (size_t i = 0; i < nmarkets; i++) {
        /* gone since the copy: it has no orders of the user now */
        dict_entry *entry = dict_find(markets[i]->user_orders, (void *)(uintptr_t)user_id);
        if (entry == NULL)
            continue;
        *total += list_len((list_t *)entry->val);
        cursor_set(&cursors[i], list_head((list_t *)entry->val));
    }

    /* merged newest first: order ids are given in the order orders come */
    size_t skipped = 0;
    while (*count < limit) {
        int newest = newest_cursor(cursors, nmarkets);
        if (newest < 0)
            break;
        const order_t *order = cursors[newest].head;
        cursor_advance(&cursors[newest]);
        if (skipped < offset) {
            skipped++;
            continue;
        }
        out[*count] = *order;
        (*count)++;
    }

    for (size_t i = nmarkets; i > 0; i--)
        market_unlock(markets[i - 1]);
    free(cursors);
    free(markets);
    return 0;
}

int order_restore(const order_t *order)
{
    market_t *market = order->market;
    dict_entry *e = dict_find(market->orders, (void *)(uintptr_t)order->id);
    if (e) {
        /* changed by a trade: the place in the book (price, id) is the same */
        order_t *stored = e->val;
        stored->left = order->left;
        stored->frozen = order->frozen;
        stored->filled_stock = order->filled_stock;
        stored->filled_money = order->filled_money;
        stored->money_fee = order->money_fee;
        stored->stock_fee = order->stock_fee;
        stored->update_time = order->update_time;
    } else {
        order_t *stored = malloc(sizeof(order_t));
        if (stored == NULL)
            return -1;
        *stored = *order;
        if (book_insert(market, stored) < 0) {
            free(stored);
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

static int order_ptr_cmp(const void *a, const void *b)
{
    return order_id_cmp(*(const order_t * const *)a, *(const order_t * const *)b);
}

int order_walk(void (*fn)(const order_t *order, void *arg), void *arg)
{
    for (size_t i = 0; i < market_count(); i++) {
        market_t *market = market_at(i);
        size_t count = dict_size(market->orders);
        if (count == 0)
            continue;
        const order_t **sorted = malloc(count * sizeof(order_t *));
        if (sorted == NULL)
            return -1;
        size_t n = 0;
        dict_iterator iter;
        dict_entry *e;
        dict_iter_init(&iter, market->orders);
        while ((e = dict_next(&iter)) != NULL) {
            sorted[n] = e->val;
            n++;
        }
        qsort(sorted, n, sizeof(order_t *), order_ptr_cmp);
        for (size_t k = 0; k < n; k++)
            fn(sorted[k], arg);
        free(sorted);
    }
    return 0;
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
