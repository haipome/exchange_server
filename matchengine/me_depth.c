/*
 * The depth of a market, see me_depth.h.
 */

# include <stdlib.h>
# include <string.h>
# include <time.h>

# include "me_depth.h"
# include "me_config.h"
# include "ut_misc.h"
# include "ut_log.h"

static double monotonic(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* the snapshot there, with a reference */
static depth_snap *current(market_t *m)
{
    pthread_spin_lock(&m->depth_lock);
    depth_snap *s = m->depth;
    if (s)
        __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);
    pthread_spin_unlock(&m->depth_lock);
    return s;
}

void depth_put(depth_snap *s)
{
    if (s && __atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL) == 0)
        free(s);
}

/* the levels of both sides, under the read lock, into a snapshot of their
 * size, with one reference for the caller */
static depth_snap *make(market_t *m)
{
    static __thread depth_level *buf;
    static __thread size_t cap;
    size_t max = (size_t)settings.depth_max_orders;
    if (cap < 2 * max) {
        depth_level *more = realloc(buf, 2 * max * sizeof(depth_level));
        if (more == NULL)
            return NULL;
        buf = more;
        cap = 2 * max;
    }

    market_lock_read(m);
    uint64_t version = __atomic_load_n(&m->book_version, __ATOMIC_ACQUIRE);
    size_t na = match_depth(m, MARKET_ORDER_SIDE_ASK, buf, max);
    size_t nb = match_depth(m, MARKET_ORDER_SIDE_BID, buf + na, max);
    market_unlock(m);

    depth_snap *s = malloc(sizeof(depth_snap) + (na + nb) * sizeof(depth_level));
    if (s == NULL)
        return NULL;
    s->version = version;
    s->time = current_timestamp();
    s->made = monotonic();
    s->refs = 1;
    s->nasks = (uint32_t)na;
    s->nbids = (uint32_t)nb;
    memcpy(s->levels, buf, (na + nb) * sizeof(depth_level));
    return s;
}

/* put a new snapshot in place, unless one of a later book is there
 * already (another reader made one meanwhile) */
static void publish(market_t *m, depth_snap *s)
{
    __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);     /* the one of m->depth */
    pthread_spin_lock(&m->depth_lock);
    depth_snap *old = m->depth;
    if (old && old->version >= s->version) {
        pthread_spin_unlock(&m->depth_lock);
        __atomic_sub_fetch(&s->refs, 1, __ATOMIC_RELAXED);
        return;
    }
    m->depth = s;
    pthread_spin_unlock(&m->depth_lock);
    depth_put(old);
}

depth_snap *depth_get(market_t *m)
{
    depth_snap *s = current(m);
    if (s) {
        uint64_t version = __atomic_load_n(&m->book_version, __ATOMIC_ACQUIRE);
        if (s->version == version || monotonic() - s->made < settings.depth_refresh_ms / 1000.0)
            return s;
    }
    depth_snap *fresh = make(m);
    if (fresh == NULL)
        return s;           /* out of memory: the old one is better than none */
    depth_put(s);
    publish(m, fresh);
    return fresh;
}

size_t depth_merge(const depth_level *levels, size_t n, uint32_t side, dec_t interval,
        depth_level *out, size_t limit)
{
    bool merge = !dec_is_zero(interval);
    int64_t step = interval.coef;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        dec_t price = levels[i].price;
        if (merge) {
            /* the price and the interval are of the scale of the market */
            int64_t c = price.coef / step * step;
            if (side == MARKET_ORDER_SIDE_ASK && c < price.coef)
                c += step;
            price.coef = c;
        }
        if (k > 0 && dec_cmp(out[k - 1].price, price) == 0) {
            dec_add(&out[k - 1].amount, out[k - 1].amount, levels[i].amount);
            continue;
        }
        if (k == limit)
            break;
        out[k].price = price;
        out[k].amount = levels[i].amount;
        k++;
    }
    return k;
}
