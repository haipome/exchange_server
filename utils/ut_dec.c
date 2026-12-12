#include "ut_dec.h"

#include <string.h>

typedef __int128 i128;

static const int64_t pow10_tab[DEC_MAX_SCALE + 1] = {
    1LL, 10LL, 100LL, 1000LL, 10000LL, 100000LL, 1000000LL, 10000000LL,
    100000000LL, 1000000000LL, 10000000000LL, 100000000000LL,
    1000000000000LL, 10000000000000LL, 100000000000000LL,
    1000000000000000LL, 10000000000000000LL, 100000000000000000LL,
    1000000000000000000LL,
};

/* 10^k, k in 0..36 */
static inline i128 pow10_128(int k)
{
    if (k <= 18)
        return pow10_tab[k];
    return (i128)pow10_tab[k - 18] * pow10_tab[18];
}

static inline int scale_ok(int64_t scale)
{
    return scale >= 0 && scale <= DEC_MAX_SCALE;
}

static inline int round_ok(int round)
{
    return round >= DEC_ROUND_DOWN && round <= DEC_ROUND_HALF_EVEN;
}

static inline int fits_i64(i128 v)
{
    return v >= INT64_MIN && v <= INT64_MAX;
}

/*
 * Should the truncated quotient move one step away from zero?
 * half: remainder compared with half of the divisor (-1, 0, 1).
 * Only called when the remainder is not zero.
 */
static inline int round_away(int round, int half, int q_odd)
{
    switch (round) {
    case DEC_ROUND_UP:
        return 1;
    case DEC_ROUND_HALF_UP:
        return half >= 0;
    case DEC_ROUND_HALF_EVEN:
        return half > 0 || (half == 0 && q_odd);
    default:
        return 0;
    }
}

/* q = n / d rounded, 64-bit path. d != 0. */
static int divround64(int64_t *r, int64_t n, int64_t d, int round)
{
    if (n == INT64_MIN && d == -1)
        return DEC_EOVERFLOW;

    int64_t q = n / d;
    int64_t rem = n % d;
    if (rem != 0 && round != DEC_ROUND_DOWN) {
        uint64_t arem = rem < 0 ? 0 - (uint64_t)rem : (uint64_t)rem;
        uint64_t ad = d < 0 ? 0 - (uint64_t)d : (uint64_t)d;
        uint64_t rest = ad - arem;
        int half = (arem > rest) - (arem < rest);
        /* rem != 0 means |d| >= 2, so |q| <= 2^62 and q +- 1 cannot overflow */
        if (round_away(round, half, (int)(q & 1)))
            q += ((n < 0) != (d < 0)) ? -1 : 1;
    }
    *r = q;
    return DEC_OK;
}

/* q = n / d rounded, 128-bit path. d != 0, |d| < 2^126. */
static int divround128(int64_t *r, i128 n, i128 d, int round)
{
    i128 q = n / d;
    i128 rem = n % d;
    if (rem != 0 && round != DEC_ROUND_DOWN) {
        i128 arem = rem < 0 ? -rem : rem;
        i128 ad = d < 0 ? -d : d;
        i128 rest = ad - arem;
        int half = (arem > rest) - (arem < rest);
        if (round_away(round, half, (int)(q & 1)))
            q += ((n < 0) != (d < 0)) ? -1 : 1;
    }
    if (!fits_i64(q))
        return DEC_EOVERFLOW;
    *r = (int64_t)q;
    return DEC_OK;
}

int dec_make(dec_t *r, int64_t coef, int scale)
{
    if (!scale_ok(scale))
        return DEC_EINVAL;
    r->coef = coef;
    r->scale = scale;
    return DEC_OK;
}

static int addsub_slow(dec_t *r, dec_t a, dec_t b, int sub)
{
    if (!scale_ok(a.scale) || !scale_ok(b.scale))
        return DEC_EINVAL;

    int scale = (int)(a.scale > b.scale ? a.scale : b.scale);
    /* |coef * 10^18| < 2^123, so the sum cannot overflow int128 */
    i128 x = (i128)a.coef * pow10_tab[scale - a.scale];
    i128 y = (i128)b.coef * pow10_tab[scale - b.scale];
    i128 v = sub ? x - y : x + y;
    if (!fits_i64(v))
        return DEC_EOVERFLOW;
    r->coef = (int64_t)v;
    r->scale = scale;
    return DEC_OK;
}

int dec_add_slow(dec_t *r, dec_t a, dec_t b)
{
    return addsub_slow(r, a, b, 0);
}

int dec_sub_slow(dec_t *r, dec_t a, dec_t b)
{
    return addsub_slow(r, a, b, 1);
}

int dec_cmp_slow(dec_t a, dec_t b)
{
    if (a.scale == b.scale)
        return (a.coef > b.coef) - (a.coef < b.coef);

    int scale = (int)(a.scale > b.scale ? a.scale : b.scale);
    i128 x = (i128)a.coef * pow10_tab[scale - a.scale];
    i128 y = (i128)b.coef * pow10_tab[scale - b.scale];
    return (x > y) - (x < y);
}

