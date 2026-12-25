/*
 * The markets: bars, tickers and last trades, from the trades.
 *
 * Trades of a market come in the order of their ids. One that comes again,
 * after a restart, has an id that is not greater than the last, and is passed
 * over: so it does not matter how far back the trades are read from.
 *
 * All of it runs on the main thread.
 */

# include <math.h>
# include <stdlib.h>
# include <string.h>

# include "kw_market.h"
# include "nw_loop.h"
# include "ut_misc.h"

# define DAY            86400
/* decimals of the change of a ticker */
# define CHANGE_SCALE   8

static market_t **markets;          /* by id, NULL where there is none */
static uint32_t   market_room;
static uint32_t   waiting_bars;

/*
 * Lists of bars.
 */

static int list_add(bar_list *list, const kline_bar *bar)
{
    if (list->count == list->room) {
        uint32_t room = list->room * 2;
        if (room == 0)
            room = 4;
        kline_bar *bars = realloc(list->bars, room * sizeof(kline_bar));
        if (bars == NULL)
            return -1;
        list->bars = bars;
        list->room = room;
    }
    list->bars[list->count] = *bar;
    list->count++;
    return 0;
}

static void list_drop_first(bar_list *list, uint32_t count)
{
    if (count == 0)
        return;
    memmove(list->bars, list->bars + count, (list->count - count) * sizeof(kline_bar));
    list->count -= count;
}

/*
 * The markets.
 */

static int grow_markets(uint32_t id)
{
    uint32_t room = id + 1024;
    market_t **list = realloc(markets, room * sizeof(market_t *));
    if (list == NULL)
        return -1;
    memset(list + market_room, 0, (room - market_room) * sizeof(market_t *));
    markets = list;
    market_room = room;
    return 0;
}

market_t *market_get(uint32_t id)
{
    if (id > MARKET_ID_MAX)
        return NULL;
    if (id >= market_room && grow_markets(id) < 0)
        return NULL;
    if (markets[id] == NULL) {
        market_t *market = calloc(1, sizeof(market_t));
        if (market == NULL)
            return NULL;
        market->id = id;
        markets[id] = market;
    }
    return markets[id];
}

market_t *market_next(const market_t *market)
{
    uint32_t id = 0;
    if (market != NULL)
        id = market->id + 1;
    while (id < market_room && markets[id] == NULL)
        id++;
    if (id >= market_room)
        return NULL;
    return markets[id];
}

void fini_market(void)
{
    for (uint32_t i = 0; i < market_room; i++) {
        market_t *market = markets[i];
        if (market == NULL)
            continue;
        for (int j = 0; j < KLINE_STORED_COUNT; j++)
            free(market->series[j].closed.bars);
        free(market->day.bars);
        free(market);
    }
    free(markets);
    markets = NULL;
    market_room = 0;
}

/*
 * The trades.
 */

static int series_add(bar_series *series, int64_t seconds, const kline_bar *trade)
{
    kline_bar *current = &series->current;
    int64_t start = trade->start / seconds * seconds;
    /* the clock of the engine can step back a little: a trade from before the
     * last bar goes into it, as the bars before it do not change any more */
    if (current->start != 0 && start <= current->start) {
        series->changed = true;
        return kline_bar_add(current, trade);
    }
    if (series->changed) {
        if (list_add(&series->closed, current) < 0)
            return -1;
        waiting_bars++;
    }
    *current = *trade;
    current->start = start;
    series->changed = true;
    return 0;
}

static int64_t day_start(double now)
{
    return (int64_t)now / 60 * 60 - DAY;
}

/* the last 1m bar has changed, or is new. Of the bars before the day only
 * the last is kept: its close is the price at the start of the day */
