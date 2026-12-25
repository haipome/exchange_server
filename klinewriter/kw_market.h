/*
 * The markets: what the trades make of each, its bars, its ticker and its
 * last trades, and which of it Redis does not have yet.
 */

# ifndef _KW_MARKET_H_
# define _KW_MARKET_H_

# include <stdbool.h>
# include <stdint.h>

# include "ut_kline.h"

/* ids of markets are small, and are an index here */
# define MARKET_ID_MAX      1000000

typedef struct trade_t {
    uint64_t    id;
    double      time;
    uint32_t    side;               /* of the taker: MARKET_ORDER_SIDE_ASK or _BID */
    dec_t       price;
    dec_t       amount;
    dec_t       money;
} trade_t;

/* bars, one after the other in time */
typedef struct bar_list {
    kline_bar  *bars;
    uint32_t    count;
    uint32_t    room;
} bar_list;

/* the bars of a stored interval */
typedef struct bar_series {
    kline_bar   current;            /* the last one; start 0 if there is none yet */
    bool        changed;            /* it is not in Redis as it is here */
    bar_list    closed;             /* those before it that are not */
} bar_series;

typedef struct market_t {
    uint32_t    id;
    uint64_t    last_id;            /* the last trade that is counted */
    uint64_t    stored_id;          /* last_id as Redis has it, once the write under way is done */
    bar_series  series[KLINE_STORED_COUNT];
    /* the 1m bars of the last 24 hours, and one before them: the ticker */
    bar_list    day;
    /* the trades that Redis does not have, the last KLINE_TRADES_MAX of them:
     * trade_count of them came, trade i is at i % KLINE_TRADES_MAX */
    trade_t     trades[KLINE_TRADES_MAX];
    uint64_t    trade_count;
} market_t;

/* the market of that id, made if it is not there. NULL without memory, or
 * for an id past MARKET_ID_MAX */
market_t *market_get(uint32_t id);

/* the market after this one, the first after NULL; NULL after the last */
market_t *market_next(const market_t *market);

/* count a trade, if it is not counted yet. -1 without memory */
int market_add_trade(market_t *market, const trade_t *trade);

/* a bar that Redis has, at the start: the last one of an interval, and the 1m
 * bars of the day, from the oldest on */
void market_load_current(market_t *market, kline_stored stored, const kline_bar *bar);
int market_load_day(market_t *market, const kline_bar *bar);

/* does it have anything that Redis does not */
bool market_changed(const market_t *market);
/* all of it is on its way to Redis */
void market_clear_changed(market_t *market);

/* closed bars, of all markets, that Redis does not have */
uint32_t market_waiting_bars(void);

/* the ticker at a time, as JSON. A market with no bar at all has none: false */
bool market_put_ticker(market_t *market, double now, json_writer *json);

void fini_market(void);

# endif
