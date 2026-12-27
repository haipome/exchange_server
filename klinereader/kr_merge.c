/*
 * The bars of a query, see kr_merge.h.
 */

# include "kr_merge.h"

void merge_set_range(bar_range *range, const interval_t *interval, int64_t end, uint32_t limit, int tz)
{
    range->interval = interval;
    range->last = interval_start(interval, end - 1, tz);
    range->first = interval_move(interval, range->last, 1 - (int)limit);
}

static int get_bar(const redisReply *list, size_t i, kline_bar *bar)
{
    const redisReply *text = list->element[i];
    if (text->type != REDIS_REPLY_STRING)
        return -1;
    return kline_bar_parse(bar, text->str, text->len);
}

int merge_put_bars(const bar_range *range, const redisReply *before, const redisReply *stored, int64_t kept_from,
        json_writer *json)
{
    /* the close of the bar before, for a gap; before the first trade of the
     * market there is none, and no bars either */
    bool has_price = false;
    dec_t price = DEC_INIT(0, 0);
    if (before->elements > 0) {
        kline_bar bar;
        if (get_bar(before, 0, &bar) < 0)
            return -1;
        price = bar.close;
        has_price = true;
    }

    size_t at = 0;                  /* the stored bar whose turn it is */
    kline_bar next;
    if (stored->elements > 0 && get_bar(stored, 0, &next) < 0)
        return -1;
    /* the first stored bar is the oldest there is, and there were others
     * before it, maybe of the same merged bar */
    bool cut = !has_price && stored->elements > 0 && next.start < kept_from;
    int64_t oldest = 0;
    if (cut)
        oldest = next.start;
    json_begin_arr(json);
    int64_t start = range->first;
    while (start <= range->last) {
        int64_t end = interval_move(range->interval, start, 1);
        kline_bar bar;
        bool has_trades = false;
        while (at < stored->elements && next.start < end) {
            if (!has_trades) {
                bar = next;
                bar.start = start;
                has_trades = true;
            } else if (kline_bar_add(&bar, &next) < 0) {
                return -1;
            }
            at++;
            if (at < stored->elements && get_bar(stored, at, &next) < 0)
                return -1;
        }
        if (!has_trades && has_price)
            kline_bar_empty(&bar, start, price);
        if (has_trades || has_price) {
            if (!(cut && start < oldest))
                kline_bar_put(json, &bar);
            price = bar.close;
            has_price = true;
        }
        start = end;
    }
    json_end_arr(json);
    return 0;
}
