#include "ut_dec.h"

#include <string.h>

typedef __int128 i128;
typedef unsigned __int128 u128;

/* strings with an exponent, for both types: defined with dec128_t below */
static int parse_exp(const char *s, size_t len, int scale, int round, int *neg, u128 *mag);
static void count_decimals(const char *s, size_t len, int64_t *w, int64_t *k);

static inline int has_exp(const char *s, size_t len)
{
    /* memchr must not see NULL, even for 0 bytes */
    return len != 0 && (memchr(s, 'e', len) != NULL || memchr(s, 'E', len) != NULL);
}

/* 10^0 .. 10^19: 10^19 still fits in uint64 */
static const uint64_t pow10_u64[20] = {
    1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL,
    100000000ULL, 1000000000ULL, 10000000000ULL, 100000000000ULL,
    1000000000000ULL, 10000000000000ULL, 100000000000000ULL,
    1000000000000000ULL, 10000000000000000ULL, 100000000000000000ULL,
    1000000000000000000ULL, 10000000000000000000ULL,
};

/* 10^k, k in 0..36 */
static inline u128 pow10_u128(int k)
{
    if (k <= 19)
        return pow10_u64[k];
    return (u128)pow10_u64[k - 18] * pow10_u64[18];
}

static inline int scale_ok(int64_t scale)
{
    return scale >= 0 && scale <= DEC_MAX_SCALE;
}

static inline int round_ok(int round)
{
    return round >= DEC_ROUND_DOWN && round <= DEC_ROUND_HALF_EVEN;
}

static inline uint64_t mag64(int64_t v)
{
    return v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
}

/*
 * u / 10^k for k in 0..19, the remainder in *rem, without a division.
 *
 * 10^k = 2^k * 5^k, so u / 10^k = (u >> k) / 5^k, and the division by 5^k
 * is a multiplication by a rounded up reciprocal m and a shift
 * (Hacker's Delight, chapter 10): with n = u >> k < 2^N, N = 64 - k,
 * l = ceil(log2 5^k) and m = ceil(2^(N+l) / 5^k), n * m >> (N+l) is the
 * exact quotient for every n < 2^N, and m < 2^(N+1) fits in 64 bits.
 * Computed and checked against true division in utils/test/gen_pow10.py.
 *
 * A 64-bit hardware division takes tens of cycles on the Xeons before Ice
 * Lake (35 to 88 on Skylake); this is a multiplication and two shifts on
 * all of them.
 */
static const struct {
    uint64_t m;
    unsigned shift;         /* N + l - 64 */
} div5k[20] = {
    { 0, 0 },
    { 0xCCCCCCCCCCCCCCCDULL, 2 },  { 0x51EB851EB851EB86ULL, 3 },
    { 0x20C49BA5E353F7CFULL, 4 },  { 0x1A36E2EB1C432CA6ULL, 6 },
    { 0x0A7C5AC471B47843ULL, 7 },  { 0x0431BDE82D7B634EULL, 8 },
    { 0x035AFE535795E90BULL, 10 }, { 0x015798EE2308C39EULL, 11 },
    { 0x0089705F4136B4A6ULL, 12 }, { 0x006DF37F675EF6EBULL, 14 },
    { 0x002BFAFFC2F2C92BULL, 15 }, { 0x00119799812DEA12ULL, 16 },
    { 0x000E12E13424BB41ULL, 18 }, { 0x0005A126E1A84AE7ULL, 19 },
    { 0x00024075F3DCEAC3ULL, 20 }, { 0x0001CD2B297D889CULL, 22 },
    { 0x0000B877AA3236A5ULL, 23 }, { 0x000049C97747490FULL, 24 },
    { 0x00003B07929F6DA6ULL, 26 },
};

static inline uint64_t udiv_pow10(uint64_t u, int k, uint64_t *rem)
{
    if (k == 0) {
        *rem = 0;
        return u;
    }
    uint64_t hi = (uint64_t)(((u128)(u >> k) * div5k[k].m) >> 64);
    uint64_t q = hi >> div5k[k].shift;
    *rem = u - q * pow10_u64[k];
    return q;
}

/*
 * Round the magnitude of a truncated quotient: q = |n| / d, rem = |n| % d.
 * Should it move one step away from zero? Ties are told apart by comparing
 * the remainder with what is left to the divisor, which cannot overflow.
 */
static inline int round_up64(uint64_t q, uint64_t rem, uint64_t d, int round)
{
    /*
     * The comparisons depend on the data: written so that they become set
     * instructions, not branches, as random remainders would mispredict.
     * rem + odd cannot overflow, since rem < d. With rem == 0 neither half
     * mode moves, as rest == d >= 1.
     */
    uint64_t rest = d - rem;
    switch (round) {
    case DEC_ROUND_UP:
        return rem != 0;
    case DEC_ROUND_HALF_UP:
        return rem >= rest;
    case DEC_ROUND_HALF_EVEN:
        return rem + (q & 1) > rest;
    default:
        return 0;
    }
}

static inline int round_up128(u128 q, u128 rem, u128 d, int round)
{
    if (rem == 0)
        return 0;
    u128 rest = d - rem;
    switch (round) {
    case DEC_ROUND_UP:
        return 1;
    case DEC_ROUND_HALF_UP:
        return rem >= rest;
    case DEC_ROUND_HALF_EVEN:
        return rem > rest || (rem == rest && (q & 1));
    default:
        return 0;
    }
}

/* a magnitude and a sign back to int64, if it fits */
static inline int set_signed(int64_t *r, uint64_t q, int neg)
{
    if (neg) {
        if (q > (uint64_t)INT64_MAX + 1)
            return DEC_EOVERFLOW;
        *r = (int64_t)(0 - q);
    } else {
        if (q > (uint64_t)INT64_MAX)
            return DEC_EOVERFLOW;
        *r = (int64_t)q;
    }
    return DEC_OK;
}

/* (hi:lo) / d with hi < d, so that the quotient fits in 64 bits */
static inline uint64_t udiv128_64(uint64_t hi, uint64_t lo, uint64_t d, uint64_t *rem)
{
#if defined(__x86_64__) && !defined(DEC_PLAIN_C)
    /* one instruction, where the compiler would call __udivti3 */
    uint64_t q, r;
    __asm__("divq %4" : "=a"(q), "=d"(r) : "a"(lo), "d"(hi), "rm"(d) : "cc");
    *rem = r;
    return q;
#else
    u128 n = ((u128)hi << 64) | lo;
    uint64_t q = (uint64_t)(n / d);
    *rem = (uint64_t)(n - (u128)q * d);
    return q;
#endif
}