static int update_day(bar_list *day, const kline_bar *last)
{
    if (day->count > 0 && day->bars[day->count - 1].start == last->start) {
        day->bars[day->count - 1] = *last;
        return 0;
    }
    int64_t start = day_start(nw_loop_now());
    uint32_t old = 0;
    while (old + 1 < day->count && day->bars[old + 1].start < start)
        old++;
    /* not one by one: a move of all of them each minute would be waste */
    if (old >= 60)
        list_drop_first(day, old);
    return list_add(day, last);
}

int market_add_trade(market_t *market, const trade_t *trade)
{
    if (trade->id <= market->last_id)
        return 0;
    kline_bar bar;
    kline_bar_empty(&bar, (int64_t)trade->time, trade->price);
    bar.volume = dec128_from_dec(trade->amount);
    bar.value = dec128_from_dec(trade->money);
    bar.count = 1;
    for (int i = 0; i < KLINE_STORED_COUNT; i++) {
        if (series_add(&market->series[i], kline_intervals[i].seconds, &bar) < 0)
            return -1;
    }
    if (update_day(&market->day, &market->series[KLINE_1M].current) < 0)
        return -1;
    market->trades[market->trade_count % KLINE_TRADES_MAX] = *trade;
    market->trade_count++;
    market->last_id = trade->id;
    return 0;
}

void market_load_current(market_t *market, kline_stored stored, const kline_bar *bar)
{
    market->series[stored].current = *bar;
}

int market_load_day(market_t *market, const kline_bar *bar)
{
    return list_add(&market->day, bar);
}

bool market_changed(const market_t *market)
{
    return market->last_id != market->stored_id;
}

void market_clear_changed(market_t *market)
{
    for (int i = 0; i < KLINE_STORED_COUNT; i++) {
        bar_series *series = &market->series[i];
        waiting_bars -= series->closed.count;
        series->closed.count = 0;
        series->changed = false;
    }
    market->trade_count = 0;
    market->stored_id = market->last_id;
}

uint32_t market_waiting_bars(void)
{
    return waiting_bars;
}

/*
 * The ticker: the 1440 whole minutes before this one, and this one.
 */

/* last / open - 1 */
static dec_t price_change(dec_t open, dec_t last)
{
    dec_t change = DEC_INIT(0, CHANGE_SCALE);
    dec_t diff;
    if (dec_sub(&diff, last, open) < 0)
        return change;
    /* a price that rose more than an int64 can tell stays 0 */
    dec_div(&change, diff, open, CHANGE_SCALE, DEC_ROUND_HALF_UP);
    return change;
}

bool market_put_ticker(market_t *market, double now, json_writer *json)
{
    const bar_list *day = &market->day;
    if (day->count == 0)
        return false;
    int64_t start = day_start(now);
    uint32_t i = 0;
    while (i < day->count && day->bars[i].start < start)
        i++;

    dec_t last = day->bars[day->count - 1].close;
    /* the price at the start of the day: of the bar before it, or of the first
     * in it if the market is younger */
    dec_t open;
    if (i > 0)
        open = day->bars[i - 1].close;
    else
        open = day->bars[0].open;
    kline_bar sum;
    kline_bar_empty(&sum, start, last);
    if (i < day->count) {
        sum = day->bars[i];
        i++;
    }
    for (; i < day->count; i++)
        kline_bar_add(&sum, &day->bars[i]);

    json_begin_obj(json);
    json_add_uint(json, "market_id", market->id);
    json_add_str(json, "open", dec_str(open, false));
    json_add_str(json, "high", dec_str(sum.high, false));
    json_add_str(json, "low", dec_str(sum.low, false));
    json_add_str(json, "last", dec_str(last, false));
    json_add_str(json, "change", dec_str(price_change(open, last), false));
    json_add_str(json, "volume", dec128_str(sum.volume, false));
    json_add_str(json, "value", dec128_str(sum.value, false));
    json_add_uint(json, "count", sum.count);
    json_add_uint(json, "last_id", market->last_id);
    json_end_obj(json);
    return true;
}
