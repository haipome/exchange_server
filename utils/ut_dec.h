/*
 * ut_dec - simple decimal: fixed-point on int64
 *
 * A copy of sdec (https://github.com/haipome/sdec): change it there first.
 *
 * value = coef / 10^scale, scale in 0..18.
 *
 * dec_t is a plain value type: two int64, 16 bytes, no padding, no malloc.
 * Safe to copy, embed and memcpy. It can be stored or sent as it is (host
 * byte order); check data from outside with dec_valid() before using it.
 * Functions return 0 (or a positive length, or 1 for a rounded string) on
 * success and a negative DEC_E* code on failure. On failure the output is
 * left untouched.
 *
 * Requires GCC or Clang, on a target with __int128 (64-bit ones and wasm32;
 * not i386, armv7 or riscv32), and __builtin_*_overflow.
 */
#ifndef _UT_DEC_H_
#define _UT_DEC_H_

/* dec_t too needs __int128, for the products and quotients of mul and div */
#ifndef __SIZEOF_INT128__
#error "ut_dec needs __int128: GCC or Clang on a 64-bit target (or wasm32)"
#else   /* the rest is left out, so that the error above is the only one */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DEC_MAX_SCALE   18
#define DEC_STR_SIZE    24      /* enough for any dec_t as string, with NUL */

typedef struct dec_t {
    int64_t coef;
    int64_t scale;
} dec_t;

#ifdef __cplusplus
static_assert(sizeof(dec_t) == 16, "dec_t must be 16 bytes");
#else
_Static_assert(sizeof(dec_t) == 16, "dec_t must be 16 bytes");
#endif

enum {
    DEC_OK          = 0,
    DEC_EOVERFLOW   = -1,       /* result does not fit in int64 */
    DEC_EDIVZERO    = -2,
    DEC_EINVAL      = -3,       /* bad argument or bad string */
    DEC_EPRECISION  = -4,       /* from_str_auto: nonzero decimals past the 18th (38th) */
    DEC_ESIZE       = -5,       /* buffer too small */
};

enum {
    DEC_ROUND_DOWN = 0,         /* toward zero */
    DEC_ROUND_UP,               /* away from zero */
    DEC_ROUND_HALF_UP,          /* nearest, ties away from zero */
    DEC_ROUND_HALF_EVEN,        /* nearest, ties to even */
};

/* static initializer: dec_t fee = DEC_INIT(2, 3);  => 0.002 */
#define DEC_INIT(coef, scale) { (coef), (scale) }

/* build a value; fails with DEC_EINVAL if scale is out of range */
int dec_make(dec_t *r, int64_t coef, int scale);

/*
 * Is scale in 0..18? Call this on any dec_t that was read from a file, a
 * message or shared memory. mul, div, rescale and to_str check the scale
 * and fail with DEC_EINVAL; add, sub and cmp do not when both scales are
 * equal (the inline fast path), nor does normalize: with a bad scale their
 * result means nothing (but they never read out of bounds).
 */
static inline int dec_valid(dec_t a) { return a.scale >= 0 && a.scale <= DEC_MAX_SCALE; }

/*
 * Arithmetic.
 * add/sub: exact, result scale = max(a.scale, b.scale).
 * mul/div/rescale: caller gives the result scale and the rounding mode.
 */
static inline int dec_add(dec_t *r, dec_t a, dec_t b);
static inline int dec_sub(dec_t *r, dec_t a, dec_t b);
int dec_mul(dec_t *r, dec_t a, dec_t b, int scale, int round);
int dec_div(dec_t *r, dec_t a, dec_t b, int scale, int round);
int dec_rescale(dec_t *r, dec_t a, int scale, int round);

/* compare by value: 1.5 == 1.50. Returns -1, 0 or 1. */
static inline int dec_cmp(dec_t a, dec_t b);
static inline int dec_sign(dec_t a)    { return (a.coef > 0) - (a.coef < 0); }
static inline int dec_is_zero(dec_t a) { return a.coef == 0; }

/* drop trailing zeros: 1.500 -> 1.5, 0.00 -> 0 */
dec_t dec_normalize(dec_t a);

