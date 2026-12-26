/*
 * The last 24 hours of a market, to the second.
 *
 * It moves on each second, for every market, so none of it is a look at all
 * the bars:
 *
 * - The sums have a bar added when it comes, and taken off when it leaves.
 *   They are integers: nothing is lost by that.
 * - The highest price can't be had back like that when it leaves. So there is
 *   a queue of the prices that are the highest, or will be once those before
 *   them have left: each is lower than the one before it. A new price removes
 *   those at the end that are not higher, as it stays longer than they do.
 *   The first is the highest of all. The lowest is found the same way.
 */

# include <stdlib.h>
# include <string.h>

# include "kw_window.h"
# include "ut_misc.h"

# define ROOM_MIN   16

/*
 * The queues: items first to end of an array. Those before first have left.
 */

/* room for one more at the end. When half of the array or more has left, the
 * rest is moved to its start; else it gets twice as big. So an item is moved
 * once or twice in its life */
static int make_room(void **items, size_t size, uint32_t *first, uint32_t *end, uint32_t *room)
{
    if (*end < *room)
        return 0;
    uint32_t count = *end - *first;
    if (*room > 0 && *first >= *room / 2) {
        memmove(*items, (char *)*items + *first * size, count * size);
        *first = 0;
        *end = count;
        return 0;
    }
    uint32_t more = *room * 2;
    if (more == 0)
        more = ROOM_MIN;
    void *bigger = realloc(*items, more * size);
    if (bigger == NULL)
        return -1;
    *items = bigger;
    *room = more;
    return 0;
}

/* sign: 1 for the highest prices, -1 for the lowest */
static int queue_add(price_queue *queue, int64_t start, dec_t price, int sign)
{
    while (queue->end > queue->first && dec_cmp(price, queue->items[queue->end - 1].price) * sign >= 0)
        queue->end--;
    /* one that leaves with this one, and is above it */
    if (queue->end > queue->first && queue->items[queue->end - 1].start == start)
        return 0;
    if (make_room((void **)&queue->items, sizeof(price_at), &queue->first, &queue->end, &queue->room) < 0)
        return -1;
    queue->items[queue->end].start = start;
    queue->items[queue->end].price = price;
    queue->end++;
    return 0;
}

static void queue_move(price_queue *queue, int64_t start)
{
    while (queue->first < queue->end && queue->items[queue->first].start < start)
        queue->first++;
}

/*
 * The window.
 */

static int add_bar(window_t *window, const kline_bar *bar)
{
    if (window->end > window->first && bar->start <= window->bars[window->end - 1].start)
        return kline_bar_add(&window->bars[window->end - 1], bar);
    if (make_room((void **)&window->bars, sizeof(kline_bar), &window->first, &window->end, &window->room) < 0)
        return -1;
    window->bars[window->end] = *bar;
    window->end++;
    return 0;
}

int window_add(window_t *window, const kline_bar *bar)
{
    ERR_RET_LN(add_bar(window, bar));
    ERR_RET_LN(dec128_add(&window->volume, window->volume, bar->volume));
    ERR_RET_LN(dec128_add(&window->value, window->value, bar->value));
    window->count += bar->count;
    int64_t start = window->bars[window->end - 1].start;
    ERR_RET_LN(queue_add(&window->highs, start, bar->high, 1));
    ERR_RET_LN(queue_add(&window->lows, start, bar->low, -1));
    return 0;
}

bool window_move(window_t *window, int64_t start)
{
    uint32_t first = window->first;
    while (window->first < window->end && window->bars[window->first].start < start) {
        const kline_bar *bar = &window->bars[window->first];
        /* what is left of a sum of theirs always fits */
        dec128_sub(&window->volume, window->volume, bar->volume);
        dec128_sub(&window->value, window->value, bar->value);
        window->count -= bar->count;
        window->has_before = true;
        window->before = bar->close;
        window->first++;
    }
    queue_move(&window->highs, start);
    queue_move(&window->lows, start);
    return window->first != first;
}

bool window_sum(const window_t *window, kline_bar *sum)
{
    if (window->first == window->end) {
        if (!window->has_before)
            return false;
        kline_bar_empty(sum, 0, window->before);
        return true;
    }
    const kline_bar *oldest = &window->bars[window->first];
    sum->start = oldest->start;
    if (window->has_before)
        sum->open = window->before;
    else
        sum->open = oldest->open;       /* the market is younger than the window */
    sum->high = window->highs.items[window->highs.first].price;
    sum->low = window->lows.items[window->lows.first].price;
    sum->close = window->bars[window->end - 1].close;
    sum->volume = window->volume;
    sum->value = window->value;
    sum->count = window->count;
    return true;
}

void window_clear(window_t *window)
{
    free(window->bars);
    free(window->highs.items);
    free(window->lows.items);
    memset(window, 0, sizeof(*window));
}