int dec_mul(dec_t *r, dec_t a, dec_t b, int scale, int round)
{
    if (!scale_ok(a.scale) || !scale_ok(b.scale) || !scale_ok(scale) || !round_ok(round))
        return DEC_EINVAL;

    int k = (int)(a.scale + b.scale) - scale;    /* digits to drop: -18..36 */
    int64_t c;
    int rc;

    if (k >= 0 && k <= 18 && !__builtin_mul_overflow(a.coef, b.coef, &c)) {
        rc = divround64(&c, c, pow10_tab[k], round);        /* fast path */
    } else {
        i128 n = (i128)a.coef * b.coef;
        if (k >= 0) {
            rc = divround128(&c, n, pow10_128(k), round);
        } else {
            if (__builtin_mul_overflow(n, pow10_128(-k), &n) || !fits_i64(n))
                return DEC_EOVERFLOW;
            c = (int64_t)n;
            rc = DEC_OK;
        }
    }
    if (rc != DEC_OK)
        return rc;
    r->coef = c;
    r->scale = scale;
    return DEC_OK;
}

int dec_div(dec_t *r, dec_t a, dec_t b, int scale, int round)
{
    if (!scale_ok(a.scale) || !scale_ok(b.scale) || !scale_ok(scale) || !round_ok(round))
        return DEC_EINVAL;
    if (b.coef == 0)
        return DEC_EDIVZERO;

    /* result coef = a.coef * 10^k / b.coef */
    int k = scale - (int)a.scale + (int)b.scale;    /* -18..36 */
    i128 n = a.coef;
    i128 d = b.coef;
    if (k >= 0) {
        /* if this overflows int128 the quotient cannot fit in int64 either */
        if (__builtin_mul_overflow(n, pow10_128(k), &n))
            return DEC_EOVERFLOW;
    } else {
        d *= pow10_128(-k);                 /* |coef| * 10^18 fits */
    }

    int64_t c;
    int rc;
    if (fits_i64(n) && fits_i64(d))
        rc = divround64(&c, (int64_t)n, (int64_t)d, round);  /* fast path */
    else
        rc = divround128(&c, n, d, round);
    if (rc != DEC_OK)
        return rc;
    r->coef = c;
    r->scale = scale;
    return DEC_OK;
}

int dec_rescale(dec_t *r, dec_t a, int scale, int round)
{
    if (!scale_ok(a.scale) || !scale_ok(scale) || !round_ok(round))
        return DEC_EINVAL;

    int64_t c;
    if (scale >= a.scale) {
        if (__builtin_mul_overflow(a.coef, pow10_tab[scale - a.scale], &c))
            return DEC_EOVERFLOW;
    } else {
        int rc = divround64(&c, a.coef, pow10_tab[a.scale - scale], round);
        if (rc != DEC_OK)
            return rc;
    }
    r->coef = c;
    r->scale = scale;
    return DEC_OK;
}

dec_t dec_normalize(dec_t a)
{
    if (a.coef == 0) {
        a.scale = 0;
        return a;
    }
    while (a.scale > 0 && a.coef % 10 == 0) {
        a.coef /= 10;
        a.scale--;
    }
    return a;
}

int dec_from_strn(dec_t *r, const char *s, size_t len)
{
    const char *end = s + len;
    int neg = 0;
    int seen_dot = 0;
    int ndigits = 0;
    int scale = 0;
    uint64_t v = 0;

    if (s < end && (*s == '-' || *s == '+')) {
        neg = *s == '-';
        s++;
    }
    for (; s < end; s++) {
        if (*s == '.') {
            if (seen_dot)
                return DEC_EINVAL;
            seen_dot = 1;
            continue;
        }
        if (*s < '0' || *s > '9')
            return DEC_EINVAL;

        unsigned d = (unsigned)(*s - '0');
        ndigits++;
        if (seen_dot) {
            if (scale == DEC_MAX_SCALE) {
                /* decimals past the 18th are accepted only if they are zeros */
                if (d != 0)
                    return DEC_EPRECISION;
                continue;
            }
            scale++;
        }
        if (v > (UINT64_MAX - d) / 10)
            return DEC_EOVERFLOW;
        v = v * 10 + d;
    }
    if (ndigits == 0)
        return DEC_EINVAL;

    if (neg) {
        if (v > (uint64_t)INT64_MAX + 1)
            return DEC_EOVERFLOW;
        r->coef = (int64_t)(0 - v);
    } else {
        if (v > (uint64_t)INT64_MAX)
            return DEC_EOVERFLOW;
        r->coef = (int64_t)v;
    }
    r->scale = scale;
    return DEC_OK;
}

int dec_from_str(dec_t *r, const char *s)
{
    return dec_from_strn(r, s, strlen(s));
}

int dec_to_str(char *buf, size_t size, dec_t a)
{
    if (!scale_ok(a.scale))
        return DEC_EINVAL;

    char tmp[DEC_STR_SIZE];
    char *p = tmp + sizeof(tmp);
    uint64_t u = a.coef < 0 ? 0 - (uint64_t)a.coef : (uint64_t)a.coef;

    for (int i = 0; i < a.scale; i++) {
        *--p = (char)('0' + u % 10);
        u /= 10;
    }
    if (a.scale > 0)
        *--p = '.';
    do {
        *--p = (char)('0' + u % 10);
        u /= 10;
    } while (u != 0);
    if (a.coef < 0)
        *--p = '-';

    size_t n = (size_t)(tmp + sizeof(tmp) - p);
    if (size < n + 1)
        return DEC_ESIZE;
    memcpy(buf, p, n);
    buf[n] = '\0';
    return (int)n;
}

const char *dec_strerror(int err)
{
    switch (err) {
    case DEC_OK:            return "ok";
    case DEC_EOVERFLOW:     return "overflow";
    case DEC_EDIVZERO:      return "division by zero";
    case DEC_EINVAL:        return "invalid argument";
    case DEC_EPRECISION:    return "too many decimals";
    case DEC_ESIZE:         return "buffer too small";
    default:                return "unknown error";
    }
}