/*
 * Read a string: [+-]digits[.digits][e[+-]digits], no spaces. The exponent
 * (e or E) is for input from other systems ("1e-7" from JavaScript); the
 * value is kept in fixed point as any other, and written without it.
 *
 * The result has the scale given (0..18): missing decimals are zeros,
 * decimals past it are rounded off with `round`, usually DEC_ROUND_DOWN:
 * "1.5" -> {150, 2}, "1.239" -> {123, 2} DOWN, {124, 2} HALF_UP.
 *
 * Returns 0 if the value is exact, 1 if it was rounded (a nonzero decimal
 * past `scale`: "1.239" but not "1.2300" at scale 2), or a negative DEC_E*
 * code. To reject input with too many decimals, check for 1:
 *
 *     rc = dec_from_str(&price, s, 2, DEC_ROUND_DOWN);
 *     if (rc < 0)  ... not a number, or too large
 *     if (rc == 1) ... more decimals than the price allows
 */
int dec_from_str(dec_t *r, const char *s, int scale, int round);
int dec_from_strn(dec_t *r, const char *s, size_t len, int scale, int round);

/*
 * Read a string whose scale is not known in advance, exactly: the scale
 * is the number of decimals written, "1.50" -> {150, 2}, so the output of
 * dec_to_str(.., false) reads back unchanged; with an exponent, less the
 * exponent: "1.50e1" -> {150, 1}, "1e-7" -> {1, 7}. Never rounds: trailing
 * zeros are dropped only as far as needed to fit ("1.0000000000000000000000"
 * -> scale 18, "50000.1200000000000000" -> scale 14). DEC_EPRECISION for a
 * nonzero decimal past the 18th, DEC_EOVERFLOW if too large.
 */
int dec_from_str_auto(dec_t *r, const char *s);
int dec_from_strn_auto(dec_t *r, const char *s, size_t len);

/*
 * Write a string.
 * trim false: exactly `scale` decimals ("1.5000"), so dec_from_str with
 * that scale gives back the same value.
 * trim true: trailing zeros dropped, and the dot if nothing is left after
 * it ("1.5000" -> "1.5", "2.00" -> "2"); the same as dec_normalize first.
 *
 * dec_to_str writes into buf and returns the length (without NUL).
 *
 * dec_str returns the string, for logs and messages:
 *
 *     log_info("price %s amount %s", dec_str(price, false), dec_str(amount, true));
 *
 * Thread safe: the text is in buffers of the calling thread, DEC_STR_RING
 * of them used in turn, so that as many calls can be the arguments of one
 * printf. The (DEC_STR_RING + 1)th call of a thread overwrites the first:
 * copy a string that has to last longer. "(invalid)" for a bad scale.
 */
#define DEC_STR_RING    8
int dec_to_str(char *buf, size_t size, dec_t a, bool trim);
const char *dec_str(dec_t a, bool trim);

const char *dec_strerror(int err);

/* ---- inline fast paths: same scale is the common case ---- */

int dec_add_slow(dec_t *r, dec_t a, dec_t b);
int dec_sub_slow(dec_t *r, dec_t a, dec_t b);
int dec_cmp_slow(dec_t a, dec_t b);

static inline int dec_add(dec_t *r, dec_t a, dec_t b)
{
    int64_t c;
    if (a.scale != b.scale)
        return dec_add_slow(r, a, b);
    if (__builtin_add_overflow(a.coef, b.coef, &c))
        return DEC_EOVERFLOW;
    r->coef = c;
    r->scale = a.scale;
    return DEC_OK;
}

static inline int dec_sub(dec_t *r, dec_t a, dec_t b)
{
    int64_t c;
    if (a.scale != b.scale)
        return dec_sub_slow(r, a, b);
    if (__builtin_sub_overflow(a.coef, b.coef, &c))
        return DEC_EOVERFLOW;
    r->coef = c;
    r->scale = a.scale;
    return DEC_OK;
}

static inline int dec_cmp(dec_t a, dec_t b)
{
    if (a.scale != b.scale)
        return dec_cmp_slow(a, b);
    return (a.coef > b.coef) - (a.coef < b.coef);
}

