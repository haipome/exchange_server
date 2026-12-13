/*
 * dec - small fixed-point decimal on int64
 *
 * value = coef / 10^scale, scale in 0..18.
 *
 * dec_t is a plain value type: two int64, 16 bytes, no padding, no malloc.
 * Safe to copy, embed and memcpy. It can be stored or sent as it is (host
 * byte order); check data from outside with dec_valid() before using it.
 * Functions return 0 (or a positive length) on success and a negative
 * DEC_E* code on failure. On failure the output is left untouched.
 *
 * Requires GCC or Clang (__int128, __builtin_*_overflow).
 */
#ifndef _UT_DEC_H_
#define _UT_DEC_H_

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
    DEC_EPRECISION  = -4,       /* string has more than 18 significant decimals */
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
 * Is scale in 0..18? Every function below expects valid inputs, so call
 * this on any dec_t that was read from a file, a message or shared memory.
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
 * String form: [+-]digits[.digits], no exponent, no spaces.
 * The scale is the number of decimals written: "1.50" -> {150, 2}.
 * dec_to_str always writes exactly `scale` decimals, so
 * dec_from_str(dec_to_str(x)) gives back the same coef and scale.
 * dec_to_str returns the string length (without NUL).
 */
int dec_from_str(dec_t *r, const char *s);
int dec_from_strn(dec_t *r, const char *s, size_t len);
int dec_to_str(char *buf, size_t size, dec_t a);

/*
 * The string form of a, as dec_to_str writes it, for logs and messages:
 *
 *     log_info("price %s amount %s", dec_str(price), dec_str(amount));
 *
 * Thread safe: the text is in buffers of the calling thread, DEC_STR_RING
 * of them used in turn, so that as many calls can be the arguments of one
 * printf. The (DEC_STR_RING + 1)th call of a thread overwrites the first:
 * copy a string that has to last longer. "(invalid)" for a bad scale.
 */
#define DEC_STR_RING    8
const char *dec_str(dec_t a);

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

#ifdef __cplusplus
}
#endif

#endif
