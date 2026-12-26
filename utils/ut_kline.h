/*
 * K-lines: a bar, and where the bars are in Redis. For the writer and the
 * reader (klinewriter, klinereader), see doc/kline_design.md.
 */

# ifndef _UT_KLINE_H_
# define _UT_KLINE_H_

# include <stddef.h>
# include <stdint.h>

# include "ut_dec.h"
# include "ut_json.h"

/*
 * What a market has in Redis:
 *
 *     k:{<market id>}:last_id      the id of the last trade that is counted in the rest
 *     k:{<market id>}:1m ...       a sorted set for each stored interval: a bar, scored by its start
 *     k:{<market id>}:trades       a list: the last trades, the newest first
 *
 * and for all markets together:
 *
 *     k:tickers                    a hash: market id -> its ticker
 */
# define KLINE_TICKERS_KEY  "k:tickers"
# define KLINE_KEY_SIZE     40

/* the trades of a market that are kept */
# define KLINE_TRADES_MAX   100

/* the intervals that are stored: the others are merged from them */
typedef enum kline_stored {
    KLINE_1M,
    KLINE_15M,
    KLINE_1H,
    KLINE_1D,
    KLINE_1S,                       /* the last, as it is an option: kline_1s in the configs */
    KLINE_STORED_COUNT,
} kline_stored;

typedef struct kline_interval {
    const char *name;               /* in the key */
    int64_t     seconds;
    int64_t     keep;               /* seconds back from the newest bar that are kept, 0 for ever */
} kline_interval;

extern const kline_interval kline_intervals[KLINE_STORED_COUNT];

/* as text, in Redis and in the replies:
 * [start, "open", "high", "low", "close", "volume", "value", count] */
typedef struct kline_bar {
    int64_t     start;              /* seconds since the epoch */
    uint64_t    count;              /* of trades */
    dec_t       open;
    dec_t       high;
    dec_t       low;
    dec_t       close;
    dec128_t    volume;             /* the sum of the amounts of the trades, in stock */
    dec128_t    value;              /* of their values, in money */
} kline_bar;

/* the key of a market: name is "last_id", "trades", or that of an interval */
void kline_key(char *buf, size_t size, uint32_t market_id, const char *name);

/* add what came later in the time of the bar: another bar, which may be of
 * one trade. -1 if a sum does not fit */
int kline_bar_add(kline_bar *bar, const kline_bar *later);

/* a bar of no trades: the price stays where it was */
void kline_bar_empty(kline_bar *bar, int64_t start, dec_t price);

void kline_bar_put(json_writer *json, const kline_bar *bar);

/* -1 if the text is not a bar */
int kline_bar_parse(kline_bar *bar, const char *text, size_t len);

# endif
