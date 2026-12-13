/*
 * dec - small fixed-point decimal on int64
 *
 * value = coef / 10^scale, scale in 0..18.
 *
 * ref_dec_t is a plain value type: two int64, 16 bytes, no padding, no malloc.
 * Safe to copy, embed and memcpy. It can be stored or sent as it is (host
 * byte order); check data from outside with ref_dec_valid() before using it.
 * Functions return 0 (or a positive length) on success and a negative
 * REF_DEC_E* code on failure. On failure the output is left untouched.
 *
 * Requires GCC or Clang (__int128, __builtin_*_overflow).
 */
#ifndef _REF_DEC_H_
#define _REF_DEC_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define REF_DEC_MAX_SCALE   18
#define REF_DEC_STR_SIZE    24      /* enough for any ref_dec_t as string, with NUL */

typedef struct ref_dec_t {
    int64_t coef;
    int64_t scale;
} ref_dec_t;

_Static_assert(sizeof(ref_dec_t) == 16, "ref_dec_t must be 16 bytes");

enum {
    REF_DEC_OK          = 0,
    REF_DEC_EOVERFLOW   = -1,       /* result does not fit in int64 */
    REF_DEC_EDIVZERO    = -2,
    REF_DEC_EINVAL      = -3,       /* bad argument or bad string */
    REF_DEC_EPRECISION  = -4,       /* string has more than 18 decimals (not counting trailing zeros) */
    REF_DEC_ESIZE       = -5,       /* buffer too small */
};

enum {
    REF_DEC_ROUND_DOWN = 0,         /* toward zero */
    REF_DEC_ROUND_UP,               /* away from zero */
    REF_DEC_ROUND_HALF_UP,          /* nearest, ties away from zero */
    REF_DEC_ROUND_HALF_EVEN,        /* nearest, ties to even */
};

/* static initializer: ref_dec_t fee = REF_DEC_INIT(2, 3);  => 0.002 */
#define REF_DEC_INIT(coef, scale) { (coef), (scale) }

/* build a value; fails with REF_DEC_EINVAL if scale is out of range */
int ref_dec_make(ref_dec_t *r, int64_t coef, int scale);

/*
 * Is scale in 0..18? Every function below expects valid inputs, so call
 * this on any ref_dec_t that was read from a file, a message or shared memory.
 */
static inline int ref_dec_valid(ref_dec_t a) { return a.scale >= 0 && a.scale <= REF_DEC_MAX_SCALE; }

/*
 * Arithmetic.
 * add/sub: exact, result scale = max(a.scale, b.scale).
 * mul/div/rescale: caller gives the result scale and the rounding mode.
 */
static inline int ref_dec_add(ref_dec_t *r, ref_dec_t a, ref_dec_t b);
static inline int ref_dec_sub(ref_dec_t *r, ref_dec_t a, ref_dec_t b);
int ref_dec_mul(ref_dec_t *r, ref_dec_t a, ref_dec_t b, int scale, int round);
int ref_dec_div(ref_dec_t *r, ref_dec_t a, ref_dec_t b, int scale, int round);
int ref_dec_rescale(ref_dec_t *r, ref_dec_t a, int scale, int round);

/* compare by value: 1.5 == 1.50. Returns -1, 0 or 1. */
static inline int ref_dec_cmp(ref_dec_t a, ref_dec_t b);
static inline int ref_dec_sign(ref_dec_t a)    { return (a.coef > 0) - (a.coef < 0); }
static inline int ref_dec_is_zero(ref_dec_t a) { return a.coef == 0; }

/* drop trailing zeros: 1.500 -> 1.5, 0.00 -> 0 */
ref_dec_t ref_dec_normalize(ref_dec_t a);

/*
 * String form: [+-]digits[.digits], no exponent, no spaces.
 * The scale is the number of decimals written: "1.50" -> {150, 2}.
 * ref_dec_to_str always writes exactly `scale` decimals, so
 * ref_dec_from_str(ref_dec_to_str(x)) gives back the same coef and scale.
 * ref_dec_to_str returns the string length (without NUL).
 */
int ref_dec_from_str(ref_dec_t *r, const char *s);
int ref_dec_from_strn(ref_dec_t *r, const char *s, size_t len);
int ref_dec_to_str(char *buf, size_t size, ref_dec_t a);

const char *ref_dec_strerror(int err);

/* ---- inline fast paths: same scale is the common case ---- */

int ref_dec_add_slow(ref_dec_t *r, ref_dec_t a, ref_dec_t b);
int ref_dec_sub_slow(ref_dec_t *r, ref_dec_t a, ref_dec_t b);
int ref_dec_cmp_slow(ref_dec_t a, ref_dec_t b);

static inline int ref_dec_add(ref_dec_t *r, ref_dec_t a, ref_dec_t b)
{
    int64_t c;
    if (a.scale != b.scale)
        return ref_dec_add_slow(r, a, b);
    if (__builtin_add_overflow(a.coef, b.coef, &c))
        return REF_DEC_EOVERFLOW;
    r->coef = c;
    r->scale = a.scale;
    return REF_DEC_OK;
}

static inline int ref_dec_sub(ref_dec_t *r, ref_dec_t a, ref_dec_t b)
{
    int64_t c;
    if (a.scale != b.scale)
        return ref_dec_sub_slow(r, a, b);
    if (__builtin_sub_overflow(a.coef, b.coef, &c))
        return REF_DEC_EOVERFLOW;
    r->coef = c;
    r->scale = a.scale;
    return REF_DEC_OK;
}

static inline int ref_dec_cmp(ref_dec_t a, ref_dec_t b)
{
    if (a.scale != b.scale)
        return ref_dec_cmp_slow(a, b);
    return (a.coef > b.coef) - (a.coef < b.coef);
}

#ifdef __cplusplus
}
#endif

#endif
