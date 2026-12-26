/*
 * K-lines: a bar, and where the bars are in Redis, see ut_kline.h.
 */

# include <stdio.h>
# include <string.h>

# include "ut_kline.h"
# include "ut_misc.h"

# define DAY    86400

const kline_interval kline_intervals[KLINE_STORED_COUNT] = {
    /* a minute more than the 24 hours of the ticker, which are read back from
     * them from a whole minute on (kw_redis.c) */
    [KLINE_1S]  = { "1s",  1,    DAY + 60 },
    [KLINE_1M]  = { "1m",  60,   7 * DAY },
    [KLINE_15M] = { "15m", 900,  90 * DAY },
    [KLINE_1H]  = { "1h",  3600, 366 * DAY },
    [KLINE_1D]  = { "1d",  DAY,  0 },
};

void kline_key(char *buf, size_t size, uint32_t market_id, const char *name)
{
    snprintf(buf, size, "k:{%u}:%s", market_id, name);
}

int kline_bar_add(kline_bar *bar, const kline_bar *later)
{
    if (dec_cmp(later->high, bar->high) > 0)
        bar->high = later->high;
    if (dec_cmp(later->low, bar->low) < 0)
        bar->low = later->low;
    bar->close = later->close;
    ERR_RET_LN(dec128_add(&bar->volume, bar->volume, later->volume));
    ERR_RET_LN(dec128_add(&bar->value, bar->value, later->value));
    bar->count += later->count;
    return 0;
}

void kline_bar_empty(kline_bar *bar, int64_t start, dec_t price)
{
    memset(bar, 0, sizeof(*bar));
    bar->start = start;
    bar->open = price;
    bar->high = price;
    bar->low = price;
    bar->close = price;
}

void kline_bar_put(json_writer *json, const kline_bar *bar)
{
    json_begin_arr(json);
    json_put_int(json, bar->start);
    json_put_str(json, dec_str(bar->open, false));
    json_put_str(json, dec_str(bar->high, false));
    json_put_str(json, dec_str(bar->low, false));
    json_put_str(json, dec_str(bar->close, false));
    json_put_str(json, dec128_str(bar->volume, false));
    json_put_str(json, dec128_str(bar->value, false));
    json_put_uint(json, bar->count);
    json_end_arr(json);
}

static int get_dec(const json_val *arr, size_t i, dec_t *out)
{
    const char *text;
    ERR_RET_LN(json_arr_get_str(arr, i, &text));
    ERR_RET_LN(dec_from_str_auto(out, text));
    return 0;
}

static int get_dec128(const json_val *arr, size_t i, dec128_t *out)
{
    const char *text;
    ERR_RET_LN(json_arr_get_str(arr, i, &text));
    ERR_RET_LN(dec128_from_str_auto(out, text));
    return 0;
}

static int read_bar(kline_bar *bar, const json_val *arr)
{
    ERR_RET_LN(json_arr_get_int(arr, 0, &bar->start));
    ERR_RET_LN(get_dec(arr, 1, &bar->open));
    ERR_RET_LN(get_dec(arr, 2, &bar->high));
    ERR_RET_LN(get_dec(arr, 3, &bar->low));
    ERR_RET_LN(get_dec(arr, 4, &bar->close));
    ERR_RET_LN(get_dec128(arr, 5, &bar->volume));
    ERR_RET_LN(get_dec128(arr, 6, &bar->value));
    ERR_RET_LN(json_arr_get_uint(arr, 7, &bar->count));
    return 0;
}

int kline_bar_parse(kline_bar *bar, const char *text, size_t len)
{
    json_val *arr = json_parse(text, len, 0, NULL);
    int ret = -1;
    if (json_is_arr(arr))
        ret = read_bar(bar, arr);
    json_free(arr);
    return ret;
}