/*
 * |n| / |d| rounded, with the sign given, into an int64. Any magnitudes
 * that fit in 128 bits, d != 0.
 */
static inline int divround_mag(int64_t *r, u128 un, u128 ud, int neg, int round)
{
    uint64_t q;
    if ((un >> 64) == 0 && (ud >> 64) == 0) {
        uint64_t n = (uint64_t)un, d = (uint64_t)ud;
        q = n / d;
        q += (uint64_t)round_up64(q, n - q * d, d, round);  /* moves only if d >= 2: no wrap */
        return set_signed(r, q, neg);
    }
    if ((ud >> 64) == 0) {
        uint64_t d = (uint64_t)ud, hi = (uint64_t)(un >> 64), rem;
        if (hi >= d)
            return DEC_EOVERFLOW;           /* quotient of 2^64 or more */
        q = udiv128_64(hi, (uint64_t)un, d, &rem);
        uint64_t up = (uint64_t)round_up64(q, rem, d, round);
        if (q + up < q)
            return DEC_EOVERFLOW;
        q += up;
        return set_signed(r, q, neg);
    }
    /* divisor of more than 64 bits: rare, the quotient is small */
    u128 q128 = un / ud;
    if (round != DEC_ROUND_DOWN && round_up128(q128, un - q128 * ud, ud, round))
        q128++;
    if ((q128 >> 64) != 0)
        return DEC_EOVERFLOW;
    return set_signed(r, (uint64_t)q128, neg);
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

    int64_t scale = a.scale > b.scale ? a.scale : b.scale;
    int64_t x, y, v;
    /* in 64 bits when it fits, which is the usual case */
    if (!__builtin_mul_overflow(a.coef, (int64_t)pow10_u64[scale - a.scale], &x) &&
        !__builtin_mul_overflow(b.coef, (int64_t)pow10_u64[scale - b.scale], &y) &&
        !(sub ? __builtin_sub_overflow(x, y, &v) : __builtin_add_overflow(x, y, &v))) {
        r->coef = v;
        r->scale = scale;
        return DEC_OK;
    }
    /* |coef * 10^18| < 2^123, so the sum cannot overflow int128 */
    i128 X = (i128)a.coef * (int64_t)pow10_u64[scale - a.scale];
    i128 Y = (i128)b.coef * (int64_t)pow10_u64[scale - b.scale];
    i128 V = sub ? X - Y : X + Y;
    if (V < INT64_MIN || V > INT64_MAX)
        return DEC_EOVERFLOW;
    r->coef = (int64_t)V;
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

    /* different signs, or a zero, decide without scaling */
    int sa = (a.coef > 0) - (a.coef < 0);
    int sb = (b.coef > 0) - (b.coef < 0);
    if (sa != sb)
        return (sa > sb) - (sa < sb);

    /* a bad scale has no meaningful answer, but must not index past the table */
    if (!scale_ok(a.scale) || !scale_ok(b.scale))
        return (a.coef > b.coef) - (a.coef < b.coef);

    int64_t scale = a.scale > b.scale ? a.scale : b.scale;
    i128 x = (i128)a.coef * (int64_t)pow10_u64[scale - a.scale];
    i128 y = (i128)b.coef * (int64_t)pow10_u64[scale - b.scale];
    return (x > y) - (x < y);
}

