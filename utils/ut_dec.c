#include "ut_dec.h"

#include <string.h>

typedef __int128 i128;
typedef unsigned __int128 u128;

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
 * Up to 19 digits always fit in a uint64, so the overflow check is only
 * made from the 20th digit taken in on. Of the decimals past `scale`, the
 * first one and whether any other is nonzero are enough to round.
 * Returns 1 if a nonzero decimal was dropped, 0 if the value is exact.
 */
int dec_from_strn(dec_t *r, const char *s, size_t len, int scale, int round)
{
    if (!scale_ok(scale) || !round_ok(round))
        return DEC_EINVAL;

    const char *p = s, *end = s + len;
    int neg = 0;
    int ndigits = 0;        /* digits seen */
    int taken = 0;          /* digits taken into v */
    int nfrac = 0;          /* decimals taken into v */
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
            return DEC_EOVERFLOW;
        v = v * 10 + d;
        taken++;
    }
    /* fraction */
    if (p < end && *p == '.') {
        for (p++; p < end; p++) {
            unsigned d = (unsigned)(unsigned char)*p - '0';
            if (d > 9) {
                if (*p == '.')
                    return DEC_EINVAL;      /* a second dot */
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
                return DEC_EOVERFLOW;
            v = v * 10 + d;
            taken++;
        }
    }
    if (p != end)
        return DEC_EINVAL;
    if (ndigits == 0)
        return DEC_EINVAL;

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
 * Count the decimals written (w) and up to the last nonzero one (k), read
 * at scale k, which is exact, then widen the scale toward w while it fits.
 * The count is loose; dec_from_strn checks the string.
 */
int dec_from_strn_auto(dec_t *r, const char *s, size_t len)
{
    const char *end = s + len;
    const char *p = memchr(s, '.', len);
    size_t w = 0, k = 0;
    if (p) {
        for (p++; p < end && (unsigned)(unsigned char)*p - '0' <= 9; p++) {
            w++;
            if (*p != '0')
                k = w;
        }
    }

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