/* ======================================================================
 * dec128_t: the same on __int128, for values past int64
 *
 * value = coef / 10^scale, scale in 0..38, |coef| < 1.7 * 10^38. For the
 * few places that need it, such as on-chain amounts with 18 decimals; the
 * rest stays on dec_t. 32 bytes, 16-byte aligned; `reserved` is always 0,
 * so that every byte is defined. The functions are those of dec_t, with
 * the same error codes and rounding modes. On values that fit in int64
 * they take the 64-bit paths of dec_t, at 1.1 to 2.4 times its time
 * (see README.md).
 * ====================================================================== */

#define DEC128_MAX_SCALE    38
#define DEC128_STR_SIZE     48      /* enough for any dec128_t as string, with NUL */

typedef struct dec128_t {
    __int128 coef;
    int64_t scale;
    int64_t reserved;               /* 0 */
} dec128_t;

#ifdef __cplusplus
static_assert(sizeof(dec128_t) == 32, "dec128_t must be 32 bytes");
#else
_Static_assert(sizeof(dec128_t) == 32, "dec128_t must be 32 bytes");
#endif

/* static initializer: dec128_t wei = DEC128_INIT(1, 18); */
#define DEC128_INIT(coef, scale) { (coef), (scale), 0 }

int dec128_make(dec128_t *r, __int128 coef, int scale);
static inline int dec128_valid(dec128_t a) { return a.scale >= 0 && a.scale <= DEC128_MAX_SCALE; }

/* dec_t -> dec128_t is exact. dec128_t -> dec_t: DEC_EINVAL for a scale
 * past 18 and DEC_EOVERFLOW for a coef past int64; rescale first. */
dec128_t dec128_from_dec(dec_t a);
int dec128_to_dec(dec_t *r, dec128_t a);

static inline int dec128_add(dec128_t *r, dec128_t a, dec128_t b);
static inline int dec128_sub(dec128_t *r, dec128_t a, dec128_t b);
int dec128_mul(dec128_t *r, dec128_t a, dec128_t b, int scale, int round);
int dec128_div(dec128_t *r, dec128_t a, dec128_t b, int scale, int round);
int dec128_rescale(dec128_t *r, dec128_t a, int scale, int round);

static inline int dec128_cmp(dec128_t a, dec128_t b);
static inline int dec128_sign(dec128_t a)    { return (a.coef > 0) - (a.coef < 0); }
static inline int dec128_is_zero(dec128_t a) { return a.coef == 0; }
dec128_t dec128_normalize(dec128_t a);

int dec128_from_str(dec128_t *r, const char *s, int scale, int round);
int dec128_from_strn(dec128_t *r, const char *s, size_t len, int scale, int round);
int dec128_from_str_auto(dec128_t *r, const char *s);     /* DEC_EPRECISION past 38 decimals */
int dec128_from_strn_auto(dec128_t *r, const char *s, size_t len);
int dec128_to_str(char *buf, size_t size, dec128_t a, bool trim);
const char *dec128_str(dec128_t a, bool trim);

int dec128_add_slow(dec128_t *r, dec128_t a, dec128_t b);
int dec128_sub_slow(dec128_t *r, dec128_t a, dec128_t b);
int dec128_cmp_slow(dec128_t a, dec128_t b);

static inline int dec128_add(dec128_t *r, dec128_t a, dec128_t b)
{
    __int128 c;
    if (a.scale != b.scale)
        return dec128_add_slow(r, a, b);
    if (__builtin_add_overflow(a.coef, b.coef, &c))
        return DEC_EOVERFLOW;
    r->coef = c;
    r->scale = a.scale;
    r->reserved = 0;
    return DEC_OK;
}

static inline int dec128_sub(dec128_t *r, dec128_t a, dec128_t b)
{
    __int128 c;
    if (a.scale != b.scale)
        return dec128_sub_slow(r, a, b);
    if (__builtin_sub_overflow(a.coef, b.coef, &c))
        return DEC_EOVERFLOW;
    r->coef = c;
    r->scale = a.scale;
    r->reserved = 0;
    return DEC_OK;
}

static inline int dec128_cmp(dec128_t a, dec128_t b)
{
    if (a.scale != b.scale)
        return dec128_cmp_slow(a, b);
    return (a.coef > b.coef) - (a.coef < b.coef);
}

#ifdef __cplusplus
}
#endif

#endif  /* __SIZEOF_INT128__ */
#endif  /* _UT_DEC_H_ */