int dec_mul(dec_t *r, dec_t a, dec_t b, int scale, int round)
{
    if (!scale_ok(a.scale) || !scale_ok(b.scale) || !scale_ok(scale) || !round_ok(round))
        return DEC_EINVAL;

    int k = (int)(a.scale + b.scale) - scale;    /* digits to drop: -18..36 */
    int64_t p;
    int rc;

    if (k >= 0 && k <= 18 && !__builtin_mul_overflow(a.coef, b.coef, &p)) {
        /* fast path: the product fits in 64 bits */
        if (k == 0) {
            r->coef = p;
            r->scale = scale;
            return DEC_OK;
        }
        uint64_t rem, q = udiv_pow10(mag64(p), k, &rem);
        /* the step is added, not branched on: half modes go either way at
         * random, and a branch would mispredict half of the time */
        q += (uint64_t)round_up64(q, rem, pow10_u64[k], round);  /* |p| <= 2^63, d >= 10: no wrap */
        int64_t c;
        rc = set_signed(&c, q, p < 0);
        if (rc != DEC_OK)
            return rc;
        r->coef = c;
        r->scale = scale;
        return DEC_OK;
    }

    i128 n = (i128)a.coef * b.coef;              /* exact: |n| < 2^126 */
    int64_t c;
    if (k >= 0) {
        int neg = (a.coef < 0) != (b.coef < 0);
        u128 un = n < 0 ? -(u128)n : (u128)n;
        rc = divround_mag(&c, un, pow10_u128(k), neg, round);
    } else {
        if (__builtin_mul_overflow(n, (i128)pow10_u128(-k), &n) || n < INT64_MIN || n > INT64_MAX)
            return DEC_EOVERFLOW;
        c = (int64_t)n;
        rc = DEC_OK;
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
    int neg = (a.coef < 0) != (b.coef < 0);
    int64_t c;
    int rc;

    /* fast path: the scaled dividend fits in 64 bits */
    uint64_t n64;
    if (k >= 0 && k <= 19 && !__builtin_mul_overflow(mag64(a.coef), pow10_u64[k], &n64)) {
        uint64_t d = mag64(b.coef);
        uint64_t q = n64 / d;
        q += (uint64_t)round_up64(q, n64 - q * d, d, round);  /* moves only if d >= 2 */
        rc = set_signed(&c, q, neg);
        if (rc != DEC_OK)
            return rc;
        r->coef = c;
        r->scale = scale;
        return DEC_OK;
    }

    u128 un = mag64(a.coef);
    u128 ud = mag64(b.coef);
    if (k > 0) {
        /* if this overflows 128 bits the quotient cannot fit in int64 */
        if (__builtin_mul_overflow(un, pow10_u128(k), &un))
            return DEC_EOVERFLOW;
    } else if (k < 0) {
        ud *= pow10_u64[-k];                /* |coef| * 10^18 fits */
    }

    rc = divround_mag(&c, un, ud, neg, round);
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
        if (__builtin_mul_overflow(a.coef, (int64_t)pow10_u64[scale - a.scale], &c))
            return DEC_EOVERFLOW;
    } else {
        int k = (int)a.scale - scale;
        uint64_t rem, q = udiv_pow10(mag64(a.coef), k, &rem);
        q += (uint64_t)round_up64(q, rem, pow10_u64[k], round);
        int rc = set_signed(&c, q, a.coef < 0);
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

/*
 * The string failed as plain digits: if it has an exponent, read it again
 * as such, else fail with err.
 */
static int dec_from_exp(dec_t *r, const char *s, size_t len, int scale, int round, int err)
{
    if (!has_exp(s, len))
        return err;
    int neg;
    u128 v;
    int rc = parse_exp(s, len, scale, round, &neg, &v);
    if (rc < 0)
        return rc;
    if (v > (u128)INT64_MAX + (u128)neg)
        return DEC_EOVERFLOW;
    r->coef = neg ? (int64_t)(0 - (uint64_t)v) : (int64_t)v;
    r->scale = scale;
    return rc;
}

/*
 * Up to 19 digits always fit in a uint64, so the overflow check is only
 * made from the 20th digit taken in on. A string with an exponent fails
 * here, and is read by parse_exp instead. Of the decimals past `scale`, the
 * first one and whether any other is nonzero are enough to round.
 * Returns 1 if a nonzero decimal was dropped, 0 if the value is exact.
 */
int dec_from_strn(dec_t *r, const char *s, size_t len, int scale, int round)
{
    if (!scale_ok(scale) || !round_ok(round))
        return DEC_EINVAL;

    const char *p = s, *end = s + len;
    int neg = 0;
    int64_t ndigits = 0;    /* digits seen: int64, for strings of any length */
    int64_t taken = 0;      /* digits taken into v */
    int nfrac = 0;          /* decimals taken into v, at most scale */
    int first = -1;         /* the first decimal dropped, -1 if none */
    int sticky = 0;         /* a nonzero decimal dropped after it */
    int inexact = 0;        /* a nonzero decimal was dropped */
    uint64_t v = 0;

    if (p < end && (*p == '-' || *p == '+')) {
        neg = *p == '-';
        p++;
    }
    /* integer part */
    for (; p < end; p++) {
        unsigned d = (unsigned)(unsigned char)*p - '0';
        if (d > 9)
            break;
        ndigits++;
        if (taken >= 19 && v > (UINT64_MAX - d) / 10)
            return dec_from_exp(r, s, len, scale, round, DEC_EOVERFLOW);
        v = v * 10 + d;
        taken++;
    }
    /* fraction */
    if (p < end && *p == '.') {
        for (p++; p < end; p++) {
            unsigned d = (unsigned)(unsigned char)*p - '0';
            if (d > 9) {
                if (*p == '.')
                    return dec_from_exp(r, s, len, scale, round, DEC_EINVAL);   /* a second dot */
                break;
            }
            ndigits++;
            if (nfrac == scale) {
                if (first < 0)
                    first = (int)d;
                else
                    sticky |= d != 0;
                continue;
            }
            nfrac++;
            if (taken >= 19 && v > (UINT64_MAX - d) / 10)
                return dec_from_exp(r, s, len, scale, round, DEC_EOVERFLOW);
            v = v * 10 + d;
            taken++;
        }
    }
    if (p != end || ndigits == 0)
        return dec_from_exp(r, s, len, scale, round, DEC_EINVAL);

    if (nfrac < scale) {
        /* fewer decimals than asked: pad with zeros */
        if (__builtin_mul_overflow(v, pow10_u64[scale - nfrac], &v))
            return DEC_EOVERFLOW;
    } else if (first > 0 || sticky) {
        inexact = 1;
        int up;
        switch (round) {
        case DEC_ROUND_UP:        up = first > 0 || sticky; break;
        case DEC_ROUND_HALF_UP:   up = first >= 5; break;
        case DEC_ROUND_HALF_EVEN: up = first > 5 || (first == 5 && (sticky || (v & 1))); break;
        default:                  up = 0; break;
        }
        if (up && __builtin_add_overflow(v, 1, &v))
            return DEC_EOVERFLOW;
    }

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
    return inexact;
}

int dec_from_str(dec_t *r, const char *s, int scale, int round)
{
    return dec_from_strn(r, s, strlen(s), scale, round);
}

/*
 * Count the decimals written (w) and up to the last nonzero one (k), the
 * exponent applied, read at scale k, which is exact, then widen the scale
 * toward w while it fits. The count is loose; dec_from_strn checks the
 * string.
 */
int dec_from_strn_auto(dec_t *r, const char *s, size_t len)
{
    int64_t w, k;
    count_decimals(s, len, &w, &k);

    dec_t x;
    int rc;
    if (k > DEC_MAX_SCALE) {
        /* a bad string or a too large integer part comes first */
        rc = dec_from_strn(&x, s, len, 0, DEC_ROUND_DOWN);
        return rc < 0 ? rc : DEC_EPRECISION;
    }
    rc = dec_from_strn(&x, s, len, (int)k, DEC_ROUND_DOWN);
    if (rc < 0)
        return rc;

    int64_t want = w < DEC_MAX_SCALE ? (int64_t)w : DEC_MAX_SCALE, c;
    while (x.scale < want && !__builtin_mul_overflow(x.coef, (int64_t)10, &c)) {
        x.coef = c;
        x.scale++;
    }
    *r = x;
    return DEC_OK;
}

int dec_from_str_auto(dec_t *r, const char *s)
{
    return dec_from_strn_auto(r, s, strlen(s));
}

static const char digits2[200] = {
    '0','0','0','1','0','2','0','3','0','4','0','5','0','6','0','7','0','8','0','9',
    '1','0','1','1','1','2','1','3','1','4','1','5','1','6','1','7','1','8','1','9',
    '2','0','2','1','2','2','2','3','2','4','2','5','2','6','2','7','2','8','2','9',
    '3','0','3','1','3','2','3','3','3','4','3','5','3','6','3','7','3','8','3','9',
    '4','0','4','1','4','2','4','3','4','4','4','5','4','6','4','7','4','8','4','9',
    '5','0','5','1','5','2','5','3','5','4','5','5','5','6','5','7','5','8','5','9',
    '6','0','6','1','6','2','6','3','6','4','6','5','6','6','6','7','6','8','6','9',
    '7','0','7','1','7','2','7','3','7','4','7','5','7','6','7','7','7','8','7','9',
    '8','0','8','1','8','2','8','3','8','4','8','5','8','6','8','7','8','8','8','9',
    '9','0','9','1','9','2','9','3','9','4','9','5','9','6','9','7','9','8','9','9',
};

/* write exactly n digits of u, backwards from p; returns the new start */
static inline char *put_digits(char *p, uint64_t u, int n)
{
    while (n >= 2) {
        uint64_t q = u / 100;
        unsigned d = (unsigned)(u - q * 100) * 2;
        p -= 2;
        p[0] = digits2[d];
        p[1] = digits2[d + 1];
        u = q;
        n -= 2;
    }
    if (n)
        *--p = (char)('0' + u % 10);
    return p;
}

/* write all digits of u (at least one), backwards from p */
static inline char *put_uint(char *p, uint64_t u)
{
    while (u >= 100) {
        uint64_t q = u / 100;
        unsigned d = (unsigned)(u - q * 100) * 2;
        p -= 2;
        p[0] = digits2[d];
        p[1] = digits2[d + 1];
        u = q;
    }
    if (u >= 10) {
        p -= 2;
        p[0] = digits2[u * 2];
        p[1] = digits2[u * 2 + 1];
    } else {
        *--p = (char)('0' + u);
    }
    return p;
}

int dec_to_str(char *buf, size_t size, dec_t a, bool trim)
{
    if (!scale_ok(a.scale))
        return DEC_EINVAL;

    char tmp[DEC_STR_SIZE];
    char *end = tmp + sizeof(tmp);
    char *p = end;
    uint64_t u = mag64(a.coef);

    if (a.scale > 0) {
        uint64_t frac;
        uint64_t ip = udiv_pow10(u, (int)a.scale, &frac);
        p = put_digits(p, frac, (int)a.scale);
        *--p = '.';
        p = put_uint(p, ip);
    } else {
        p = put_uint(p, u);
    }
    if (a.coef < 0)
        *--p = '-';
    if (trim && a.scale > 0) {
        /* there is a dot, so the loop stops at it at the latest */
        while (end[-1] == '0')
            end--;
        if (end[-1] == '.')
            end--;
    }

    size_t n = (size_t)(end - p);
    if (size < n + 1)
        return DEC_ESIZE;
    memcpy(buf, p, n);
    buf[n] = '\0';
    return (int)n;
}

const char *dec_str(dec_t a, bool trim)
{
    static __thread char ring[DEC_STR_RING][DEC_STR_SIZE];
    static __thread unsigned next;
    char *buf = ring[next++ % DEC_STR_RING];
    if (dec_to_str(buf, DEC_STR_SIZE, a, trim) < 0)
        return "(invalid)";
    return buf;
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

/* ======================================================================
 * dec128_t: the same on __int128, scale 0..38
 * ====================================================================== */

#define P19 10000000000000000000ULL

/* 10^0 .. 10^38 */
static const u128 pow10_128[39] = {
    (u128)1ULL, (u128)10ULL, (u128)100ULL,
    (u128)1000ULL, (u128)10000ULL, (u128)100000ULL,
    (u128)1000000ULL, (u128)10000000ULL, (u128)100000000ULL,
    (u128)1000000000ULL, (u128)10000000000ULL, (u128)100000000000ULL,
    (u128)1000000000000ULL, (u128)10000000000000ULL, (u128)100000000000000ULL,
    (u128)1000000000000000ULL, (u128)10000000000000000ULL, (u128)100000000000000000ULL,
    (u128)1000000000000000000ULL, (u128)10000000000000000000ULL, (u128)P19 * 10ULL,
    (u128)P19 * 100ULL, (u128)P19 * 1000ULL, (u128)P19 * 10000ULL,
    (u128)P19 * 100000ULL, (u128)P19 * 1000000ULL, (u128)P19 * 10000000ULL,
    (u128)P19 * 100000000ULL, (u128)P19 * 1000000000ULL, (u128)P19 * 10000000000ULL,
    (u128)P19 * 100000000000ULL, (u128)P19 * 1000000000000ULL, (u128)P19 * 10000000000000ULL,
    (u128)P19 * 100000000000000ULL, (u128)P19 * 1000000000000000ULL, (u128)P19 * 10000000000000000ULL,
    (u128)P19 * 100000000000000000ULL, (u128)P19 * 1000000000000000000ULL, (u128)P19 * 10000000000000000000ULL,
};

static inline int scale128_ok(int64_t scale)
{
    return scale >= 0 && scale <= DEC128_MAX_SCALE;
}

static inline u128 mag128(i128 v)
{
    return v < 0 ? (u128)0 - (u128)v : (u128)v;
}

/* the value fits in an int64: the 64-bit algorithms of dec_t apply */
static inline int fits64(i128 v)
{
    return v == (i128)(int64_t)v;
}

#define I128_MAX ((i128)(~(u128)0 >> 1))

static inline int set_signed128(i128 *r, u128 q, int neg)
{
    if (neg) {
        if (q > (u128)I128_MAX + 1)
            return DEC_EOVERFLOW;
        *r = (i128)((u128)0 - q);
    } else {
        if (q > (u128)I128_MAX)
            return DEC_EOVERFLOW;
        *r = (i128)q;
    }
    return DEC_OK;
}

/* a magnitude of at most 64 bits with a sign: always fits */
static inline i128 signed_from64(uint64_t q, int neg)
{
    return neg ? -(i128)q : (i128)q;
}

/* a * b as 256 bits (hi:lo) */
static inline void umul256(u128 a, u128 b, u128 *hi, u128 *lo)
{
    uint64_t a0 = (uint64_t)a, a1 = (uint64_t)(a >> 64);
    uint64_t b0 = (uint64_t)b, b1 = (uint64_t)(b >> 64);
    if ((a1 | b1) == 0) {
        *hi = 0;
        *lo = (u128)a0 * b0;
        return;
    }
    u128 p00 = (u128)a0 * b0, p01 = (u128)a0 * b1, p10 = (u128)a1 * b0, p11 = (u128)a1 * b1;
    u128 mid = (p00 >> 64) + (uint64_t)p01 + (uint64_t)p10;
    *lo = (mid << 64) | (uint64_t)p00;
    *hi = p11 + (p01 >> 64) + (p10 >> 64) + (mid >> 64);
}

/*
 * (nh:nl) / d with nh < d, so that the quotient fits in 128 bits.
 *
 * A divisor of one 64-bit digit takes two 128/64 divisions. One of two
 * digits takes Knuth's algorithm D (TAOCP 4.3.1) on 64-bit digits, two
 * quotient digits. With two divisor digits the test of the trial quotient
 * qhat against the second digit is exact: qhat * v <= U, the three top
 * digits of the remainder, holds exactly when the test passes (or when
 * rhat >= 2^64). So qhat is never one too large after it, and the "add
 * back" step of the algorithm cannot happen.
 */
static u128 udiv256_128(u128 nh, u128 nl, u128 d, u128 *rem)
{
    uint64_t d1 = (uint64_t)(d >> 64), d0 = (uint64_t)d;
    if (d1 == 0) {
        uint64_t r = (uint64_t)nh, mid = (uint64_t)(nl >> 64), q1 = 0, q0;
        if (r == 0 && mid < d0)
            r = mid;                        /* a quotient of 64 bits */
        else
            q1 = udiv128_64(r, mid, d0, &r);
        q0 = udiv128_64(r, (uint64_t)nl, d0, &r);
        *rem = r;
        return ((u128)q1 << 64) | q0;
    }
    if (nh == 0 && nl < d) {
        *rem = nl;
        return 0;
    }

    /* normalize: the top bit of the divisor set */
    int s = __builtin_clzll(d1);
    u128 v = d << s;
    uint64_t vn1 = (uint64_t)(v >> 64), vn0 = (uint64_t)v;
    uint64_t u[4] = { (uint64_t)nl, (uint64_t)(nl >> 64), (uint64_t)nh, (uint64_t)(nh >> 64) };
    uint64_t un[5];
    if (s) {
        un[4] = u[3] >> (64 - s);
        for (int i = 3; i > 0; i--)
            un[i] = (u[i] << s) | (u[i - 1] >> (64 - s));
        un[0] = u[0] << s;
    } else {
        un[4] = 0;
        memcpy(un, u, sizeof(u));
    }

    uint64_t q[2];
    for (int j = 1; j >= 0; j--) {
        uint64_t qh;
        u128 rhat;
        if (un[j + 2] < vn1) {
            uint64_t r;
            qh = udiv128_64(un[j + 2], un[j + 1], vn1, &r);
            rhat = r;
        } else {
            qh = UINT64_MAX;                /* the top digits are equal */
            rhat = (u128)un[j + 1] + vn1;
        }
        while ((rhat >> 64) == 0 && (u128)qh * vn0 > ((rhat << 64) | un[j])) {
            qh--;
            rhat += vn1;
        }
        /* un[j..j+2] -= qh * v, which does not go below zero */
        u128 p0 = (u128)qh * vn0, p1 = (u128)qh * vn1;
        u128 m = (p0 >> 64) + (uint64_t)p1;
        uint64_t t, b0, b1;
        b0 = __builtin_sub_overflow(un[j], (uint64_t)p0, &un[j]);
        b1 = __builtin_sub_overflow(un[j + 1], (uint64_t)m, &t);
        b1 += __builtin_sub_overflow(t, b0, &un[j + 1]);
        un[j + 2] -= (uint64_t)((p1 >> 64) + (m >> 64)) + b1;
        q[j] = qh;
    }
    *rem = (((u128)un[1] << 64) | un[0]) >> s;
    return ((u128)q[1] << 64) | q[0];
}

/* |n| / d rounded, n = (nh:nl), d != 0, into an int128 */
static int divround128(i128 *r, u128 nh, u128 nl, u128 d, int neg, int round)
{
    if (nh >= d)
        return DEC_EOVERFLOW;               /* a quotient of 2^128 or more */
    u128 rem, q = udiv256_128(nh, nl, d, &rem);
    if (round != DEC_ROUND_DOWN && round_up128(q, rem, d, round)) {
        if (q == ~(u128)0)
            return DEC_EOVERFLOW;
        q++;
    }
    return set_signed128(r, q, neg);
}

/*
 * |n| / 10^k rounded for k in 39..76, which only dec128_mul needs: by
 * 10^38, then by 10^(k-38), the remainder R = r2 * 10^38 + r1 compared
 * with 10^k / 2 without forming it. |n| <= 2^254, so nh < 10^38.
 */
static int divround_pow10_big(i128 *r, u128 nh, u128 nl, int k, int neg, int round)
{
    u128 P = pow10_128[38], D2 = pow10_128[k - 38], r1, r2;
    u128 q1 = udiv256_128(nh, nl, P, &r1);
    u128 q = udiv256_128(0, q1, D2, &r2);
    int up = 0;
    if ((r1 | r2) != 0 && round != DEC_ROUND_DOWN) {
        if (round == DEC_ROUND_UP) {
            up = 1;
        } else {
            /* 2R against D2 * P: 2R = (2 * r2 + c) * P + low, low < P */
            u128 tr1 = 2 * r1;
            u128 c = tr1 >= P;
            u128 low = tr1 - c * P;
            u128 top = 2 * r2 + c;
            int cmp = top > D2 ? 1 : top < D2 ? -1 : low > 0;
            up = cmp > 0 || (cmp == 0 && (round == DEC_ROUND_HALF_UP || (q & 1)));
        }
    }
    q += (u128)up;                          /* q < 2^125: no wrap */
    return set_signed128(r, q, neg);
}

/* every field, reserved included: no byte of the result is left undefined */
static inline void set128(dec128_t *r, i128 coef, int64_t scale)
{
    r->coef = coef;
    r->scale = scale;
    r->reserved = 0;
}

int dec128_make(dec128_t *r, __int128 coef, int scale)
{
    if (!scale128_ok(scale))
        return DEC_EINVAL;
    set128(r, coef, scale);
    return DEC_OK;
}

dec128_t dec128_from_dec(dec_t a)
{
    dec128_t r = { a.coef, a.scale, 0 };
    return r;
}

int dec128_to_dec(dec_t *r, dec128_t a)
{
    if (!scale_ok(a.scale))
        return DEC_EINVAL;
    if (!fits64(a.coef))
        return DEC_EOVERFLOW;
    r->coef = (int64_t)a.coef;
    r->scale = a.scale;
    return DEC_OK;
}

/* a * 10^k as a 256-bit two's complement (hi:lo) */
static inline void scaled256(i128 v, int k, u128 *hi, u128 *lo)
{
    umul256(mag128(v), pow10_128[k], hi, lo);
    if (v < 0) {
        *lo = ~*lo + 1;
        *hi = ~*hi + (*lo == 0);
    }
}

static int addsub128_slow(dec128_t *r, dec128_t a, dec128_t b, int sub)
{
    if (!scale128_ok(a.scale) || !scale128_ok(b.scale))
        return DEC_EINVAL;
    int64_t scale = a.scale > b.scale ? a.scale : b.scale;
    int ka = (int)(scale - a.scale), kb = (int)(scale - b.scale);
    i128 x, y, v;
    if (fits64(a.coef) && fits64(b.coef) && ka <= 18 && kb <= 18) {
        /* each below 2^123: the sum cannot overflow */
        x = (i128)(int64_t)a.coef * (int64_t)pow10_u64[ka];
        y = (i128)(int64_t)b.coef * (int64_t)pow10_u64[kb];
        v = sub ? x - y : x + y;
    } else if (!__builtin_mul_overflow(a.coef, (i128)pow10_128[ka], &x) &&
               !__builtin_mul_overflow(b.coef, (i128)pow10_128[kb], &y) &&
               !(sub ? __builtin_sub_overflow(x, y, &v) : __builtin_add_overflow(x, y, &v))) {
        /* in 128 bits */
    } else {
        u128 xh, xl, yh, yl;
        scaled256(a.coef, ka, &xh, &xl);
        scaled256(b.coef, kb, &yh, &yl);
        if (sub) {
            yl = ~yl + 1;
            yh = ~yh + (yl == 0);
        }
        u128 sl = xl + yl, sh = xh + yh + (sl < xl);
        if (sh != ((i128)sl < 0 ? ~(u128)0 : 0))
            return DEC_EOVERFLOW;           /* not the sign extension of sl */
        v = (i128)sl;
    }
    set128(r, v, scale);
    return DEC_OK;
}

int dec128_add_slow(dec128_t *r, dec128_t a, dec128_t b)
{
    return addsub128_slow(r, a, b, 0);
}

int dec128_sub_slow(dec128_t *r, dec128_t a, dec128_t b)
{
    return addsub128_slow(r, a, b, 1);
}

int dec128_cmp_slow(dec128_t a, dec128_t b)
{
    /* a bad scale has no meaningful answer, but must not index past the table */
    if (a.scale == b.scale || !scale128_ok(a.scale) || !scale128_ok(b.scale))
        return (a.coef > b.coef) - (a.coef < b.coef);
    int sa = (a.coef > 0) - (a.coef < 0), sb = (b.coef > 0) - (b.coef < 0);
    if (sa != sb)
        return (sa > sb) - (sa < sb);
    int64_t scale = a.scale > b.scale ? a.scale : b.scale;
    int ka = (int)(scale - a.scale), kb = (int)(scale - b.scale);
    if (fits64(a.coef) && fits64(b.coef) && ka <= 18 && kb <= 18) {
        i128 x = (i128)(int64_t)a.coef * (int64_t)pow10_u64[ka];
        i128 y = (i128)(int64_t)b.coef * (int64_t)pow10_u64[kb];
        return (x > y) - (x < y);
    }
    u128 xh, xl, yh, yl;
    umul256(mag128(a.coef), pow10_128[ka], &xh, &xl);
    umul256(mag128(b.coef), pow10_128[kb], &yh, &yl);
    int c = xh != yh ? (xh > yh ? 1 : -1) : (xl > yl) - (xl < yl);
    return sa < 0 ? -c : c;
}

int dec128_mul(dec128_t *r, dec128_t a, dec128_t b, int scale, int round)
{
    if (!scale128_ok(a.scale) || !scale128_ok(b.scale) || !scale128_ok(scale) || !round_ok(round))
        return DEC_EINVAL;

    int k = (int)(a.scale + b.scale) - scale;      /* digits to drop: -38..76 */
    int neg = (a.coef < 0) != (b.coef < 0);
    int64_t p64;
    if (k >= 0 && k <= 18 && fits64(a.coef) && fits64(b.coef) &&
        !__builtin_mul_overflow((int64_t)a.coef, (int64_t)b.coef, &p64)) {
        /* the fast path of dec_mul: the product fits in 64 bits */
        uint64_t rem, q = udiv_pow10(mag64(p64), k, &rem);
        q += (uint64_t)round_up64(q, rem, pow10_u64[k], round);
        set128(r, signed_from64(q, p64 < 0), scale);
        return DEC_OK;
    }

    u128 hi, lo;
    umul256(mag128(a.coef), mag128(b.coef), &hi, &lo);
    i128 c;
    int rc;
    if (k == 0) {
        rc = hi != 0 ? DEC_EOVERFLOW : set_signed128(&c, lo, neg);
    } else if (k > 0 && k <= 38) {
        rc = divround128(&c, hi, lo, pow10_128[k], neg, round);
    } else if (k > 38) {
        rc = divround_pow10_big(&c, hi, lo, k, neg, round);
    } else {
        u128 v;
        if (hi != 0 || __builtin_mul_overflow(lo, pow10_128[-k], &v))
            return DEC_EOVERFLOW;
        rc = set_signed128(&c, v, neg);
    }
    if (rc != DEC_OK)
        return rc;
    set128(r, c, scale);
    return DEC_OK;
}

int dec128_div(dec128_t *r, dec128_t a, dec128_t b, int scale, int round)
{
    if (!scale128_ok(a.scale) || !scale128_ok(b.scale) || !scale128_ok(scale) || !round_ok(round))
        return DEC_EINVAL;
    if (b.coef == 0)
        return DEC_EDIVZERO;

    /* result coef = a.coef * 10^k / b.coef */
    int k = scale - (int)a.scale + (int)b.scale;    /* -38..76 */
    int neg = (a.coef < 0) != (b.coef < 0);
    uint64_t n64;
    if (k >= 0 && k <= 19 && fits64(a.coef) && fits64(b.coef) &&
        !__builtin_mul_overflow(mag64((int64_t)a.coef), pow10_u64[k], &n64)) {
        /* the fast path of dec_div: the scaled dividend fits in 64 bits */
        uint64_t d = mag64((int64_t)b.coef), q = n64 / d;
        q += (uint64_t)round_up64(q, n64 - q * d, d, round);   /* moves only if d >= 2 */
        set128(r, signed_from64(q, neg), scale);
        return DEC_OK;
    }

    u128 ua = mag128(a.coef), ub = mag128(b.coef);
    i128 c;
    int rc;
    if (k >= 0) {
        u128 nh, nl;
        if (k <= 38) {
            umul256(ua, pow10_128[k], &nh, &nl);
        } else {
            /* ua * 10^38 * 10^(k-38); past 2^256 the quotient cannot fit */
            u128 h1, l1, h2, hm;
            umul256(ua, pow10_128[38], &h1, &l1);
            umul256(l1, pow10_128[k - 38], &h2, &nl);
            if (__builtin_mul_overflow(h1, pow10_128[k - 38], &hm) ||
                __builtin_add_overflow(h2, hm, &nh))
                return DEC_EOVERFLOW;
        }
        rc = divround128(&c, nh, nl, ub, neg, round);
    } else {
        u128 dh, dl;
        umul256(ub, pow10_128[-k], &dh, &dl);
        if (dh != 0) {
            /* a divisor of 2^128 or more, above |a|: the quotient is 0 and
             * the remainder less than half of the divisor */
            rc = set_signed128(&c, round == DEC_ROUND_UP && ua != 0, neg);
        } else {
            rc = divround128(&c, 0, ua, dl, neg, round);
        }
    }
    if (rc != DEC_OK)
        return rc;
    set128(r, c, scale);
    return DEC_OK;
}

int dec128_rescale(dec128_t *r, dec128_t a, int scale, int round)
{
    if (!scale128_ok(a.scale) || !scale128_ok(scale) || !round_ok(round))
        return DEC_EINVAL;

    i128 c;
    if (scale >= a.scale) {
        int k = scale - (int)a.scale;
        if (fits64(a.coef) && k <= 18)
            c = (i128)(int64_t)a.coef * (int64_t)pow10_u64[k];   /* below 2^123 */
        else if (__builtin_mul_overflow(a.coef, (i128)pow10_128[k], &c))
            return DEC_EOVERFLOW;
    } else {
        int k = (int)a.scale - scale;
        if (fits64(a.coef) && k <= 18) {
            uint64_t rem, q = udiv_pow10(mag64((int64_t)a.coef), k, &rem);
            q += (uint64_t)round_up64(q, rem, pow10_u64[k], round);
            c = signed_from64(q, a.coef < 0);
        } else {
            int rc = divround128(&c, 0, mag128(a.coef), pow10_128[k], a.coef < 0, round);
            if (rc != DEC_OK)
                return rc;
        }
    }
    set128(r, c, scale);
    return DEC_OK;
}

dec128_t dec128_normalize(dec128_t a)
{
    a.reserved = 0;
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

static inline int isdigit_(char c)
{
    return (unsigned)(unsigned char)c - '0' <= 9;
}

/*
 * An exponent past 10^17 reads as about 10^17: no string has that many
 * digits, so the result is the same, and nint + scale + exp still fits in
 * an int64. (A cap near the number of digits would not do: 5,000,000
 * zeros after the dot and e30000000 must still be too large.)
 */
#define EXP_CAP 100000000000000000LL

/*
 * A string with an exponent, [+-]digits[.digits]e[+-]digits (e or E): it
 * is checked whole first, then digit i of the n written, of weight
 * 10^(nint - 1 - i + exp), is taken in while that is at least 10^-scale,
 * and the rest is rounded off. The magnitude goes into *mag, if it fits in
 * 128 bits (else DEC_EOVERFLOW), the sign into *neg; returns 1 if a
 * nonzero digit was rounded off, 0 if exact. For both types: the caller
 * checks the range.
 */
static int parse_exp(const char *s, size_t len, int scale, int round, int *neg, u128 *mag)
{
    const char *p = s, *end = s + len;
    *neg = 0;
    if (p < end && (*p == '-' || *p == '+')) {
        *neg = *p == '-';
        p++;
    }
    const char *ip = p, *fp = p;
    while (p < end && isdigit_(*p))
        p++;
    int64_t nint = p - ip, nfrac = 0;
    if (p < end && *p == '.') {
        fp = ++p;
        while (p < end && isdigit_(*p))
            p++;
        nfrac = p - fp;
    }
    if (nint + nfrac == 0 || p == end || (*p != 'e' && *p != 'E'))
        return DEC_EINVAL;
    p++;
    int eneg = 0;
    if (p < end && (*p == '-' || *p == '+')) {
        eneg = *p == '-';
        p++;
    }
    const char *ep = p;
    int64_t exp = 0;
    for (; p < end && isdigit_(*p); p++)
        if (exp < EXP_CAP)
            exp = exp * 10 + (*p - '0');
    if (p == ep || p != end)
        return DEC_EINVAL;
    if (eneg)
        exp = -exp;

    int64_t n = nint + nfrac, t = nint + scale + exp;   /* digits taken: those before t */
    int first = t < 0 ? 0 : -1;                         /* t < 0: zeros are dropped first */
    int sticky = 0;
    u128 v = 0;
    for (int64_t i = 0; i < n; i++) {
        unsigned d = (unsigned)((i < nint ? ip[i] : fp[i - nint]) - '0');
        if (i < t) {
            if (__builtin_mul_overflow(v, (u128)10, &v) || __builtin_add_overflow(v, (u128)d, &v))
                return DEC_EOVERFLOW;
        } else if (first < 0) {
            first = (int)d;
        } else {
            sticky |= d != 0;
        }
    }

    int inexact = 0;
    if (t > n) {
        if (v != 0 && (t - n > 38 || __builtin_mul_overflow(v, pow10_128[t - n], &v)))
            return DEC_EOVERFLOW;
    } else if (first > 0 || sticky) {
        inexact = 1;
        int up;
        switch (round) {
        case DEC_ROUND_UP:        up = 1; break;
        case DEC_ROUND_HALF_UP:   up = first >= 5; break;
        case DEC_ROUND_HALF_EVEN: up = first > 5 || (first == 5 && (sticky || (v & 1))); break;
        default:                  up = 0; break;
        }
        if (up && __builtin_add_overflow(v, (u128)1, &v))
            return DEC_EOVERFLOW;
    }
    *mag = v;
    return inexact;
}

/*
 * For from_str_auto: the decimals written (w) and those up to the last
 * nonzero digit (k), with the exponent applied: "1.50e1" is 15.0, w = 1,
 * k = 0. Loose: the string is checked when it is read.
 */
static void count_decimals(const char *s, size_t len, int64_t *w, int64_t *k)
{
    const char *p = s, *end = s + len;
    int64_t nint = 0, nfrac = 0, last = -1, i = 0, exp = 0;
    if (p < end && (*p == '-' || *p == '+'))
        p++;
    for (; p < end && isdigit_(*p); p++, i++, nint++)
        if (*p != '0')
            last = i;
    if (p < end && *p == '.')
        for (p++; p < end && isdigit_(*p); p++, i++, nfrac++)
            if (*p != '0')
                last = i;
    if (p < end && (*p == 'e' || *p == 'E')) {
        int eneg = 0;
        if (++p < end && (*p == '-' || *p == '+'))
            eneg = *p++ == '-';
        for (; p < end && isdigit_(*p); p++)
            if (exp < EXP_CAP)
                exp = exp * 10 + (*p - '0');
        if (eneg)
            exp = -exp;
    }
    /* the last nonzero digit has the weight 10^(nint - 1 - last + exp) */
    int64_t kk = last < 0 ? 0 : -(nint - 1 - last + exp);
    *w = nfrac - exp > 0 ? nfrac - exp : 0;
    *k = kk > 0 ? kk : 0;
}

/* as dec_from_exp */
static int dec128_from_exp(dec128_t *r, const char *s, size_t len, int scale, int round, int err)
{
    if (!has_exp(s, len))
        return err;
    int neg;
    u128 v;
    int rc = parse_exp(s, len, scale, round, &neg, &v);
    if (rc < 0)
        return rc;
    i128 c;
    if (set_signed128(&c, v, neg) != DEC_OK)
        return DEC_EOVERFLOW;
    set128(r, c, scale);
    return rc;
}

/*
 * Digits are taken 19 at a time into a uint64, then into the u128; the
 * pending ones are taken in at the end of each run of digits, before the
 * string is checked any further. So a number too large is DEC_EOVERFLOW
 * before what follows it is looked at, as with dec_from_strn. A string
 * with an exponent fails here, and is read by parse_exp instead.
 */
int dec128_from_strn(dec128_t *r, const char *s, size_t len, int scale, int round)
{
    if (!scale128_ok(scale) || !round_ok(round))
        return DEC_EINVAL;

    const char *p = s, *end = s + len;
    int neg = 0;
    int64_t ndigits = 0;    /* digits seen: int64, for strings of any length */
    int nfrac = 0;          /* decimals taken in, at most scale */
    int first = -1;         /* the first decimal dropped, -1 if none */
    int sticky = 0;         /* a nonzero decimal dropped after it */
    int npend = 0;          /* digits in pend */
    uint64_t pend = 0;
    u128 v = 0;

#define TAKE_PENDING() do {                                                 \
        if (npend && (__builtin_mul_overflow(v, pow10_128[npend], &v) ||    \
                      __builtin_add_overflow(v, (u128)pend, &v)))           \
            return dec128_from_exp(r, s, len, scale, round, DEC_EOVERFLOW); \
        pend = 0;                                                           \
        npend = 0;                                                          \
    } while (0)
#define TAKE(d) do {                                                        \
        pend = pend * 10 + (d);                                             \
        if (++npend == 19)                                                  \
            TAKE_PENDING();                                                 \
    } while (0)

    if (p < end && (*p == '-' || *p == '+')) {
        neg = *p == '-';
        p++;
    }
    for (; p < end; p++) {
        unsigned d = (unsigned)(unsigned char)*p - '0';
        if (d > 9)
            break;
        ndigits++;
        TAKE(d);
    }
    TAKE_PENDING();
    if (p < end && *p == '.') {
        for (p++; p < end; p++) {
            unsigned d = (unsigned)(unsigned char)*p - '0';
            if (d > 9)
                break;
            ndigits++;
            if (nfrac == scale) {
                if (first < 0)
                    first = (int)d;
                else
                    sticky |= d != 0;
                continue;
            }
            nfrac++;
            TAKE(d);
        }
        TAKE_PENDING();
    }
#undef TAKE
#undef TAKE_PENDING
    if (p != end || ndigits == 0)
        return dec128_from_exp(r, s, len, scale, round, DEC_EINVAL);

    int inexact = 0;
    if (nfrac < scale) {
        if (__builtin_mul_overflow(v, pow10_128[scale - nfrac], &v))
            return DEC_EOVERFLOW;
    } else if (first > 0 || sticky) {
        inexact = 1;
        int up;
        switch (round) {
        case DEC_ROUND_UP:        up = 1; break;
        case DEC_ROUND_HALF_UP:   up = first >= 5; break;
        case DEC_ROUND_HALF_EVEN: up = first > 5 || (first == 5 && (sticky || (v & 1))); break;
        default:                  up = 0; break;
        }
        if (up && __builtin_add_overflow(v, (u128)1, &v))
            return DEC_EOVERFLOW;
    }

    i128 c;
    if (set_signed128(&c, v, neg) != DEC_OK)
        return DEC_EOVERFLOW;
    set128(r, c, scale);
    return inexact;
}

int dec128_from_str(dec128_t *r, const char *s, int scale, int round)
{
    return dec128_from_strn(r, s, strlen(s), scale, round);
}

/* as dec_from_strn_auto */
int dec128_from_strn_auto(dec128_t *r, const char *s, size_t len)
{
    int64_t w, k;
    count_decimals(s, len, &w, &k);

    dec128_t x;
    int rc;
    if (k > DEC128_MAX_SCALE) {
        rc = dec128_from_strn(&x, s, len, 0, DEC_ROUND_DOWN);
        return rc < 0 ? rc : DEC_EPRECISION;
    }
    rc = dec128_from_strn(&x, s, len, (int)k, DEC_ROUND_DOWN);
    if (rc < 0)
        return rc;

    int64_t want = w < DEC128_MAX_SCALE ? (int64_t)w : DEC128_MAX_SCALE;
    i128 c;
    while (x.scale < want && !__builtin_mul_overflow(x.coef, (i128)10, &c)) {
        x.coef = c;
        x.scale++;
    }
    *r = x;
    return DEC_OK;
}

int dec128_from_str_auto(dec128_t *r, const char *s)
{
    return dec128_from_strn_auto(r, s, strlen(s));
}

/* exactly n digits of u, backwards from p */
static char *put_digits128(char *p, u128 u, int n)
{
    while (n > 19) {
        u128 rem, q = udiv256_128(0, u, P19, &rem);
        p = put_digits(p, (uint64_t)rem, 19);
        u = q;
        n -= 19;
    }
    return put_digits(p, (uint64_t)u, n);
}

/* all digits of u, backwards from p */
static char *put_uint128(char *p, u128 u)
{
    while ((u >> 64) != 0 || (uint64_t)u >= P19) {
        u128 rem, q = udiv256_128(0, u, P19, &rem);
        p = put_digits(p, (uint64_t)rem, 19);
        u = q;
    }
    return put_uint(p, (uint64_t)u);
}

int dec128_to_str(char *buf, size_t size, dec128_t a, bool trim)
{
    if (!scale128_ok(a.scale))
        return DEC_EINVAL;

    char tmp[DEC128_STR_SIZE];
    char *end = tmp + sizeof(tmp);
    char *p = end;
    u128 u = mag128(a.coef);

    if ((u >> 64) == 0 && a.scale > 0 && a.scale <= 19) {
        uint64_t frac, ip = udiv_pow10((uint64_t)u, (int)a.scale, &frac);
        p = put_digits(p, frac, (int)a.scale);
        *--p = '.';
        p = put_uint(p, ip);
    } else if (a.scale > 0) {
        u128 frac, ip = udiv256_128(0, u, pow10_128[a.scale], &frac);
        p = put_digits128(p, frac, (int)a.scale);
        *--p = '.';
        p = put_uint128(p, ip);
    } else {
        p = put_uint128(p, u);
    }
    if (a.coef < 0)
        *--p = '-';
    if (trim && a.scale > 0) {
        while (end[-1] == '0')
            end--;
        if (end[-1] == '.')
            end--;
    }

    size_t n = (size_t)(end - p);
    if (size < n + 1)
        return DEC_ESIZE;
    memcpy(buf, p, n);
    buf[n] = '\0';
    return (int)n;
}

const char *dec128_str(dec128_t a, bool trim)
{
    static __thread char ring[DEC_STR_RING][DEC128_STR_SIZE];
    static __thread unsigned next;
    char *buf = ring[next++ % DEC_STR_RING];
    if (dec128_to_str(buf, DEC128_STR_SIZE, a, trim) < 0)
        return "(invalid)";
    return buf;
}
