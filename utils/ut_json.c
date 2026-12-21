/*
 * hijson - a small, clean JSON library for C.
 * See ut_json.h for the API. Copied from github.com/haipome/hijson at 5901df7.
 */

#include "ut_json.h"

#include <errno.h>
#include <float.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(JSON_MALLOC) != defined(JSON_REALLOC) || defined(JSON_MALLOC) != defined(JSON_FREE)
#error "define JSON_MALLOC, JSON_REALLOC and JSON_FREE together, or none of them"
#endif
#ifndef JSON_MALLOC
#define JSON_MALLOC  malloc
#define JSON_REALLOC realloc
#define JSON_FREE    free
#endif

/*
 * What is not in C99, in one place. Each of these has a form in plain C
 * that does the same, used where the other is not to be had, and
 * everywhere when JSON_PLAIN_C is defined: the code is then the same, only
 * slower.
 *
 * JSON_NOINLINE keeps a rarely used path out of the function that calls it,
 * so that the common path stays short; JSON_INLINE puts a few short
 * functions into it for certain, which a compiler does not always do by
 * itself; LIKELY and UNLIKELY say which way a test mostly goes, so that the
 * common way is laid out straight.
 *
 * COUNT_ZEROS says that the compiler can count the zero bits at either end
 * of a number, and WIDE_MUL that it multiplies two numbers of 64 bits into
 * one of 128. SSE2, which every x86-64 has, and NEON, which every 64-bit
 * ARM has, look at sixteen bytes at once: SIMD says that one of them is
 * there. SSSE3 adds a lookup of sixteen bytes in a table, which checks
 * UTF-8 sixteen bytes at a time; nearly every x86-64 has it, and the
 * library asks the processor before it uses it. LOW_BYTE_FIRST says that
 * the bytes of a number are in memory lowest first: several bytes of text
 * loaded as one number can then be taken apart with arithmetic, which is
 * done for digits and for UTF-8.
 */
#if defined(__GNUC__) && !defined(JSON_PLAIN_C)
#define JSON_NOINLINE __attribute__((noinline))
#define JSON_INLINE   static inline __attribute__((always_inline))
#define JSON_UNUSED   __attribute__((unused))
#define LIKELY(x)     __builtin_expect(!!(x), 1)
#define UNLIKELY(x)   __builtin_expect(!!(x), 0)
#define COUNT_ZEROS   1
#ifdef __SIZEOF_INT128__
#define WIDE_MUL      1
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define LOW_BYTE_FIRST 1
#endif
#if defined(__SSE2__)
#include <emmintrin.h>
#define SSE2          1
#define SIMD          1
#if defined(__SSSE3__)
#include <tmmintrin.h>
#define UTF8_SIMD     1
#elif defined(__has_include)
#if __has_include(<tmmintrin.h>)
#include <tmmintrin.h>
#define UTF8_SIMD     1     /* used only once the processor says it has SSSE3 */
#endif
#endif
#elif defined(__aarch64__) && defined(__ARM_NEON) && defined(LOW_BYTE_FIRST)
#include <arm_neon.h>
#define NEON          1
#define SIMD          1
#define UTF8_SIMD     1
#endif
#else
#define JSON_NOINLINE
#define JSON_INLINE   static inline
#define JSON_UNUSED
#define LIKELY(x)     (x)
#define UNLIKELY(x)   (x)
#endif

/* ------------------------------------------------------------------------
 * Values
 *
 * struct json_val and its tag are described in hijson.h.
 * --------------------------------------------------------------------- */

/* The children of all containers live in a list of blocks. A block never
 * moves, so a container can point at its children as soon as it is closed. */
typedef struct json_block {
    struct json_block *next;
    size_t             cap;
    json_val           vals[];
} json_block;

/*
 * What json_parse() returns is the `root` member of one of these. The same
 * allocation holds, after the structure, the text when it belongs to the
 * library, and after the text the first block of values: a small text is
 * parsed with one call to malloc().
 */
typedef struct json_doc {
    json_val    root;       /* must stay first, json_free() casts it back */
    json_block *blocks;     /* the newest first; the last is the one that came with the document */
} json_doc;

/* The bytes that `n` bytes take when what follows them is aligned. */
#define ALIGNED(n) (((n) + 7) & ~(size_t)7)

/*
 * The size of the first block for a text of `len` bytes, of which `text`
 * bytes are in the allocation of the document. A text has about one value
 * for each eight bytes. The block gets no more than a small text needs, and
 * is cut where that keeps the whole allocation within 1032 bytes, which is
 * what the per-thread cache of glibc's malloc() serves.
 */
static size_t first_cap(size_t len, size_t text)
{
    const size_t cached = 1032 - sizeof(json_doc) - sizeof(json_block);
    size_t n = len / 8 + 4;

    if (n > 61)
        n = 61;
    if (text < cached && (cached - text) / sizeof(json_val) >= 8 && n > (cached - text) / sizeof(json_val))
        n = (cached - text) / sizeof(json_val);
    return n;
}

/* The size of a document with `text` bytes of text in it, a multiple of 8,
 * and a first block of `cap` values. */
static size_t doc_size(size_t text, size_t cap)
{
    return sizeof(json_doc) + text + sizeof(json_block) + cap * sizeof(json_val);
}

/* Set up the first block of `doc`, behind `text` bytes of text. */
static void doc_init(json_doc *doc, size_t text, size_t cap)
{
    doc->blocks = (json_block *)(void *)((char *)(doc + 1) + text);
    doc->blocks->next = NULL;
    doc->blocks->cap = cap;
}

/* Free the blocks from `b` on, but for the last one, which belongs to the
 * allocation of the document. */
static void free_blocks(json_block *b)
{
    while (b->next != NULL) {
        json_block *next = b->next;
        JSON_FREE(b);
        b = next;
    }
}

static unsigned kind_of(const json_val *v)
{
    return (unsigned)(v->tag & JSON_TAG_KIND);
}

JSON_INLINE size_t len_of(const json_val *v)
{
    return (size_t)(v->tag >> JSON_TAG_LEN_SHIFT);
}

JSON_INLINE uint64_t make_tag(unsigned kind, size_t len)
{
    return kind | (uint64_t)len << JSON_TAG_LEN_SHIFT;
}

/* ------------------------------------------------------------------------
 * Text helpers shared by the parser and the writer
 * --------------------------------------------------------------------- */

/* Bytes that end a run of plain characters inside a string: control
 * characters, '"', '\\' and everything outside ASCII. */
static const unsigned char special[256] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,     /* 0x00 */
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,     /* 0x10 */
    0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x20, '"' */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x30 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x40 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0,     /* 0x50, '\\' */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x60 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x70 */
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,     /* 0x80 */
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1
};

/*
 * Whether one of the eight bytes of `w` is special, found without looking
 * at them one by one. Each term sets the high bit of a byte that is outside
 * ASCII, below 0x20, a '"' or a '\\'. A borrow may also set it in the byte
 * above such a one, which does not change the answer.
 */
JSON_UNUSED  /* where SIMD takes sixteen bytes instead */
JSON_INLINE bool word_has_special(uint64_t w)
{
    const uint64_t ones = 0x0101010101010101ull, high = 0x8080808080808080ull;
    uint64_t quote = w ^ 0x2222222222222222ull;     /* a zero byte where a '"' was */
    uint64_t slash = w ^ 0x5c5c5c5c5c5c5c5cull;

    return ((w | ((w & ~high) - 0x2020202020202020ull) |
             ((quote - ones) & ~quote) | ((slash - ones) & ~slash)) & high) != 0;
}

JSON_INLINE bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

#ifdef SIMD
/*
 * Sixteen bytes at a time. Each function returns a mask with a mark for
 * every byte that it looks for, the lowest for the first byte: one bit a
 * byte with SSE2, four with NEON, which has no instruction that gathers one
 * bit of each byte. The type `marks` is as wide as that needs: 32 bits with
 * SSE2, where a wider one costs an instruction in every loop, 64 with NEON.
 * first_marked() turns the lowest mark into the place of its byte, 0 to 15.
 */
#ifdef SSE2
#define MARK_BITS 0     /* log2 of the bits for a byte */
typedef unsigned marks;     /* sixteen bits: a wider type costs an instruction */

/* The bytes that special[] marks: '"', '\\' and those below 0x20 or
 * outside ASCII, which as signed bytes are all below a space. */
JSON_INLINE marks special_marks(const char *p)
{
    __m128i v = _mm_loadu_si128((const __m128i *)(const void *)p);
    __m128i m = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, _mm_set1_epi8('"')),
                                          _mm_cmpeq_epi8(v, _mm_set1_epi8('\\'))),
                             _mm_cmplt_epi8(v, _mm_set1_epi8(' ')));

    return (unsigned)_mm_movemask_epi8(m);
}

/* The bytes that are not spaces. Only skip_ws_slow() needs it, with SSE2. */
JSON_INLINE marks other_than_space(const char *p)
{
    __m128i v = _mm_loadu_si128((const __m128i *)(const void *)p);

    return (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8(' '))) ^ 0xffff;
}

JSON_INLINE unsigned first_marked(marks m)
{
    return (unsigned)__builtin_ctz(m);
}
#else
#define MARK_BITS 2
typedef uint64_t marks;     /* four bits a byte */

/* A byte of all ones or all zeros for each byte, to four bits each: the
 * narrowing shift takes the high half of one byte and the low half of the
 * next. */
JSON_INLINE uint64_t neon_marks(uint8x16_t m)
{
    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
}

JSON_INLINE marks special_marks(const char *p)
{
    uint8x16_t v = vld1q_u8((const uint8_t *)(const void *)p);
    uint8x16_t m = vorrq_u8(vorrq_u8(vceqq_u8(v, vdupq_n_u8('"')), vceqq_u8(v, vdupq_n_u8('\\'))),
                            vcltq_s8(vreinterpretq_s8_u8(v), vdupq_n_s8(' ')));

    return neon_marks(m);
}

JSON_INLINE unsigned first_marked(marks m)
{
    return (unsigned)__builtin_ctzll(m) >> MARK_BITS;
}
#endif
#endif

/* The first byte from `p` on that special[] marks, or `end`. Unlike
 * scan_plain() this stops at `end`, for text that need not end with a NUL.
 * Escapes often come close together: the first few bytes are looked at one
 * by one, which costs less than a look at sixteen when one of them is it. */
#ifndef FIND_SPECIAL_FIRST
#define FIND_SPECIAL_FIRST 2
#endif
JSON_INLINE const char *find_special(const char *p, const char *end)
{
    const char *first = end - p > FIND_SPECIAL_FIRST ? p + FIND_SPECIAL_FIRST : end;

    for (; p < first; p++) {
        if (special[(unsigned char)*p])
            return p;
    }
#ifdef SIMD
    for (; end - p >= 16; p += 16) {
        marks found = special_marks(p);

        if (found != 0)
            return p + first_marked(found);
    }
#endif
    while (p < end && !special[(unsigned char)*p])
        p++;
    return p;
}

/* The powers of ten that a double represents exactly. */
static const double powers_of_ten[] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

/* 2^53: every integer up to here is an exact double. */
#define EXACT_INT_MAX 9007199254740992.0

/*
 * The short ways to read and to write a real count on arithmetic that is
 * done in the precision of a double and exactly as it is written. It is
 * not where intermediate results are wider (x87), nor under -ffast-math.
 * There such a real is worked out with integers, like the longer ones.
 */
#ifdef __FAST_MATH__
#define EXACT_MATH 0
#else
#define EXACT_MATH (FLT_EVAL_METHOD == 0)
#endif

/* isfinite() read from the bits, because -ffast-math lets a compiler take
 * the answer for granted. */
static bool is_finite(double d)
{
    uint64_t bits;

    memcpy(&bits, &d, sizeof(bits));
    return (bits >> 52 & 0x7ff) != 0x7ff;
}

/*
 * Reals, from decimal digits to a double. A number of up to 15 digits with
 * a small power of ten takes one multiplication or division of doubles (see
 * parse_number_tail()). The others are worked out here with integers, and
 * the few that cannot be settled this way go to strtod().
 */

/*
 * The powers of ten from 10^POW10_FIRST to 10^POW10_LAST, each as its first
 * 128 bits, higher half first: the row of 10^e holds the number t with
 * 2^127 <= t < 2^128 and t * 2^s <= 10^e < (t + 1) * 2^s for some s.
 * Nothing is rounded. The table is long, and is the last thing in this
 * file; tests/pow10_table.py prints it and tests/test_index.c checks every
 * row of it.
 */
#define POW10_FIRST (-342)
#define POW10_LAST  324
static const uint64_t pow10_bits[POW10_LAST - POW10_FIRST + 1][2];

/* The 128 bits of a * b: the higher half is returned, the lower stored. */
JSON_INLINE uint64_t mul_wide(uint64_t a, uint64_t b, uint64_t *low)
{
#ifdef WIDE_MUL
    __uint128_t p = (__uint128_t)a * b;

    *low = (uint64_t)p;
    return (uint64_t)(p >> 64);
#else
    /* by halves of 32 bits, as on paper */
    uint64_t a0 = (uint32_t)a, a1 = a >> 32, b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t mid = a1 * b0 + (a0 * b0 >> 32) + (uint32_t)(a0 * b1);

    *low = mid << 32 | (uint32_t)(a0 * b0);
    return a1 * b1 + (mid >> 32) + (a0 * b1 >> 32);
#endif
}

/* The number of zero bits above the first one bit of `x`, which is not 0. */
JSON_INLINE unsigned leading_zeros(uint64_t x)
{
#ifdef COUNT_ZEROS
    return (unsigned)__builtin_clzll(x);
#else
    unsigned n = 0;

    if (!(x >> 32))
        n += 32, x <<= 32;
    for (; !(x >> 63); x <<= 1)
        n++;
    return n;
#endif
}

/* floor(e * log2(10)), which is the power of two that goes with the first
 * bit of 10^e. 217706 / 2^16 is close enough to log2(10) for every e of the
 * table. A multiple of 2^16 keeps the number that is shifted above zero:
 * C does not say what >> does to a negative one. */
JSON_INLINE long log2_pow10(long e)
{
    return ((217706 * e + (1200L << 16)) >> 16) - 1200;
}

JSON_INLINE double double_of_bits(uint64_t bits)
{
    double d;

    memcpy(&d, &bits, sizeof(d));
    return d;
}

/*
 * The double nearest to w * 10^q, a tie going to the even one, by the
 * algorithm of Eisel and Lemire (D. Lemire, "Number Parsing at a Gigabyte
 * per Second", 2021). Returns false when the algorithm cannot tell, which
 * is very rare: the caller then asks strtod().
 *
 * w is shifted up until its first bit is set, and multiplied by the first
 * bits of 10^q. The first 53 bits of the product are the bits of the
 * double, and the one after them says which way to round. The power of ten
 * was cut after 128 bits, so the product is a little below the true one.
 * That cannot change those 54 bits unless every bit below them is a one,
 * and this is what is looked at, in two steps:
 *
 * - The product with the higher half of the power is short by less than
 *   one unit of its own higher half. Nine bits of that half lie below the
 *   54: unless they are all ones, nothing carries into the 54. When they
 *   are, the lower half of the power is taken in as well.
 * - When the lower half of the product is all ones after that, what was cut
 *   from the power could still carry all the way: the answer is "cannot
 *   tell". There are two ranges where nothing was cut. From 10^0 to 10^55
 *   the 128 bits are the whole power. From 10^-27 to 10^-1 the product is a
 *   division by 5^-q, which fits in 64 bits, and a reciprocal of 128 bits
 *   that is rounded up gives such a division exactly: one is added to the
 *   row, which is rounded down.
 */
static bool decimal_to_double(uint64_t w, long q, double *out)
{
    const uint64_t hidden = (uint64_t)1 << 52;  /* the first of the 53 bits, which is not stored */
    const uint64_t *row;
    uint64_t hi, lo, more, unused, m;
    unsigned lz, up, shift;
    long e;     /* the exponent as a double stores it, 1 to 2046 */

    *out = 0;
    if (w == 0 || q < POW10_FIRST)  /* 2^64 * 10^-343 is less than half the smallest double */
        return true;
    if (q > 308) {      /* 10^309 is above the largest double */
        *out = double_of_bits((uint64_t)0x7ff << 52);
        return true;
    }
    lz = leading_zeros(w);
    w <<= lz;
    row = pow10_bits[q - POW10_FIRST];
    hi = mul_wide(w, row[0], &lo);
    if ((hi & 0x1ff) == 0x1ff) {
        more = mul_wide(w, row[1] + (q >= -27 && q < 0), &unused);
        lo += more;
        hi += lo < more;
    }
    if (lo == UINT64_MAX && (q < -27 || q > 55))
        return false;

    /* The first bit of the product is in its highest place or in the one
     * below. From there, 54 bits: the 53 of the double and one to round. */
    up = (unsigned)(hi >> 63);
    shift = up + 9;
    m = hi >> shift;
    e = log2_pow10(q) + (long)up - (long)lz + 63 + 1023;

    if (e <= 0) {
        /* Below the smallest normal double the bits are fewer: 1 - e of
         * them fall off the end. The stored exponent is 0, unless rounding
         * up reaches the smallest normal double, and then `hidden` is the
         * very bit that says so. */
        m = 1 - e < 64 ? m >> (1 - e) : 0;
        *out = double_of_bits((m + (m & 1)) >> 1);
        return true;
    }
    /*
     * A tie: the number is exactly halfway between two doubles, and the
     * even one is wanted. That takes a power of five small enough to leave
     * room for it (q from -4 to 23), and then the product is exact: its
     * lower half is 0, or 1 from the reciprocal that was rounded up, and
     * the bits of the higher half below the 54 are all zero. Clearing the
     * last bit makes the rounding below go down.
     */
    if (lo <= 1 && q >= -4 && q <= 23 && (m & 3) == 1 && m << shift == hi)
        m &= ~(uint64_t)1;
    m = (m + (m & 1)) >> 1;
    if (m >= hidden << 1) {     /* rounding up took it past 53 bits */
        m = hidden;
        e++;
    }
    if (e >= 0x7ff) {           /* above the largest double */
        *out = double_of_bits((uint64_t)0x7ff << 52);
        return true;
    }
    *out = double_of_bits((m & ~hidden) | (uint64_t)e << 52);
    return true;
}

/*
 * The same for a number with more digits than 64 bits hold: [s, end) is its
 * digits, with a point somewhere, and `scale` the power of ten that goes
 * with all of them. With w its first 19 digits that count, the number lies
 * between w and w + 1 times a power of ten. When both ends give the same
 * double, that is the one.
 */
static bool long_decimal_to_double(const char *s, const char *end, long scale, double *out)
{
    uint64_t w = 0;
    int kept = 0;
    bool cut = false;   /* a digit other than 0 was left out */
    double above;

    for (; s < end; s++) {
        if (*s == '.')
            continue;
        if (kept < 19) {
            w = w * 10 + (unsigned)(*s - '0');
            kept += w != 0;     /* zeros in front do not count */
        } else {
            scale++;
            cut |= *s != '0';
        }
    }
    if (!decimal_to_double(w, scale, out))
        return false;
    return !cut || (decimal_to_double(w + 1, scale, &above) && above == *out);
}

/*
 * Decode the multi-byte UTF-8 sequence at `s`. Returns its length (2 to 4)
 * and stores the code point in `cp` unless it is NULL. Returns 0 if the
 * sequence is truncated, overlong, a surrogate or above U+10FFFF.
 *
 * A continuation byte is 10xxxxxx, so after ^ 0x80 it is below 0x40.
 */
static inline int utf8_decode(const char *s, const char *end, uint32_t *cp)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t left = (size_t)(end - s);
    uint32_t c = p[0];
    uint32_t b1, b2, b3;
    int n;

    if (c >= 0xe0 && c < 0xf0 && left >= 3) {
        b1 = p[1] ^ 0x80, b2 = p[2] ^ 0x80;
        c = (c & 0x0f) << 12 | b1 << 6 | b2;
        if ((b1 | b2) >= 0x40 || c < 0x800 || (c >= 0xd800 && c <= 0xdfff))
            return 0;
        n = 3;
    } else if (c >= 0xc2 && c < 0xe0 && left >= 2) {
        b1 = p[1] ^ 0x80;
        c = (c & 0x1f) << 6 | b1;
        if (b1 >= 0x40)
            return 0;
        n = 2;
    } else if (c >= 0xf0 && c < 0xf5 && left >= 4) {
        b1 = p[1] ^ 0x80, b2 = p[2] ^ 0x80, b3 = p[3] ^ 0x80;
        c = (c & 0x07) << 18 | b1 << 12 | b2 << 6 | b3;
        if ((b1 | b2 | b3) >= 0x40 || c < 0x10000 || c > 0x10ffff)
            return 0;
        n = 4;
    } else {
        return 0;
    }

    if (cp != NULL)
        *cp = c;
    return n;
}

/*
 * The length of the character at `s`, or 0 if it is not valid UTF-8: what
 * utf8_decode() returns, without the code point. Most text outside ASCII is
 * made of characters of two and three bytes, and for those four bytes are
 * loaded as one number and tested together. For three bytes, 1110xxxx
 * 10xxxxxx 10xxxxxx: the bits that say so must be as they are here; the
 * four low bits of the first byte and bit 5 of the second must not all be
 * zero, which would be a character that fits in two bytes; and they must not
 * be 1101 and 1, which is a surrogate. For two bytes, 110xxxxx 10xxxxxx,
 * with a first byte of at least 0xc2.
 */
JSON_INLINE int utf8_len(const char *s, const char *end)
{
#ifdef LOW_BYTE_FIRST
    if (end - s >= 4) {
        uint32_t v;

        memcpy(&v, s, 4);
        if ((v & 0x00c0c0f0) == 0x008080e0 && (v & 0x200f) != 0 && (v & 0x200f) != 0x200d)
            return 3;
        if ((v & 0xc0e0) == 0x80c0 && (v & 0x1e) != 0)
            return 2;
    }
#endif
    return utf8_decode(s, end, NULL);
}

#ifdef UTF8_SIMD
/*
 * UTF-8 sixteen bytes at a time, by the method of Keiser and Lemire
 * ("Validating UTF-8 in less than one instruction per byte", 2021), as
 * simdjson does it. Each byte is looked at with the one before it: three
 * tables, looked up by the high and low four bits of the byte before and by
 * the high four bits of the byte itself, each give the errors that their
 * part allows, and an error is one that all three allow. A byte two or
 * three places after the first of a character of three or four bytes must
 * be a continuation, which the tables cannot see: that is checked apart.
 */
enum {
    TOO_SHORT = 1 << 0,     /* 11______ 0_______ or 11______ 11______ */
    TOO_LONG = 1 << 1,      /* 0_______ 10______ */
    OVERLONG_3 = 1 << 2,    /* 11100000 100_____ */
    TOO_LARGE = 1 << 3,     /* 11110100 1001____ and above */
    SURROGATE = 1 << 4,     /* 11101101 101_____ */
    OVERLONG_2 = 1 << 5,    /* 1100000_ 10______ */
    TOO_LARGE_1000 = 1 << 6,    /* 11110101 1000____ and above */
    OVERLONG_4 = 1 << 6,    /* 11110000 1000____ */
    TWO_CONTS = 1 << 7,     /* 10______ 10______ */
    CARRY = TOO_SHORT | TOO_LONG | TWO_CONTS
};

static const uint8_t utf8_byte_1_high[16] = {
    TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG,
    TWO_CONTS, TWO_CONTS, TWO_CONTS, TWO_CONTS,
    TOO_SHORT | OVERLONG_2,
    TOO_SHORT,
    TOO_SHORT | OVERLONG_3 | SURROGATE,
    TOO_SHORT | TOO_LARGE | TOO_LARGE_1000 | OVERLONG_4
};

static const uint8_t utf8_byte_1_low[16] = {
    CARRY | OVERLONG_3 | OVERLONG_2 | OVERLONG_4,
    CARRY | OVERLONG_2,
    CARRY,
    CARRY,
    CARRY | TOO_LARGE,
    CARRY | TOO_LARGE | TOO_LARGE_1000,
    CARRY | TOO_LARGE | TOO_LARGE_1000,
    CARRY | TOO_LARGE | TOO_LARGE_1000,
    CARRY | TOO_LARGE | TOO_LARGE_1000,
    CARRY | TOO_LARGE | TOO_LARGE_1000,
    CARRY | TOO_LARGE | TOO_LARGE_1000,
    CARRY | TOO_LARGE | TOO_LARGE_1000,
    CARRY | TOO_LARGE | TOO_LARGE_1000,
    CARRY | TOO_LARGE | TOO_LARGE_1000 | SURROGATE,
    CARRY | TOO_LARGE | TOO_LARGE_1000,
    CARRY | TOO_LARGE | TOO_LARGE_1000
};

static const uint8_t utf8_byte_2_high[16] = {
    TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT,
    TOO_LONG | OVERLONG_2 | TWO_CONTS | OVERLONG_3 | TOO_LARGE_1000 | OVERLONG_4,
    TOO_LONG | OVERLONG_2 | TWO_CONTS | OVERLONG_3 | TOO_LARGE,
    TOO_LONG | OVERLONG_2 | TWO_CONTS | SURROGATE | TOO_LARGE,
    TOO_LONG | OVERLONG_2 | TWO_CONTS | SURROGATE | TOO_LARGE,
    TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT
};

/* The operations, for SSSE3 and NEON alike. V_BEFORE(cur, prev, n) is the
 * sixteen bytes that begin n bytes before `cur`. */
#ifdef SSE2
typedef __m128i u8x16;
#define V_LOAD(p)              _mm_loadu_si128((const __m128i *)(const void *)(p))
#define V_SET(c)               _mm_set1_epi8((char)(c))
#define V_OR(a, b)             _mm_or_si128(a, b)
#define V_AND(a, b)            _mm_and_si128(a, b)
#define V_XOR(a, b)            _mm_xor_si128(a, b)
#define V_EQ(a, b)             _mm_cmpeq_epi8(a, b)
#define V_SUBS(a, b)           _mm_subs_epu8(a, b)
#define V_HIGH4(a)             _mm_and_si128(_mm_srli_epi16(a, 4), V_SET(0x0f))
#define V_LOOKUP(table, i)     _mm_shuffle_epi8(table, i)
#define V_BEFORE(cur, prev, n) _mm_alignr_epi8(cur, prev, 16 - (n))
#define V_ANY(a)               (_mm_movemask_epi8(_mm_cmpeq_epi8(a, _mm_setzero_si128())) != 0xffff)
#define UTF8_TARGET            __attribute__((target("ssse3")))
#else
typedef uint8x16_t u8x16;
#define V_LOAD(p)              vld1q_u8((const uint8_t *)(const void *)(p))
#define V_SET(c)               vdupq_n_u8((uint8_t)(c))
#define V_OR(a, b)             vorrq_u8(a, b)
#define V_AND(a, b)            vandq_u8(a, b)
#define V_XOR(a, b)            veorq_u8(a, b)
#define V_EQ(a, b)             vceqq_u8(a, b)
#define V_SUBS(a, b)           vqsubq_u8(a, b)
#define V_HIGH4(a)             vshrq_n_u8(a, 4)
#define V_LOOKUP(table, i)     vqtbl1q_u8(table, i)
#define V_BEFORE(cur, prev, n) vextq_u8(prev, cur, 16 - (n))
#define V_ANY(a)               (vmaxvq_u8(a) != 0)
#define UTF8_TARGET
#endif

/*
 * From `p`, where a character begins, how far the text is valid UTF-8 and
 * free of '"', '\\' and control characters, in steps of sixteen bytes, up
 * to the end of a whole character. Where it stops, the caller goes on byte
 * by byte, and finds there whatever made it stop, an error included.
 */
UTF8_TARGET
static const char *utf8_run_simd(const char *p, const char *end)
{
    const u8x16 byte_1_high = V_LOAD(utf8_byte_1_high), byte_1_low = V_LOAD(utf8_byte_1_low);
    const u8x16 byte_2_high = V_LOAD(utf8_byte_2_high);
    u8x16 prev = V_SET(0);      /* as if ASCII came before */
    const char *start = p;

    for (; end - p >= 16; p += 16) {
        u8x16 in = V_LOAD(p);
        u8x16 prev1 = V_BEFORE(in, prev, 1);
        u8x16 stop = V_OR(V_OR(V_EQ(in, V_SET('"')), V_EQ(in, V_SET('\\'))),
                          V_EQ(V_SUBS(in, V_SET(0x1f)), V_SET(0)));
        u8x16 error = V_AND(V_AND(V_LOOKUP(byte_1_high, V_HIGH4(prev1)),
                                  V_LOOKUP(byte_1_low, V_AND(prev1, V_SET(0x0f)))),
                            V_LOOKUP(byte_2_high, V_HIGH4(in)));
        /* 0xe0 and above two bytes back, 0xf0 and above three bytes back */
        u8x16 must_continue = V_AND(V_OR(V_SUBS(V_BEFORE(in, prev, 2), V_SET(0xe0 - 0x80)),
                                         V_SUBS(V_BEFORE(in, prev, 3), V_SET(0xf0 - 0x80))),
                                    V_SET(0x80));

        if (V_ANY(V_OR(stop, V_XOR(error, must_continue))))
            break;
        prev = in;
    }
    /* The bytes before `p` passed. A character that begins in the last
     * three of them goes on after them, and is left to the caller. */
    if (p != start) {
        if ((unsigned char)p[-1] >= 0xc0)
            return p - 1;
        if ((unsigned char)p[-2] >= 0xe0)
            return p - 2;
        if ((unsigned char)p[-3] >= 0xf0)
            return p - 3;
    }
    return p;
}

/* Whether utf8_run_simd() can run here: on x86 the processor is asked. */
JSON_INLINE bool utf8_simd_ok(void)
{
#if defined(NEON) || defined(__SSSE3__)
    return true;
#else
    return __builtin_cpu_supports("ssse3");
#endif
}
#endif

/* Whole valid characters from `p` on, sixteen bytes at a time where the
 * processor can, for the byte-by-byte check after it to take over. */
JSON_INLINE const char *utf8_run(const char *p, const char *end)
{
#ifdef UTF8_SIMD
    if (end - p >= 32 && utf8_simd_ok())
        return utf8_run_simd(p, end);
#endif
    (void)end;
    return p;
}

/*
 * When to try utf8_run() in a string. A look at sixteen bytes pays only
 * where the string goes on: most strings outside ASCII are a few words, and
 * in some text a quote, an escape or a control character comes every few
 * characters, which stops the look at once. So it is tried only once a
 * string has gone on for sixteen bytes, and then again sixteen bytes after
 * the last try; each try that gets nowhere doubles the wait, up to 512
 * bytes, and one that gets on brings it back to sixteen.
 */
typedef struct utf8_pace {
    const char *next;   /* where the next try may be made */
    size_t      wait;
} utf8_pace;

JSON_INLINE void utf8_pace_init(utf8_pace *pace, const char *start)
{
    pace->next = start + 16;
    pace->wait = 16;
}

/* utf8_run() from `p` if it is time to try, or `p`. */
JSON_INLINE const char *utf8_run_paced(utf8_pace *pace, const char *p, const char *end)
{
    const char *q;

    if (p < pace->next)
        return p;
    q = utf8_run(p, end);
    if (q != p)
        pace->wait = 16;
    else if (pace->wait < 512)
        pace->wait *= 2;
    pace->next = q + pace->wait;
    return q;
}

/* Encode `cp` as UTF-8 at `d`. Returns the number of bytes written. */
static int utf8_encode(char *d, uint32_t cp)
{
    if (cp < 0x80) {
        d[0] = (char)cp;
        return 1;
    } else if (cp < 0x800) {
        d[0] = (char)(0xc0 | cp >> 6);
        d[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    } else if (cp < 0x10000) {
        d[0] = (char)(0xe0 | cp >> 12);
        d[1] = (char)(0x80 | (cp >> 6 & 0x3f));
        d[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    } else {
        d[0] = (char)(0xf0 | cp >> 18);
        d[1] = (char)(0x80 | (cp >> 12 & 0x3f));
        d[2] = (char)(0x80 | (cp >> 6 & 0x3f));
        d[3] = (char)(0x80 | (cp & 0x3f));
        return 4;
    }
}

/* ------------------------------------------------------------------------
 * Parser
 *
 * The text is modified in place: strings are unescaped and NUL-terminated
 * where they stand, so a string value is just a pointer into the text.
 *
 * The byte after the text is always NUL: json_parse() puts it there and
 * json_parse_inplace() requires it. The grammar accepts a NUL nowhere, so
 * the loops that scan the text stop there by themselves and do not compare
 * against the end. `end` only tells the end of the input from a NUL inside
 * it, and bounds the few places that look several bytes ahead.
 *
 * Finished values are pushed on a stack. When a container closes, its
 * children are moved from the stack to a block, where they stay together
 * for good.
 *
 * One function, parse_text(), reads everything that is common: it keeps the
 * position in the text and on the stack in variables of its own, and calls
 * nothing for a short string, a short integer or a container. What is rare
 * or long is done by the functions before it.
 * --------------------------------------------------------------------- */

typedef struct parser {
    char       *end;
    char       *begin;
    char       *line_start;
    size_t      line;
    uint32_t    flags;
    char       *term;       /* where the NUL of the last raw number belongs */
    json_val   *stack;
    json_val   *stack_first;    /* where the stack started, not to be freed */
    json_val   *stack_end;      /* the end of its room */
    json_block *block;      /* the block being filled, head of the list */
    size_t      block_len;  /* values used in it */
    size_t      block_cap;  /* size of the last block of regular size */
    char       *pos;        /* where the error is */
    int         code;
    const char *msg;
} parser;

/* Record an error at `pos`. Always returns false. */
static bool fail_at(parser *ps, char *pos, int code, const char *msg)
{
    ps->pos = pos;
    ps->code = code;
    ps->msg = msg;
    return false;
}

/* Fail because the character at `pos` is not what the grammar wants. */
static bool fail_unexpected(parser *ps, char *pos, const char *msg)
{
    return fail_at(ps, pos, JSON_ERR_SYNTAX, pos == ps->end ? "unexpected end of input" : msg);
}

/* Whitespace that is more than one space. Returns where it ends. */
static char *skip_ws_slow(parser *ps, char *p)
{
    for (;;) {
#ifdef SSE2
        /* indentation: the spaces among the next sixteen bytes, at once. Not
         * with NEON: a mask takes longer to reach a register there, and with
         * the short runs of most texts the loop below is faster. */
        while (ps->end - p >= 16) {
            marks other = other_than_space(p);

            if (other != 0) {
                p += first_marked(other);
                break;
            }
            p += 16;
        }
#else
        while (ps->end - p >= 8 && memcmp(p, "        ", 8) == 0)
            p += 8;     /* indentation */
#endif
        while (*p == ' ')
            p++;
        if (*p == '\n') {
            ps->line++;
            ps->line_start = ++p;
        } else if (*p == '\t' || *p == '\r') {
            p++;
        } else {
            break;
        }
    }
    return p;
}

/* Skip whitespace. Most places have none, or the one space that many texts
 * have after a ':' and a ',', and those are passed without a call. */
#define SKIP_WS(cur)                                        \
    do {                                                    \
        if (*(cur) == ' ')                                  \
            (cur)++;                                        \
        if ((unsigned char)*(cur) <= ' ')                   \
            (cur) = skip_ws_slow(ps, (cur));                \
    } while (0)

/* The stack starts in a buffer of doc_parse() and moves to the heap when
 * that is full. `*sp`, a place on it, moves with it. `pos` is where the
 * text has been read to, for the error. */
static bool grow_stack(parser *ps, json_val **sp, char *pos)
{
    size_t len = (size_t)(*sp - ps->stack);
    size_t cap = (size_t)(ps->stack_end - ps->stack) * 2;
    json_val *p = NULL;

    if (cap <= SIZE_MAX / sizeof(json_val))     /* the size in bytes fits */
        p = JSON_MALLOC(cap * sizeof(json_val));
    if (p == NULL)
        return fail_at(ps, pos, JSON_ERR_NOMEM, "out of memory");
    memcpy(p, ps->stack, len * sizeof(json_val));
    if (ps->stack != ps->stack_first)
        JSON_FREE(ps->stack);
    ps->stack = p;
    ps->stack_end = p + cap;
    *sp = p + len;
    return true;
}

/*
 * Room for `n` values that stay together. When the block that came with the
 * document is full, the next one takes 1 KB with its header, which is small
 * enough for the per-thread cache of glibc's malloc(), and each new block
 * is twice as large as the last one. A container too large even for that
 * gets a block of its own size, which does not count in the doubling.
 */
static json_val *alloc_vals(parser *ps, size_t n)
{
    enum { FIRST = (1024 - sizeof(json_block)) / sizeof(json_val) };
    json_block *b = ps->block;
    json_val *vals;

    if (b->cap - ps->block_len < n) {
        size_t cap = ps->block_cap ? ps->block_cap * 2 : FIRST;

        if (n > cap)
            cap = n;
        else
            ps->block_cap = cap;
        b = NULL;
        if (cap <= (SIZE_MAX - sizeof(*b)) / sizeof(json_val))
            b = JSON_MALLOC(sizeof(*b) + cap * sizeof(json_val));
        if (b == NULL)
            return NULL;
        b->next = ps->block;
        b->cap = cap;
        ps->block = b;
        ps->block_len = 0;
    }
    vals = b->vals + ps->block_len;
    ps->block_len += n;
    return vals;
}

/* A raw number is terminated by overwriting the byte that follows it, which
 * is only safe once the parser has moved past that byte. */
static void terminate_raw(parser *ps)
{
    if (ps->term != NULL) {
        *ps->term = '\0';
        ps->term = NULL;
    }
}

/*
 * The first special byte from `p` on. Sixteen bytes are looked at one after
 * the other, without the bookkeeping of a loop: most keys and many strings
 * end there, and nothing is faster for those. A string that goes on is
 * taken sixteen bytes at a time where the processor has instructions for
 * it (SSE2 or NEON), and eight at a time elsewhere.
 * Nothing is read past the NUL that ends the text, which is special: one
 * byte is read only after those before it, and more only where `end` allows.
 */
JSON_INLINE char *scan_plain(char *p, const char *end)
{
#define AT(i) if (special[(unsigned char)p[i]]) return p + (i);
    AT(0) AT(1) AT(2) AT(3) AT(4) AT(5) AT(6) AT(7)
    AT(8) AT(9) AT(10) AT(11) AT(12) AT(13) AT(14) AT(15)
#undef AT
    p += 16;
#ifdef SIMD
    for (; end - p >= 16; p += 16) {
        marks found = special_marks(p);

        if (found != 0)
            return p + first_marked(found);
    }
#else
    for (; end - p >= 8; p += 8) {
        uint64_t word;

        memcpy(&word, p, 8);
        if (word_has_special(word))
            break;
    }
#endif
    while (!special[(unsigned char)*p])
        p++;
    return p;
}

/* Read 4 hex digits. */
static bool parse_hex4(const char *p, const char *end, uint32_t *out)
{
    uint32_t v = 0;
    int i;

    if (end - p < 4)
        return false;
    for (i = 0; i < 4; i++) {
        char c = p[i];
        if (is_digit(c))
            v = v << 4 | (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')
            v = v << 4 | (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            v = v << 4 | (uint32_t)(c - 'A' + 10);
        else
            return false;
    }
    *out = v;
    return true;
}

/* What a backslash and this character stand for, or 0 for the characters
 * that do not make an escape of two. */
static const char escaped[256] = {
    ['"'] = '"', ['\\'] = '\\', ['/'] = '/', ['b'] = '\b', ['f'] = '\f', ['n'] = '\n', ['r'] = '\r',
    ['t'] = '\t',
};

/*
 * Decode the \u escape at `p` (which points to the backslash) to `*dst` and
 * advance `*dst`. Returns the position after the sequence, or NULL on
 * error, which a backslash before anything else is. The output is never
 * longer than the input.
 */
static char *parse_escape(parser *ps, char *p, char **dst)
{
    uint32_t cp, lo;

    if (ps->end - p < 2) {
        fail_at(ps, ps->end, JSON_ERR_SYNTAX, "unterminated string");
        return NULL;
    }
    if (p[1] != 'u') {
        fail_at(ps, p, JSON_ERR_SYNTAX, "invalid escape");
        return NULL;
    }
    if (!parse_hex4(p + 2, ps->end, &cp)) {
        fail_at(ps, p, JSON_ERR_SYNTAX, "invalid \\u escape");
        return NULL;
    }
    if (cp >= 0xd800 && cp <= 0xdbff) {
        /* a high surrogate must be followed by a low one */
        if (ps->end - p < 12 || p[6] != '\\' || p[7] != 'u' ||
            !parse_hex4(p + 8, ps->end, &lo) || lo < 0xdc00 || lo > 0xdfff) {
            fail_at(ps, p, JSON_ERR_SYNTAX, "invalid surrogate pair");
            return NULL;
        }
        cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
        p += 6;
    } else if (cp >= 0xdc00 && cp <= 0xdfff) {
        fail_at(ps, p, JSON_ERR_SYNTAX, "invalid surrogate pair");
        return NULL;
    }
    *dst += utf8_encode(*dst, cp);
    return p + 6;
}

/* A string that is not plain ASCII up to its closing quote: `start` is its
 * first byte and `p` the first that is not plain. Returns the position
 * after the closing quote, or NULL. */
JSON_NOINLINE
static char *parse_string_slow(parser *ps, char *start, char *p, json_val *out)
{
    char *d = NULL;     /* write position, set by the first escape */
    utf8_pace pace;

    utf8_pace_init(&pace, start);

    for (;;) {
        char *run = p;  /* a stretch of text that is kept as it is */
        int n;

        /* Plain ASCII and whole characters outside ASCII belong to the
         * stretch. It ends at a quote, a backslash or a byte that is wrong. */
        for (;;) {
            p = scan_plain(p, ps->end);
            if ((unsigned char)*p < 0x80)
                break;
            while ((unsigned char)*p >= 0x80) {
                p = (char *)utf8_run_paced(&pace, p, ps->end);
                if ((unsigned char)*p < 0x80)
                    break;
                n = utf8_len(p, ps->end);
                if (n == 0) {
                    fail_at(ps, p, JSON_ERR_UTF8, "invalid UTF-8");
                    return NULL;
                }
                p += n;
            }
        }
        if (d != NULL) {
            /* The stretch moves down to where the last escape left room.
             * Between escapes it is mostly short, and is moved here. */
            size_t len = (size_t)(p - run);

            if (len <= 16) {
                size_t i;

                for (i = 0; i < len; i++)
                    d[i] = run[i];
            } else {
                memmove(d, run, len);
            }
            d += len;
        }

        if (*p == '"')
            break;
        if (*p != '\\') {
            fail_at(ps, p, JSON_ERR_SYNTAX, p == ps->end ? "unterminated string" :
                                           "control character in string");
            return NULL;
        }
        if (d == NULL)
            d = p;
        /* p[1] is there to read: at the worst it is the NUL after the text */
        if (escaped[(unsigned char)p[1]] != 0) {
            *d++ = escaped[(unsigned char)p[1]];
            p += 2;
        } else {
            p = parse_escape(ps, p, &d);
            if (p == NULL)
                return NULL;
        }
    }

    if (d == NULL) {
        d = p;
        out->tag = make_tag(JSON_TYPE_STR | JSON_TAG_PLAIN, (size_t)(d - start));
    } else {
        out->tag = make_tag(JSON_TYPE_STR, (size_t)(d - start));
    }
    *d = '\0';      /* overwrites the closing quote or something before it */
    out->u.str = start;
    return p + 1;
}

/*
 * Convert the number text [s, s + n) with strtod(). It follows the locale,
 * so the '.' is replaced by the decimal point of the locale, which is one
 * byte in most and more than one in some.
 */
static bool parse_real_slow(parser *ps, char *s, size_t n, double *out)
{
    const char *point = localeconv()->decimal_point;
    size_t plen = strlen(point);
    const char *dot = memchr(s, '.', n);
    size_t head = dot != NULL ? (size_t)(dot - s) : n;
    char tmp[64];
    char *buf = tmp;
    char *end;

    if (n + plen >= sizeof(tmp)) {
        buf = JSON_MALLOC(n + plen + 1);
        if (buf == NULL)
            return fail_at(ps, s + n, JSON_ERR_NOMEM, "out of memory");
    }
    memcpy(buf, s, head);
    if (dot != NULL) {
        memcpy(buf + head, point, plen);
        memcpy(buf + head + plen, dot + 1, n - head - 1);
        n = n - 1 + plen;
    }
    buf[n] = '\0';
    *out = strtod(buf, &end);
    if (end != buf + n)     /* a wrong value must not pass for a number */
        fail_at(ps, s, JSON_ERR_NUMBER, "number cannot be converted");
    if (buf != tmp)
        JSON_FREE(buf);
    return ps->code == JSON_OK;
}

/*
 * Eight digits at once: the bytes are loaded as one integer, checked to be
 * digits with two additions, and their value is worked out with three
 * multiplications. The arithmetic counts on the first digit being in the
 * lowest byte, so it is left out where bytes are in the other order, and
 * the digits are then read one by one.
 */
#ifdef LOW_BYTE_FIRST
JSON_INLINE bool eight_digits(const char *p, uint64_t *out)
{
    uint64_t v;

    memcpy(&v, p, 8);
    if (((v + 0x4646464646464646ull) | (v - 0x3030303030303030ull)) & 0x8080808080808080ull)
        return false;
    v -= 0x3030303030303030ull;
    v = v * 10 + (v >> 8);      /* pairs of digits, in every other byte */
    v = ((v & 0x000000ff000000ffull) * 0x000f424000000064ull +
         (v >> 16 & 0x000000ff000000ffull) * 0x0000271000000001ull) >> 32;
    *out = (uint32_t)v;
    return true;
}
#endif

/* Accumulate the digits of the number text [s, end) into `mant`, watching
 * for overflow. Returns false if they do not fit in 64 bits. */
static bool digits_fit(const char *s, const char *end, uint64_t *mant)
{
    uint64_t m = 0;

    for (; s < end; s++) {
        unsigned digit = (unsigned)(*s - '0');
        if (*s == '.')
            continue;
        if (m > (UINT64_MAX - digit) / 10)
            return false;
        m = m * 10 + digit;
    }
    *mant = m;
    return true;
}

/*
 * A number that is not just an integer of a few digits. `start` is its
 * first character; parse_text() has read the digits before the point, up to
 * `p`, into `mant`. Returns the position after the number, or NULL.
 */
JSON_NOINLINE
static char *parse_number_tail(parser *ps, char *start, char *p, uint64_t mant, json_val *out)
{
    bool neg = *start == '-';
    char *digits = start + neg;     /* the first digit */
    char *frac = NULL;      /* the first digit after the point */
    char *mant_end;         /* after the last digit, before any exponent */
    bool integer = true;
    bool exact = true;      /* `mant` and `scale` say all there is to the number */
    bool counted = true;    /* `scale` is the power of ten that goes with all the digits */
    size_t ndigits;
    long scale = 0;         /* the number is mant * 10^scale */
    double d;

    if (p == digits || (*digits == '0' && is_digit(*p))) {
        fail_at(ps, p, JSON_ERR_SYNTAX, p == digits ? "invalid number" : "leading zero in number");
        return NULL;
    }
    ndigits = (size_t)(p - digits);
    if (*p == '.') {
        integer = false;
        frac = ++p;
        if (!is_digit(*p))
            goto invalid;
        for (; is_digit(*p); p++)
            mant = mant * 10 + (unsigned)(*p - '0');
        ndigits += (size_t)(p - frac);
        if (p - frac < 100000)
            scale = -(long)(p - frac);
        else
            exact = counted = false;    /* too many to count here: strtod() will */
    }
    /* Nineteen digits always fit in 64 bits, so the loops above did not
     * check. With more digits, go over them again. */
    mant_end = p;
    if (ndigits > 19 && !digits_fit(digits, p, &mant))
        exact = false;
    if (*p == 'e' || *p == 'E') {
        bool exp_neg = false;
        long exp = 0;

        integer = false;
        p++;
        if (*p == '+' || *p == '-')
            exp_neg = *p++ == '-';
        if (!is_digit(*p))
            goto invalid;
        for (; is_digit(*p); p++) {
            if (exp < 100000)
                exp = exp * 10 + (*p - '0');
            else
                exact = counted = false;    /* the same for an exponent this long */
        }
        scale += exp_neg ? -exp : exp;
    }

    if (ps->flags & JSON_PARSE_NUM_RAW) {
        out->tag = make_tag(JSON_KIND_RAW, (size_t)(p - start));
        out->u.str = start;
        ps->term = p;
        return p;
    }

    if (integer && exact) {
        if (!neg || mant == 0) {
            out->tag = JSON_KIND_UINT;
            out->u.u = mant;
            return p;
        }
        if (mant <= (uint64_t)INT64_MAX + 1) {
            out->tag = JSON_KIND_SINT;
            out->u.i = mant > INT64_MAX ? INT64_MIN : -(int64_t)mant;
            return p;
        }
    }

    /*
     * When the digits fit in 53 bits and the power of ten is itself an exact
     * double, one multiplication or division gives the correctly rounded
     * result. Other numbers are worked out with integers, and strtod() is
     * asked only when that cannot tell.
     */
    if (EXACT_MATH && exact && mant <= (uint64_t)EXACT_INT_MAX && scale >= -22 && scale <= 22) {
        d = (double)mant;
        d = scale < 0 ? d / powers_of_ten[-scale] : d * powers_of_ten[scale];
        if (neg)
            d = -d;
    } else {
        bool known = false;

        if (exact)
            known = decimal_to_double(mant, scale, &d);
        else if (counted)
            known = long_decimal_to_double(digits, mant_end, scale, &d);
        if (known)
            d = neg ? -d : d;
        else if (!parse_real_slow(ps, start, (size_t)(p - start), &d))
            return NULL;
        if (!is_finite(d)) {
            fail_at(ps, start, JSON_ERR_NUMBER, "number out of range");
            return NULL;
        }
    }
    out->tag = JSON_KIND_REAL;
    out->u.d = d;
    return p;

invalid:
    fail_at(ps, p, JSON_ERR_SYNTAX, "invalid number");
    return NULL;
}

/* ------------------------------------------------------------------------
 * The index of a large object
 *
 * A lookup compares the key with the keys of the object one after the
 * other. Up to a dozen keys nothing is faster, and for a few dozen it is
 * still good. An object with more than JSON_INDEX_MIN pairs gets a hash
 * table when it is closed, so that a lookup takes the same time whatever
 * the size. The table follows the children in their block: the number of
 * slots less one, to mask a hash with, and then the slots, all of 32 bits.
 * A slot holds the number of a pair plus one, or 0 while it is free. The
 * number never needs the bits above the mask, so those keep what the hash
 * of the key has there: a lookup passes over nearly every key that is not
 * its own without looking at the key.
 * A key takes the first free slot from the one its hash names. A key that
 * comes a second time ends up behind the first, which is therefore the one
 * a lookup meets, as in a small object.
 *
 * The hash is no secret, so a text can be made of keys that all want the
 * same slot. Building the table gives up once the keys have cost more
 * than a few steps each, and the object is then searched like a small one.
 * Such a text gains nothing over what it could do without the index.
 * --------------------------------------------------------------------- */

#ifndef JSON_INDEX_MIN
#define JSON_INDEX_MIN 64
#endif
#define INDEX_MAX (UINT32_MAX / 4)  /* pairs; more than any memory holds */

static uint32_t hash_key(const char *s, size_t n)
{
    const uint64_t mul = 0xD6E8FEB86659FD93ull;
    uint64_t h = (uint64_t)n * 0x9E3779B97F4A7C15ull;
    uint64_t w = 0;
    uint32_t lo, hi;

    for (; n > 8; s += 8, n -= 8) {
        memcpy(&w, s, 8);
        h = (h ^ w) * mul;
        h ^= h >> 32;
    }
    w = 0;
    if (n >= 4) {           /* 4 to 8 bytes are left: two halves that may overlap */
        memcpy(&lo, s, 4);
        memcpy(&hi, s + n - 4, 4);
        w = (uint64_t)hi << 32 | lo;
    } else if (n > 0) {     /* 1 to 3: the first, the middle and the last */
        w = (uint64_t)(unsigned char)s[0] | (uint64_t)(unsigned char)s[n >> 1] << 8 |
            (uint64_t)(unsigned char)s[n - 1] << 16;
    }
    h = (h ^ w) * mul;
    h ^= h >> 32;
    return (uint32_t)(h * mul >> 32);
}

/* The slots for `pairs` pairs: a power of two, at most two thirds in use.
 * No more than 2^31 while INDEX_MAX is respected. */
static size_t index_slots(size_t pairs)
{
    size_t slots = 8;

    while (slots < pairs + pairs / 2)
        slots *= 2;
    return slots;
}

/* Build the table behind the `pairs` pairs at `kids`. Returns false if the
 * keys hash too badly to be worth it. */
static bool index_build(json_val *kids, size_t pairs)
{
    size_t mask = index_slots(pairs) - 1;
    size_t steps = pairs * 8;       /* a table that works takes about one a key */
    /* Room behind the children that nothing reads as values: it only ever
     * holds these numbers, and values are aligned for them. */
    uint32_t *table = (uint32_t *)(void *)(kids + pairs * 2);
    uint32_t *slots = table + 1;
    size_t i, at;

    table[0] = (uint32_t)mask;      /* kept, so that a lookup need not work it out */
    memset(slots, 0, (mask + 1) * sizeof(*slots));
    for (i = 0; i < pairs; i++) {
        const json_val *key = &kids[i * 2];
        uint32_t hash = hash_key(key->u.str, len_of(key));

        for (at = hash & mask; slots[at] != 0; at = (at + 1) & mask) {
            const json_val *old = &kids[(size_t)((slots[at] & mask) - 1) * 2];

            /* The same key again: the first one stays, as a search finds
             * it. Entered again, n of them would take n * n / 2 steps. */
            if (((slots[at] ^ hash) & ~(uint32_t)mask) == 0 && len_of(old) == len_of(key) &&
                memcmp(old->u.str, key->u.str, len_of(key)) == 0)
                break;
            if (steps-- == 0)
                return false;
        }
        if (slots[at] == 0)
            slots[at] = (hash & ~(uint32_t)mask) | (uint32_t)(i + 1);
    }
    return true;
}

static const json_val *index_find(const json_val *kids, size_t pairs, const char *key, size_t len)
{
    const uint32_t *table = (const uint32_t *)(const void *)(kids + pairs * 2);
    const uint32_t *slots = table + 1;
    uint32_t mask = table[0];
    uint32_t hash = hash_key(key, len);
    size_t at;

    for (at = hash & mask; slots[at] != 0; at = (at + 1) & mask) {
        const json_val *kv;

        if (((slots[at] ^ hash) & ~mask) != 0)
            continue;       /* another key, told by its hash alone */
        kv = &kids[(size_t)((slots[at] & mask) - 1) * 2];
        if (len_of(kv) == len && memcmp(kv->u.str, key, len) == 0)
            return kv + 1;
    }
    return NULL;
}

/* Move the `n` values at `first`, the children of a container that closes,
 * from the stack to a block, and make the container at `*out`, which may be
 * `first`. A large object gets room for its index behind them. */
static bool close_container(parser *ps, const json_val *first, size_t n, bool obj, json_val *out)
{
    size_t pairs = obj ? n / 2 : 0;
    size_t room = 0;        /* values taken by the index */
    json_val *kids = NULL;
    unsigned mark = 0;

    if (pairs > JSON_INDEX_MIN && pairs <= INDEX_MAX)
        room = ((index_slots(pairs) + 1) * sizeof(uint32_t) + sizeof(json_val) - 1) / sizeof(json_val);
    if (n > 0) {
        kids = alloc_vals(ps, n + room);
        if (kids == NULL)
            return false;
        memcpy(kids, first, n * sizeof(json_val));
        if (room > 0 && index_build(kids, pairs))
            mark = JSON_TAG_INDEX;
    }
    out->tag = make_tag((unsigned)(obj ? JSON_TYPE_OBJ : JSON_TYPE_ARR) | mark, obj ? pairs : n);
    out->u.kids = kids;
    return true;
}

/* The string at `cur`, which is at its opening quote, into `*(v)`. Most are
 * plain ASCII up to the closing quote, and are done here. */
#define STRING(v)                                                               \
    do {                                                                        \
        char *start_ = cur + 1;                                                 \
        char *p_ = scan_plain(start_, ps->end);                                 \
                                                                                \
        if (LIKELY(*p_ == '"')) {                                               \
            *p_ = '\0';                                                         \
            (v)->tag = make_tag(JSON_TYPE_STR | JSON_TAG_PLAIN, (size_t)(p_ - start_)); \
            (v)->u.str = start_;                                                \
            cur = p_ + 1;                                                       \
        } else if ((cur = parse_string_slow(ps, start_, p_, (v))) == NULL) {    \
            return false;                                                       \
        }                                                                       \
    } while (0)

/*
 * Parse the text from `cur` into `*root`. There is no recursion: `open`
 * remembers, for each container that is open, where its children begin on
 * the stack and what kind of container is around it.
 *
 * Whitespace is looked for where it is common, as the one space after a ':'
 * or a ','. Elsewhere the character that the grammar wants is tried first,
 * and whitespace is skipped only when it is not there, so that a compact
 * text pays nothing for it.
 */
static bool parse_text(parser *ps, char *cur, json_val *root)
{
    size_t open[JSON_MAX_DEPTH];    /* twice the place on the stack, plus 1 inside an object */
    int depth = 0;
    bool obj = false;               /* the innermost open container is an object */
    const bool raw = (ps->flags & JSON_PARSE_NUM_RAW) != 0;
    json_val *sp = ps->stack;       /* where the next value goes */
    /* Past this there is no room for a key and a value. It is looked at
     * after each value and before a container is opened, which is before
     * every key and every first value. */
    json_val *full = ps->stack_end - 2;

    goto value;

key:
    if (UNLIKELY(*cur != '"')) {
        SKIP_WS(cur);
        if (*cur != '"')
            return fail_unexpected(ps, cur, "expected a string key");
    }
    STRING(sp);
    sp++;
    if (UNLIKELY(*cur != ':')) {
        SKIP_WS(cur);
        if (*cur != ':')
            return fail_unexpected(ps, cur, "expected ':'");
    }
    cur++;
    if (*cur == ' ')
        cur++;

value:
    if (*cur == '"') {
        STRING(sp);
    } else if (is_digit(*cur) || *cur == '-') {
        /* An integer of at most 19 digits is read here. Anything more, and
         * every error, is left to parse_number_tail(). */
        char *start = cur;
        bool neg = *cur == '-';
        char *p = cur + neg;
        char *digits = p;
        uint64_t mant = 0;

        if (*p == '0') {
            p++;
        } else {
#ifdef LOW_BYTE_FIRST
            uint64_t eight;

            /* a long number, as a time in milliseconds or a large id is */
            while (ps->end - p >= 8 && is_digit(p[7]) && eight_digits(p, &eight)) {
                mant = mant * 100000000 + eight;
                p += 8;
            }
#endif
            for (; is_digit(*p); p++)
                mant = mant * 10 + (unsigned)(*p - '0');
        }
        if (UNLIKELY(p == digits || p - digits > 19 || *p == '.' || *p == 'e' || *p == 'E' ||
                     is_digit(*p) || raw || (neg && mant > (uint64_t)INT64_MAX + 1))) {
            cur = parse_number_tail(ps, start, p, mant, sp);
            if (cur == NULL)
                return false;
        } else {
            if (!neg || mant == 0) {
                sp->tag = JSON_KIND_UINT;
                sp->u.u = mant;
            } else {
                sp->tag = JSON_KIND_SINT;
                sp->u.i = mant > INT64_MAX ? INT64_MIN : -(int64_t)mant;
            }
            cur = p;
        }
    } else if ((unsigned char)*cur <= ' ') {
        char *next = skip_ws_slow(ps, cur);

        if (next == cur)
            return fail_unexpected(ps, cur, "unexpected character");
        cur = next;
        goto value;
    } else if (*cur == '{' || *cur == '[') {
        if (depth == JSON_MAX_DEPTH)
            return fail_at(ps, cur, JSON_ERR_DEPTH, "nesting too deep");
        /* The key of this container, if it has one, is on the stack and no
         * value has followed it: there may be room for one value only. */
        if (UNLIKELY(sp > full)) {
            if (!grow_stack(ps, &sp, cur))
                return false;
            full = ps->stack_end - 2;
        }
        open[depth++] = (size_t)(sp - ps->stack) << 1 | obj;
        obj = *cur == '{';
        cur++;
        if (!obj) {
            if (*cur != ']')
                goto value;     /* which skips whitespace, and may find the ']' after it */
            cur++;
            goto close;
        }
        if (*cur != '"') {
            SKIP_WS(cur);
            if (*cur == '}') {
                cur++;
                goto close;
            }
        }
        goto key;
    } else if (*cur == 't' && ps->end - cur >= 4 && memcmp(cur, "true", 4) == 0) {
        sp->tag = JSON_TYPE_BOOL;
        sp->u.u = true;
        cur += 4;
    } else if (*cur == 'f' && ps->end - cur >= 5 && memcmp(cur, "false", 5) == 0) {
        sp->tag = JSON_TYPE_BOOL;
        sp->u.u = false;
        cur += 5;
    } else if (*cur == 'n' && ps->end - cur >= 4 && memcmp(cur, "null", 4) == 0) {
        sp->tag = JSON_TYPE_NULL;
        sp->u.u = 0;
        cur += 4;
    } else if (*cur == ']' && depth > 0 && !obj && sp == ps->stack + (open[depth - 1] >> 1)) {
        cur++;      /* an array with nothing but whitespace in it */
        goto close;
    } else if (*cur == 't' || *cur == 'f' || *cur == 'n') {
        return fail_at(ps, cur, JSON_ERR_SYNTAX, "invalid literal");
    } else {
        return fail_unexpected(ps, cur, "unexpected character");
    }
    sp++;

after:      /* a value is complete */
    if (UNLIKELY(depth == 0)) {
        SKIP_WS(cur);
        if (cur != ps->end)
            return fail_at(ps, cur, JSON_ERR_SYNTAX, "unexpected content after the value");
        *root = ps->stack[0];
        return true;
    }
    if (UNLIKELY(sp > full)) {
        if (!grow_stack(ps, &sp, cur))
            return false;
        full = ps->stack_end - 2;
    }
    if (*cur != ',' && *cur != (obj ? '}' : ']'))
        SKIP_WS(cur);
    if (*cur == ',') {
        cur++;
        if (UNLIKELY(raw))
            terminate_raw(ps);
        if (*cur == ' ')
            cur++;
        if (obj)
            goto key;
        goto value;
    }
    if (*cur != (obj ? '}' : ']'))
        return fail_unexpected(ps, cur, obj ? "expected ',' or '}'" : "expected ',' or ']'");
    cur++;
    if (UNLIKELY(raw))
        terminate_raw(ps);

close:
    {
        json_val *first = ps->stack + (open[--depth] >> 1);

        if (!close_container(ps, first, (size_t)(sp - first), obj, first))
            return fail_at(ps, cur, JSON_ERR_NOMEM, "out of memory");
        obj = open[depth] & 1;
        sp = first + 1;
        goto after;
    }
}

static void set_err(json_err *err, int code, const char *msg, size_t pos, size_t line,
                    size_t col)
{
    if (err != NULL) {
        err->code = code;
        err->msg = msg;
        err->pos = pos;
        err->line = line;
        err->col = col;
    }
}

/*
 * Parse `len` bytes at `text`, modifying them, into `doc`. text[len] must
 * be NUL. `doc` was allocated and set up by the caller, and is freed here
 * on failure.
 */
static json_val *doc_parse(json_doc *doc, char *text, size_t len, uint32_t flags, json_err *err)
{
    parser ps;
    json_val first[64];     /* enough for most texts, and not on the heap */
    bool ok;

    memset(&ps, 0, sizeof(ps));
    ps.stack = ps.stack_first = first;
    ps.stack_end = first + sizeof(first) / sizeof(first[0]);
    ps.begin = ps.line_start = text;
    ps.end = text + len;
    ps.line = 1;
    ps.flags = flags;
    ps.block = doc->blocks;

    ok = parse_text(&ps, text, &doc->root);
    if (ps.stack != first)
        JSON_FREE(ps.stack);
    if (!ok) {
        set_err(err, ps.code, ps.msg, (size_t)(ps.pos - ps.begin), ps.line,
                (size_t)(ps.pos - ps.line_start) + 1);
        free_blocks(ps.block);
        JSON_FREE(doc);
        return NULL;
    }

    /* A raw number at the top level is followed by whitespace, where its
     * NUL goes now, or by the NUL that ends the text. */
    if (ps.term != NULL && ps.term < ps.end)
        *ps.term = '\0';
    doc->root.tag |= JSON_TAG_ROOT;
    doc->blocks = ps.block;
    set_err(err, JSON_OK, "ok", 0, 0, 0);
    return &doc->root;
}

json_val *json_parse(const char *data, size_t len, uint32_t flags, json_err *err)
{
    json_doc *doc = NULL;
    size_t room = 0;        /* for the text, in the allocation */
    size_t cap = 0;         /* of the first block */
    char *text;

    if (data == NULL && len > 0) {
        set_err(err, JSON_ERR_USAGE, "the text is NULL", 0, 0, 0);
        return NULL;
    }
    if (len < SIZE_MAX - 4096) {    /* the sizes below cannot wrap */
        room = ALIGNED(len + 1);
        cap = first_cap(len, room);
        doc = JSON_MALLOC(doc_size(room, cap));
    }
    if (doc == NULL) {
        set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
        return NULL;
    }
    doc_init(doc, room, cap);
    text = (char *)(doc + 1);
    if (len > 0)
        memcpy(text, data, len);
    text[len] = '\0';
    return doc_parse(doc, text, len, flags, err);
}

json_val *json_parse_inplace(char *data, size_t len, uint32_t flags, json_err *err)
{
    json_doc *doc;

    if (data == NULL || data[len] != '\0') {
        set_err(err, JSON_ERR_USAGE, "the buffer must end with a NUL at data[len]", 0, 0, 0);
        return NULL;
    }
    doc = JSON_MALLOC(doc_size(0, first_cap(len, 0)));
    if (doc == NULL) {
        set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
        return NULL;
    }
    doc_init(doc, 0, first_cap(len, 0));
    return doc_parse(doc, data, len, flags, err);
}

json_val *json_parse_file(const char *path, uint32_t flags, json_err *err)
{
    FILE *fp = path != NULL ? fopen(path, "rb") : NULL;
    json_doc *doc = NULL;   /* the text is read to just after it */
    json_doc *sized = NULL;
    char *text;
    size_t len = 0;
    size_t cap = 0;
    size_t n;
    int saved;

    if (fp == NULL) {
        set_err(err, JSON_ERR_IO, "cannot open file", 0, 0, 0);
        return NULL;
    }
    do {
        if (cap - len < 2) {    /* always keep room for the NUL */
            json_doc *p = NULL;

            if (cap <= (SIZE_MAX - sizeof(*doc)) / 2) {
                cap = cap ? cap * 2 : 4096;
                p = JSON_REALLOC(doc, sizeof(*doc) + cap);
            }
            if (p == NULL) {
                set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
                goto fail;
            }
            doc = p;
        }
        text = (char *)(doc + 1);
        n = fread(text + len, 1, cap - len - 1, fp);
        len += n;
    } while (n > 0);
    if (ferror(fp)) {
        set_err(err, JSON_ERR_IO, "cannot read file", 0, 0, 0);
        goto fail;
    }
    fclose(fp);
    fp = NULL;
    /* The buffer grew by doubling. Now that the length is known, make it
     * what the text and the first block need, which is mostly less. */
    if (len < SIZE_MAX - 4096)
        sized = JSON_REALLOC(doc, doc_size(ALIGNED(len + 1), first_cap(len, ALIGNED(len + 1))));
    if (sized == NULL) {
        set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
        goto fail;
    }
    doc = sized;
    doc_init(doc, ALIGNED(len + 1), first_cap(len, ALIGNED(len + 1)));
    text = (char *)(doc + 1);
    text[len] = '\0';
    return doc_parse(doc, text, len, flags, err);

fail:
    saved = errno;      /* the caller may look at it, and fclose() may change it */
    JSON_FREE(doc);
    if (fp != NULL)
        fclose(fp);
    errno = saved;
    return NULL;
}

void json_free(json_val *root)
{
    json_doc *doc = (json_doc *)root;

    if (root != NULL && (root->tag & JSON_TAG_ROOT)) {
        free_blocks(doc->blocks);
        JSON_FREE(doc);
    }
}

/* ------------------------------------------------------------------------
 * Queries
 *
 * They are inline in hijson.h, all but the search of an object that has an
 * index.
 * --------------------------------------------------------------------- */

const json_val *json_obj_index_get_(const json_val *obj, const char *key, size_t len)
{
    return index_find(obj->u.kids, len_of(obj), key, len);
}

/* ------------------------------------------------------------------------
 * Writer
 *
 * The writer keeps one state byte per open container, which is enough to
 * place commas and to reject calls in the wrong order. Level 0 is the top
 * level, which takes exactly one value.
 * --------------------------------------------------------------------- */

#define ST_OBJ    0x01      /* this level is an object */
#define ST_ITEMS  0x02      /* something was written at this level */
#define ST_KEY    0x04      /* a key was written and waits for its value */

/* Record the first error. Always returns false. */
static bool w_fail(json_writer *w, int code)
{
    if (w->err == JSON_OK)
        w->err = code;
    return false;
}

/*
 * The three functions after w_grow() run for every token that is written,
 * so they are inline and only call out when the buffer has to grow.
 */
static bool w_grow(json_writer *w, size_t n)
{
    size_t cap = w->cap ? w->cap : 1024;    /* the first buffer holds most messages */
    size_t need;
    char *p;

    if (w->fixed)
        return w_fail(w, JSON_ERR_NOSPACE);
    if (n >= SIZE_MAX / 2 - w->len)
        return w_fail(w, JSON_ERR_NOMEM);   /* the sizes below would wrap around */
    need = w->len + n + 1;
    while (cap < need)
        cap *= 2;
    p = JSON_REALLOC(w->buf, cap);
    if (p == NULL)
        return w_fail(w, JSON_ERR_NOMEM);
    w->buf = p;
    w->cap = cap;
    return true;
}

/* Make room for `n` more bytes and a NUL. `len` is never above `cap`, so
 * the room that is left can be compared with any `n`. */
static inline bool w_reserve(json_writer *w, size_t n)
{
    return n < w->cap - w->len || w_grow(w, n);
}

static inline void w_append(json_writer *w, const char *s, size_t n)
{
    if (w_reserve(w, n)) {
        memcpy(w->buf + w->len, s, n);
        w->len += n;
    }
}

static inline void w_putc(json_writer *w, char c)
{
    if (w_reserve(w, 1))
        w->buf[w->len++] = c;
}

static void w_newline_pretty(json_writer *w, int depth)
{
    size_t n = 1 + 4 * (size_t)depth;

    if (w_reserve(w, n)) {
        w->buf[w->len] = '\n';
        memset(w->buf + w->len + 1, ' ', n - 1);
        w->len += n;
    }
}

/* In pretty mode, start a new line indented for `depth`. Inline, so that
 * compact output does not pay for a call. */
static inline void w_newline(json_writer *w, int depth)
{
    if (w->flags & JSON_WRITE_PRETTY)
        w_newline_pretty(w, depth);
}

/* Called before every value: checks that a value may be written here and
 * writes the separator. */
static inline bool w_begin_value(json_writer *w)
{
    uint8_t *st;

    if (w == NULL || w->err != JSON_OK)
        return false;
    st = &w->state[w->depth];
    if (*st & ST_OBJ) {
        if (!(*st & ST_KEY))
            return w_fail(w, JSON_ERR_USAGE);
        *st &= (uint8_t)~ST_KEY;    /* json_put_key() wrote the separator */
        return true;
    }
    if (w->depth == 0) {
        if (*st & ST_ITEMS)
            return w_fail(w, JSON_ERR_USAGE);
    } else {
        if (*st & ST_ITEMS)
            w_putc(w, ',');
        w_newline(w, w->depth);
    }
    *st |= ST_ITEMS;
    return w->err == JSON_OK;
}

/* Open a container where a value may be written. */
static void w_push(json_writer *w, char bracket, uint8_t state)
{
    if (w->depth == JSON_MAX_DEPTH) {
        w_fail(w, JSON_ERR_DEPTH);
        return;
    }
    w_putc(w, bracket);
    w->state[++w->depth] = state;
}

static void w_open(json_writer *w, char bracket, uint8_t state)
{
    if (w_begin_value(w))
        w_push(w, bracket, state);
}

static void w_close(json_writer *w, char bracket, uint8_t type)
{
    uint8_t st;

    if (w == NULL || w->err != JSON_OK)
        return;
    st = w->state[w->depth];
    if (w->depth == 0 || (st & ST_OBJ) != type || (st & ST_KEY)) {
        w_fail(w, JSON_ERR_USAGE);
        return;
    }
    w->depth--;
    if (st & ST_ITEMS)
        w_newline(w, w->depth);
    w_putc(w, bracket);
}

static void w_escape_unicode(json_writer *w, uint32_t cp)
{
    static const char hex[] = "0123456789abcdef";
    uint32_t units[2];
    char tmp[12];
    int i, n = 0;

    if (cp < 0x10000) {
        units[n++] = cp;
    } else {
        units[n++] = 0xd800 + ((cp - 0x10000) >> 10);
        units[n++] = 0xdc00 + ((cp - 0x10000) & 0x3ff);
    }
    for (i = 0; i < n; i++) {
        char *p = tmp + i * 6;
        p[0] = '\\';
        p[1] = 'u';
        p[2] = hex[units[i] >> 12 & 0xf];
        p[3] = hex[units[i] >> 8 & 0xf];
        p[4] = hex[units[i] >> 4 & 0xf];
        p[5] = hex[units[i] & 0xf];
    }
    w_append(w, tmp, (size_t)n * 6);
}

/*
 * Write the string at `s` whose first `plain` bytes need no escaping, and
 * whose next byte does.
 */
JSON_NOINLINE
static void w_string_slow(json_writer *w, const char *s, size_t n, size_t plain)
{
    const char *end = s + n;
    const char *p = s + plain;
    const char *run = s;    /* start of the bytes that can be copied as they are */
    utf8_pace pace;

    utf8_pace_init(&pace, s);
    w_putc(w, '"');
    for (;;) {
        unsigned char c;
        uint32_t cp;
        int k;

        p = find_special(p, end);
        if (p == end)
            break;

        c = (unsigned char)*p;
        if (c >= 0x80) {
            if (!(w->flags & JSON_WRITE_ESCAPE_UNICODE)) {
                /* the characters outside ASCII that follow stay part of
                 * the run: checked one by one, or sixteen bytes at a time */
                do {
                    p = utf8_run_paced(&pace, p, end);
                    if (p == end || (unsigned char)*p < 0x80)
                        break;
                    k = utf8_len(p, end);
                    if (k == 0) {
                        w_fail(w, JSON_ERR_UTF8);
                        return;
                    }
                    p += k;
                } while (p < end && (unsigned char)*p >= 0x80);
                continue;
            }
            k = utf8_decode(p, end, &cp);
            if (k == 0) {
                w_fail(w, JSON_ERR_UTF8);
                return;
            }
            w_append(w, run, (size_t)(p - run));
            w_escape_unicode(w, cp);
        } else {
            k = 1;
            w_append(w, run, (size_t)(p - run));
            switch (c) {
            case '"':  w_append(w, "\\\"", 2); break;
            case '\\': w_append(w, "\\\\", 2); break;
            case '\b': w_append(w, "\\b", 2);  break;
            case '\f': w_append(w, "\\f", 2);  break;
            case '\n': w_append(w, "\\n", 2);  break;
            case '\r': w_append(w, "\\r", 2);  break;
            case '\t': w_append(w, "\\t", 2);  break;
            default:   w_escape_unicode(w, c); break;
            }
        }
        p += k;
        run = p;
    }
    w_append(w, run, (size_t)(p - run));
    w_putc(w, '"');
}

#ifdef SIMD
/* For w_string(): copy the `n` bytes at `s` to `d` up to the first that
 * needs escaping, sixteen at a time, and return how many were plain. Kept
 * out of the callers of w_string(), where strings are mostly short. */
JSON_NOINLINE
static size_t copy_plain_long(char *d, const char *s, size_t n)
{
    size_t i;

    for (i = 0; n - i >= 16; i += 16) {
        marks found = special_marks(s + i);

        if (found != 0)
            return i + first_marked(found);
        memcpy(d + i, s + i, 16);
    }
    for (; i < n && !special[(unsigned char)s[i]]; i++)
        d[i] = s[i];
    return i;
}
#endif

/* Write `n` bytes at `s` as a quoted, escaped string. */
static void w_string(json_writer *w, const char *s, size_t n)
{
    size_t i = 0;
    char *d;

    /* Whatever the string holds, it takes at least this much room. A
     * length that cannot be is refused before 2 is added to it. */
    if (!w_reserve(w, n) || !w_reserve(w, n + 2))
        return;
    d = w->buf + w->len + 1;
    if (n < 32) {
        /* short: copy while checking, without a call to memcpy() */
        for (; i < n && !special[(unsigned char)s[i]]; i++)
            d[i] = s[i];
    } else {
#ifdef SIMD
        i = copy_plain_long(d, s, n);
#else
        /* long: checked eight bytes at a time, then copied at once */
        uint64_t word;

        for (; n - i >= 8; i += 8) {
            memcpy(&word, s + i, 8);
            if (word_has_special(word))
                break;
        }
        while (i < n && !special[(unsigned char)s[i]])
            i++;
        if (i == n)
            memcpy(d, s, n);
#endif
    }
    if (i < n) {
        w_string_slow(w, s, n, i);      /* starts again, nothing is kept */
        return;
    }
    d[-1] = '"';
    d[n] = '"';
    w->len += n + 2;
}

/*
 * Copy the plain bytes at `s` to `d`, 32 at most, and return how many: up to
 * the first byte that is special, as the NUL at the end of a string is. The
 * bytes are taken one after the other without the bookkeeping of a loop,
 * which for the keys and short strings of a message is the fastest way.
 * There is always a byte to read at s[i]: no NUL came before it.
 */
enum { SHORT = 32 };

JSON_INLINE size_t copy_plain(char *d, const char *s)
{
#define AT(i) if (special[(unsigned char)s[i]]) return i; d[i] = s[i];
    AT(0) AT(1) AT(2) AT(3) AT(4) AT(5) AT(6) AT(7)
    AT(8) AT(9) AT(10) AT(11) AT(12) AT(13) AT(14) AT(15)
    AT(16) AT(17) AT(18) AT(19) AT(20) AT(21) AT(22) AT(23)
    AT(24) AT(25) AT(26) AT(27) AT(28) AT(29) AT(30) AT(31)
#undef AT
    return SHORT;
}

/*
 * Write the NUL-terminated string `s` as a quoted string. When there is
 * room, a short plain string is copied while its end is looked for, in one
 * pass. Any other string goes to w_string() with its length.
 */
static void w_cstring(json_writer *w, const char *s)
{
    if (LIKELY(w->cap - w->len >= SHORT + 3)) {     /* two quotes and the NUL */
        char *d = w->buf + w->len;
        size_t i = copy_plain(d + 1, s);

        if (LIKELY(s[i] == '\0')) {
            d[0] = '"';
            d[i + 1] = '"';
            w->len += i + 2;
            return;
        }
    }
    w_string(w, s, strlen(s));
}

/*
 * Write a string that came from the parser. One that is marked plain is
 * valid UTF-8 and had nothing to unescape, so it has nothing to escape
 * either, and is copied as it is. This holds for a buffer parsed in place
 * as well, which its owner leaves alone until json_free().
 */
static void w_parsed_string(json_writer *w, const json_val *v)
{
    size_t n = len_of(v);
    char *d;

    if (!(v->tag & JSON_TAG_PLAIN) || (w->flags & JSON_WRITE_ESCAPE_UNICODE)) {
        w_string(w, v->u.str, n);
    } else if (w_reserve(w, n + 2)) {
        d = w->buf + w->len;
        d[0] = '"';
        memcpy(d + 1, v->u.str, n);
        d[n + 1] = '"';
        w->len += n + 2;
    }
}

static const char digit_pairs[] =   /* "00" to "99": two digits for one division */
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

/* The number of decimal digits of `n`. Where the compiler can count the
 * leading zero bits, this takes a multiplication and one look at a table;
 * elsewhere, a division for every four digits. */
JSON_INLINE unsigned count_digits(uint64_t n)
{
#ifdef COUNT_ZEROS
    static const uint64_t powers[] = {
        1u, 10u, 100u, 1000u, 10000u, 100000u, 1000000u, 10000000u, 100000000u, 1000000000u,
        10000000000u, 100000000000u, 1000000000000u, 10000000000000u, 100000000000000u,
        1000000000000000u, 10000000000000000u, 100000000000000000u, 1000000000000000000u,
        10000000000000000000u };
    /* log10(2) is about 1233 / 4096: this is the number of digits of the
     * smallest number with as many bits, and one comparison settles the rest */
    uint64_t x = n | 1;     /* 0 has one digit, and n | 1 never has more digits than n */
    unsigned t = (unsigned)(64 - __builtin_clzll(x)) * 1233 >> 12;

    return t + (x >= powers[t]);
#else
    unsigned d = 1;

    for (;;) {
        if (n < 10) return d;
        if (n < 100) return d + 1;
        if (n < 1000) return d + 2;
        if (n < 10000) return d + 3;
        n /= 10000;
        d += 4;
    }
#endif
}

/* Write the digits of `n` so that they end just before `end`, two at a
 * time. Once the number fits in 32 bits it is divided as one, which costs
 * less. */
JSON_INLINE void put_digits(char *end, uint64_t n)
{
    uint32_t m;

    while (n > UINT32_MAX) {
        end -= 2;
        memcpy(end, digit_pairs + n % 100 * 2, 2);
        n /= 100;
    }
    m = (uint32_t)n;
    while (m >= 100) {
        end -= 2;
        memcpy(end, digit_pairs + m % 100 * 2, 2);
        m /= 100;
    }
    if (m >= 10) {
        end -= 2;
        memcpy(end, digit_pairs + m * 2, 2);
    } else {
        *--end = (char)('0' + m);
    }
}

/* The digits are counted first, so that they are written where they belong:
 * there is no buffer in between, and no call to memcpy(). */
static void w_integer(json_writer *w, uint64_t n, bool neg)
{
    size_t len = count_digits(n) + (neg ? 1 : 0);
    char *p;

    if (!w_reserve(w, len))
        return;
    p = w->buf + w->len;
    if (neg)
        *p = '-';
    put_digits(p + len, n);
    w->len += len;
}

void json_writer_init_buf(json_writer *w, char *buf, size_t size, uint32_t flags)
{
    if (w != NULL) {
        w->buf = buf;
        w->cap = buf != NULL ? size : 0;
        w->fixed = true;
        w->flags = flags;
        json_writer_reset(w);
    }
}

void json_writer_init(json_writer *w, uint32_t flags)
{
    json_writer_init_buf(w, NULL, 0, flags);
    if (w != NULL)
        w->fixed = false;
}

void json_writer_clear(json_writer *w)
{
    if (w == NULL)
        return;
    if (w->fixed) {
        json_writer_reset(w);       /* nothing to free, and `buf` stays */
    } else {
        JSON_FREE(w->buf);
        json_writer_init(w, w->flags);
    }
}

void json_writer_reset(json_writer *w)
{
    if (w != NULL) {
        w->len = 0;
        w->err = JSON_OK;
        w->depth = 0;
        w->state[0] = 0;
    }
}

void json_begin_obj(json_writer *w)
{
    w_open(w, '{', ST_OBJ);
}

void json_end_obj(json_writer *w)
{
    w_close(w, '}', ST_OBJ);
}

void json_begin_arr(json_writer *w)
{
    w_open(w, '[', 0);
}

void json_end_arr(json_writer *w)
{
    w_close(w, ']', 0);
}

/* Called before a key: checks that a key may be written here and writes
 * the separator. */
static bool w_begin_key(json_writer *w, const char *key)
{
    uint8_t st;

    if (w == NULL || w->err != JSON_OK)
        return false;
    st = w->state[w->depth];
    if (!(st & ST_OBJ) || (st & ST_KEY) || key == NULL)
        return w_fail(w, JSON_ERR_USAGE);
    if (st & ST_ITEMS)
        w_putc(w, ',');
    w_newline(w, w->depth);
    return true;
}

static void w_end_key(json_writer *w)
{
    if (w->flags & JSON_WRITE_PRETTY)
        w_append(w, ": ", 2);
    else
        w_putc(w, ':');
    w->state[w->depth] |= ST_ITEMS | ST_KEY;
}

void json_put_keyn(json_writer *w, const char *key, size_t len)
{
    if (w_begin_key(w, key)) {
        w_string(w, key, len);
        w_end_key(w);
    }
}

void json_put_key(json_writer *w, const char *key)
{
    if (w_begin_key(w, key)) {
        w_cstring(w, key);
        w_end_key(w);
    }
}

/*
 * Begin a member of the open object for one of the json_add functions: the
 * comma, the key and the colon. The value is written right after, so the
 * state is left as it is after a value. A short key in compact output, which
 * is nearly every key, takes a single check for room.
 */
static bool w_member(json_writer *w, const char *key)
{
    uint8_t *st;

    if (UNLIKELY(w == NULL || w->err != JSON_OK))
        return false;
    st = &w->state[w->depth];
    if (UNLIKELY((*st & (ST_OBJ | ST_KEY)) != ST_OBJ || key == NULL))
        return w_fail(w, JSON_ERR_USAGE);
    if (LIKELY(!(w->flags & JSON_WRITE_PRETTY) && w->cap - w->len >= SHORT + 5)) {
        /* room for a comma, the key in quotes, the colon and the NUL */
        char *d = w->buf + w->len;
        size_t i;

        *d = ',';
        d += (*st & ST_ITEMS) != 0;     /* the comma stays only after another member */
        i = copy_plain(d + 1, key);
        if (LIKELY(key[i] == '\0')) {
            d[0] = '"';
            d[i + 1] = '"';
            d[i + 2] = ':';
            w->len = (size_t)(d - w->buf) + i + 3;
            *st |= ST_ITEMS;
            return true;
        }
    }
    if (*st & ST_ITEMS)
        w_putc(w, ',');
    *st |= ST_ITEMS;
    w_newline(w, w->depth);
    w_cstring(w, key);
    w_append(w, ": ", w->flags & JSON_WRITE_PRETTY ? 2 : 1);
    return w->err == JSON_OK;
}

void json_put_null(json_writer *w)
{
    if (w_begin_value(w))
        w_append(w, "null", 4);
}

void json_put_bool(json_writer *w, bool b)
{
    if (w_begin_value(w))
        w_append(w, b ? "true" : "false", b ? 4 : 5);
}

void json_put_int(json_writer *w, int64_t n)
{
    if (w_begin_value(w))
        w_integer(w, n < 0 ? 0 - (uint64_t)n : (uint64_t)n, n < 0);
}

void json_put_uint(json_writer *w, uint64_t n)
{
    if (w_begin_value(w))
        w_integer(w, n, false);
}

/*
 * cp * g / 2^128, where g is the 128 bits (g_hi, g_lo). The bits that fall
 * off the end are not dropped: the last bit of the result is set if any of
 * them is. A result that looks even is then exactly what it says, and one
 * that looks odd is known to lie strictly between two.
 */
JSON_INLINE uint64_t round_to_odd(uint64_t g_hi, uint64_t g_lo, uint64_t cp)
{
    uint64_t x_lo, y_lo;
    uint64_t x_hi = mul_wide(cp, g_lo, &x_lo);
    uint64_t y_hi = mul_wide(cp, g_hi, &y_lo);

    y_lo += x_hi;
    y_hi += y_lo < x_hi;
    return y_hi | (y_lo > 1);
}

/*
 * The shortest decimal number that reads back as the double of the given
 * bits, which is positive and finite: its digits are returned as an
 * integer, and the power of ten that goes with them is stored. When
 * several numbers of that length would do, it is the nearest to the double.
 * The digits may end in zeros. This is the Schubfach algorithm
 * (R. Giulietti, "The Schubfach way to render doubles", 2020), written
 * after the implementation of A. Bolz.
 *
 * The double is c * 2^q. Every number between the points halfway to its
 * two neighbours reads back as it, and so do those two points when c is
 * even, since a tie goes to the even double. The number wanted is the one
 * in that interval with the fewest digits.
 *
 * 10^k is the largest power of ten that is not longer than the interval.
 * A shorter number would be a multiple of 10^(k+1): the interval is not as
 * long as that, so it holds at most one, the one below the double or the
 * one above. If neither is in it, the multiples of 10^k next to the double
 * are tried. At least one of those is in, and if both are, the nearer one
 * is taken.
 *
 * To compare, the double and the two ends of the interval are divided by
 * 10^k, which is a multiplication by 128 bits of 10^-k, and two more bits
 * are kept than the whole part: `vb`, `lower` and `upper` are four times
 * the quotients. The quotients are not whole numbers, and what decides is
 * on which side of a multiple of 4 or of 40 each one lies, so the bits
 * that fall off are gathered by round_to_odd() and not lost.
 */
static uint64_t shortest_digits(uint64_t bits, int *power)
{
    const uint64_t hidden = (uint64_t)1 << 52;  /* the first of the 53 bits, which is not stored */
    uint64_t frac = bits & (hidden - 1);
    long expo = (long)(bits >> 52);
    uint64_t c = expo != 0 ? frac | hidden : frac;
    long q = expo != 0 ? expo - 1075 : -1074;
    bool even = (c & 1) == 0;
    /* below a power of two the doubles are twice as close: the lower half
     * of the interval is half as long as the upper */
    bool closer = frac == 0 && expo > 1;
    const uint64_t *row;
    uint64_t g_hi, g_lo, vb, lower, upper, s, t;
    bool below, above;
    long k, h;

    /* a whole number below 2^53 is its own digits */
    if (q <= 0 && q > -53 && (c & (((uint64_t)1 << -q) - 1)) == 0) {
        *power = 0;
        return c >> -q;
    }
    /* k = floor(log10(2^q)), or floor(log10(3/4 * 2^q)) for the shorter
     * interval: 1262611 / 2^22 is log10(2) and 524031 / 2^22 is log10(4/3),
     * closely enough for every double. A multiple of 2^22 keeps the number
     * that is shifted above zero. */
    k = (long)((q * (int64_t)1262611 - (closer ? 524031 : 0) + ((int64_t)400 << 22)) >> 22) - 400;
    /* 10^-k has to be rounded up: one more than its row, which is rounded
     * down, unless the row is the whole power */
    row = pow10_bits[-k - POW10_FIRST];
    g_hi = row[0];
    g_lo = row[1] + (k > 0 || k < -55);
    h = q + log2_pow10(-k) + 1;     /* 1 to 4: what the two powers leave over */

    vb = round_to_odd(g_hi, g_lo, (4 * c) << h);
    lower = round_to_odd(g_hi, g_lo, (4 * c - 2 + closer) << h) + !even;
    upper = round_to_odd(g_hi, g_lo, (4 * c + 2) << h) - !even;

    s = vb / 4;
    if (s >= 10) {
        t = s / 10;     /* t * 10^(k+1) is below the double, the next one above */
        below = lower <= 40 * t;
        above = 40 * t + 40 <= upper;
        if (below != above) {
            *power = (int)k + 1;
            return t + above;
        }
    }
    *power = (int)k;
    below = lower <= 4 * s;
    above = 4 * s + 4 <= upper;
    if (below != above)
        return s + above;
    /* both are in: the nearer one, and the even one from halfway */
    return s + (vb > 4 * s + 2 || (vb == 4 * s + 2 && (s & 1) != 0));
}

/*
 * The text of a real: the fewest digits that read back as `d`, with a
 * point among them from 1e-5 to below 1e16, and with an exponent outside
 * that range. A whole number gets ".0", to read back as a real.
 *     0.1   65.25   100.0   0.00001   1e-06   1.5e+16   1.7976931348623157e+308
 */
static void w_real(json_writer *w, double d)
{
    uint64_t bits, m = 0;
    unsigned n, i, len;
    int power = 0, point, x;
    bool neg, expo;
    char *p;

    if (!is_finite(d)) {
        w_fail(w, JSON_ERR_NUMBER);
        return;
    }
    memcpy(&bits, &d, sizeof(bits));
    neg = bits >> 63 != 0;
    bits &= ~((uint64_t)1 << 63);
    if (bits != 0) {
        m = shortest_digits(bits, &power);
        /* zeros at the end go to the power of ten */
        while (m % 100000000 == 0)
            m /= 100000000, power += 8;
        if (m % 10000 == 0)
            m /= 10000, power += 4;
        if (m % 100 == 0)
            m /= 100, power += 2;
        if (m % 10 == 0)
            m /= 10, power += 1;
    }
    n = count_digits(m);
    point = (int)n + power;     /* the number is 0.ddd * 10^point */
    x = point - 1;              /* and d.dd * 10^x */
    expo = point < -4 || point > 16;

    /* The length comes first, so that the text is written where it stays. */
    if (expo)
        len = n + (n > 1) + (x <= -100 || x >= 100 ? 5 : 4);
    else if (point <= 0)
        len = n + 2 + (unsigned)-point;
    else
        len = (unsigned)point < n ? n + 1 : (unsigned)point + 2;
    if (!w_reserve(w, len + neg))
        return;
    p = w->buf + w->len;
    w->len += len + neg;
    if (neg)
        *p++ = '-';

    if (expo) {
        /* d.ddde+XX: the first digit, a point if more follow, the exponent */
        put_digits(p + 1 + n, m);
        p[0] = p[1];
        p[1] = '.';
        p += n > 1 ? n + 1 : 1;
        *p++ = 'e';
        *p++ = x < 0 ? '-' : '+';
        x = x < 0 ? -x : x;
        if (x >= 100)
            *p++ = (char)('0' + x / 100);
        *p++ = (char)('0' + x / 10 % 10);
        *p = (char)('0' + x % 10);
    } else if (point <= 0) {
        /* 0.000ddd */
        *p++ = '0';
        *p++ = '.';
        for (; point < 0; point++)
            *p++ = '0';
        put_digits(p + n, m);
    } else if ((unsigned)point < n) {
        /* dd.ddd: written one place to the right, and the digits before
         * the point move back */
        put_digits(p + 1 + n, m);
        for (i = 0; i < (unsigned)point; i++)
            p[i] = p[i + 1];
        p[point] = '.';
    } else {
        /* ddd000.0 */
        put_digits(p + n, m);
        for (i = n; i < (unsigned)point; i++)
            p[i] = '0';
        p[point] = '.';
        p[point + 1] = '0';
    }
}

void json_put_real(json_writer *w, double d)
{
    if (w_begin_value(w))
        w_real(w, d);
}

void json_put_strn(json_writer *w, const char *s, size_t len)
{
    if (!w_begin_value(w))
        return;
    if (s == NULL)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_string(w, s, len);
}

void json_put_str(json_writer *w, const char *s)
{
    if (!w_begin_value(w))
        return;
    if (s == NULL)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_cstring(w, s);
}

void json_put_raw(json_writer *w, const char *s, size_t len)
{
    if (!w_begin_value(w))
        return;
    if (s == NULL || len == 0)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_append(w, s, len);
}

static void w_tree(json_writer *w, const json_val *v);

/*
 * The `n` children of a container as compact text, keys counted. Most
 * members are a key that needs no escaping and a value that is short or of
 * a known length: for those the room is asked for once, and comma, key,
 * colon and value are written one after the other. The room asked for is
 * more than a member takes, so near the end of a buffer that cannot grow
 * the member is written piece by piece: what fits exactly still fits.
 */
static void w_kids_compact(json_writer *w, const json_val *kids, size_t n, bool obj)
{
    size_t i;

    for (i = 0; i < n && w->err == JSON_OK; i++) {
        const json_val *key = obj ? &kids[i++] : NULL, *v = &kids[i];
        size_t str = (v->tag & (7 | JSON_TAG_PLAIN)) == (JSON_TYPE_STR | JSON_TAG_PLAIN);
        bool text = str || kind_of(v) == JSON_KIND_RAW;     /* copied as it is */
        bool whole = key == NULL || (key->tag & JSON_TAG_PLAIN);
        /* A comma, the quotes of the key, a colon and the longest integer
         * are 24 bytes. A string takes its length and two quotes instead. */
        size_t room = 24 + (key != NULL ? len_of(key) : 0) + (text ? len_of(v) : 0);
        size_t len;
        uint64_t m;
        char *d;

        if (whole && room >= w->cap - w->len) {
            if (w->fixed)
                whole = false;
            else if (!w_grow(w, room))
                return;
        }
        if (!whole) {
            if (i > (size_t)obj)
                w_putc(w, ',');
            if (key != NULL) {
                w_parsed_string(w, key);
                w_putc(w, ':');
            }
            w_tree(w, v);
            continue;
        }
        d = w->buf + w->len;
        *d = ',';
        d += i > (size_t)obj;
        if (key != NULL) {
            len = len_of(key);
            *d++ = '"';
            memcpy(d, key->u.str, len);
            d += len;
            *d++ = '"';
            *d++ = ':';
        }
        if (text) {
            /* a number kept as its text has no quotes: both are written over */
            len = len_of(v);
            d[0] = '"';
            memcpy(d + str, v->u.str, len);
            d[str + len] = '"';
            d += len + 2 * str;
        } else if (kind_of(v) == JSON_KIND_UINT || kind_of(v) == JSON_KIND_SINT) {
            m = v->u.u;
            if (kind_of(v) == JSON_KIND_SINT) {
                *d++ = '-';
                m = 0 - (uint64_t)v->u.i;
            }
            len = count_digits(m);
            put_digits(d + len, m);
            d += len;
        } else if (json_get_type(v) == JSON_TYPE_NULL) {
            memcpy(d, "null", 4);
            d += 4;
        } else if (json_get_type(v) == JSON_TYPE_BOOL) {
            memcpy(d, v->u.u ? "true" : "false", 5);    /* "true" and the NUL after it */
            d += v->u.u ? 4 : 5;
        } else {
            /* a container, a real, or a string to look at: after the key */
            w->len = (size_t)(d - w->buf);
            w_tree(w, v);
            continue;
        }
        w->len = (size_t)(d - w->buf);
    }
}

/*
 * Write `v` with everything under it. The caller has placed the value.
 * What is inside a parsed value is in order by construction, so its commas
 * and colons are written here, without the state that guards the calls of
 * a program.
 */
static void w_tree(json_writer *w, const json_val *v)
{
    bool obj = json_get_type(v) == JSON_TYPE_OBJ;
    size_t n, i;

    switch (json_get_type(v)) {
    case JSON_TYPE_NULL:
        w_append(w, "null", 4);
        return;
    case JSON_TYPE_BOOL:
        w_append(w, v->u.u ? "true" : "false", v->u.u ? 4 : 5);
        return;
    case JSON_TYPE_NUM:
        if (kind_of(v) == JSON_KIND_SINT)
            w_integer(w, 0 - (uint64_t)v->u.i, true);
        else if (kind_of(v) == JSON_KIND_UINT)
            w_integer(w, v->u.u, false);
        else if (kind_of(v) == JSON_KIND_REAL)
            w_real(w, v->u.d);
        else
            w_append(w, v->u.str, len_of(v));
        return;
    case JSON_TYPE_STR:
        w_parsed_string(w, v);
        return;
    default:
        break;
    }

    if (w->depth == JSON_MAX_DEPTH) {
        w_fail(w, JSON_ERR_DEPTH);
        return;
    }
    w_putc(w, obj ? '{' : '[');
    w->depth++;
    n = obj ? 2 * len_of(v) : len_of(v);    /* children; none means no pointer to them */
    if (n > 0 && !(w->flags & (JSON_WRITE_PRETTY | JSON_WRITE_ESCAPE_UNICODE))) {
        w_kids_compact(w, v->u.kids, n, obj);
        n = 0;
    }
    for (i = 0; i < n && w->err == JSON_OK; i++) {
        if (i > 0)
            w_putc(w, ',');
        w_newline(w, w->depth);
        if (obj) {
            w_parsed_string(w, &v->u.kids[i++]);
            if (w->flags & JSON_WRITE_PRETTY)
                w_append(w, ": ", 2);
            else
                w_putc(w, ':');
        }
        w_tree(w, &v->u.kids[i]);
    }
    w->depth--;
    if (w->err != JSON_OK)
        return;
    if (len_of(v) > 0)
        w_newline(w, w->depth);
    w_putc(w, obj ? '}' : ']');
}

void json_put_val(json_writer *w, const json_val *v)
{
    if (w_begin_value(w))
        w_tree(w, v);
}

/* A member in one call does what json_put_key() and the function for the
 * value do, with the state looked at once: see w_member(). */
void json_add_null(json_writer *w, const char *key)
{
    if (w_member(w, key))
        w_append(w, "null", 4);
}

void json_add_bool(json_writer *w, const char *key, bool b)
{
    if (w_member(w, key))
        w_append(w, b ? "true" : "false", b ? 4 : 5);
}

void json_add_int(json_writer *w, const char *key, int64_t n)
{
    if (w_member(w, key))
        w_integer(w, n < 0 ? 0 - (uint64_t)n : (uint64_t)n, n < 0);
}

void json_add_uint(json_writer *w, const char *key, uint64_t n)
{
    if (w_member(w, key))
        w_integer(w, n, false);
}

void json_add_real(json_writer *w, const char *key, double d)
{
    if (w_member(w, key))
        w_real(w, d);
}

void json_add_str(json_writer *w, const char *key, const char *s)
{
    if (!w_member(w, key))
        return;
    if (s == NULL)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_cstring(w, s);
}

void json_add_strn(json_writer *w, const char *key, const char *s, size_t len)
{
    if (!w_member(w, key))
        return;
    if (s == NULL)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_string(w, s, len);
}

void json_add_raw(json_writer *w, const char *key, const char *s, size_t len)
{
    if (!w_member(w, key))
        return;
    if (s == NULL || len == 0)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_append(w, s, len);
}

void json_add_val(json_writer *w, const char *key, const json_val *v)
{
    if (w_member(w, key))
        w_tree(w, v);
}

void json_add_obj(json_writer *w, const char *key)
{
    if (w_member(w, key))
        w_push(w, '{', ST_OBJ);
}

void json_add_arr(json_writer *w, const char *key)
{
    if (w_member(w, key))
        w_push(w, '[', 0);
}

const char *json_writer_data(json_writer *w, size_t *len)
{
    if (w == NULL)
        return NULL;
    if (w->depth != 0 || !(w->state[0] & ST_ITEMS))
        w_fail(w, JSON_ERR_USAGE);      /* nothing written, or a container is open */
    if (w->err != JSON_OK)
        return NULL;
    w->buf[w->len] = '\0';
    if (len != NULL)
        *len = w->len;
    return w->buf;
}

int json_writer_error(const json_writer *w)
{
    return w != NULL ? w->err : JSON_ERR_USAGE;
}

int json_writer_to_file(json_writer *w, const char *path)
{
    size_t len;
    const char *text = json_writer_data(w, &len);
    FILE *fp;
    int saved;

    if (text == NULL)
        return -1;
    if (path == NULL) {
        errno = EINVAL;
        return -1;
    }
    fp = fopen(path, "wb");
    if (fp == NULL)
        return -1;
    if (fwrite(text, 1, len, fp) != len) {
        saved = errno;      /* the caller may look at it, and fclose() may change it */
        fclose(fp);
        errno = saved;
        return -1;
    }
    return fclose(fp) == 0 ? 0 : -1;
}

/* The powers of ten, described where pow10_bits is declared: data, two to
 * a line, with the exponent of the first at the end of the line. */

static const uint64_t pow10_bits[POW10_LAST - POW10_FIRST + 1][2] = {
    {0xeef453d6923bd65a, 0x113faa2906a13b3f}, {0x9558b4661b6565f8, 0x4ac7ca59a424c507},     /* -342 */
    {0xbaaee17fa23ebf76, 0x5d79bcf00d2df649}, {0xe95a99df8ace6f53, 0xf4d82c2c107973dc},     /* -340 */
    {0x91d8a02bb6c10594, 0x79071b9b8a4be869}, {0xb64ec836a47146f9, 0x9748e2826cdee284},     /* -338 */
    {0xe3e27a444d8d98b7, 0xfd1b1b2308169b25}, {0x8e6d8c6ab0787f72, 0xfe30f0f5e50e20f7},     /* -336 */
    {0xb208ef855c969f4f, 0xbdbd2d335e51a935}, {0xde8b2b66b3bc4723, 0xad2c788035e61382},     /* -334 */
    {0x8b16fb203055ac76, 0x4c3bcb5021afcc31}, {0xaddcb9e83c6b1793, 0xdf4abe242a1bbf3d},     /* -332 */
    {0xd953e8624b85dd78, 0xd71d6dad34a2af0d}, {0x87d4713d6f33aa6b, 0x8672648c40e5ad68},     /* -330 */
    {0xa9c98d8ccb009506, 0x680efdaf511f18c2}, {0xd43bf0effdc0ba48, 0x0212bd1b2566def2},     /* -328 */
    {0x84a57695fe98746d, 0x014bb630f7604b57}, {0xa5ced43b7e3e9188, 0x419ea3bd35385e2d},     /* -326 */
    {0xcf42894a5dce35ea, 0x52064cac828675b9}, {0x818995ce7aa0e1b2, 0x7343efebd1940993},     /* -324 */
    {0xa1ebfb4219491a1f, 0x1014ebe6c5f90bf8}, {0xca66fa129f9b60a6, 0xd41a26e077774ef6},     /* -322 */
    {0xfd00b897478238d0, 0x8920b098955522b4}, {0x9e20735e8cb16382, 0x55b46e5f5d5535b0},     /* -320 */
    {0xc5a890362fddbc62, 0xeb2189f734aa831d}, {0xf712b443bbd52b7b, 0xa5e9ec7501d523e4},     /* -318 */
    {0x9a6bb0aa55653b2d, 0x47b233c92125366e}, {0xc1069cd4eabe89f8, 0x999ec0bb696e840a},     /* -316 */
    {0xf148440a256e2c76, 0xc00670ea43ca250d}, {0x96cd2a865764dbca, 0x380406926a5e5728},     /* -314 */
    {0xbc807527ed3e12bc, 0xc605083704f5ecf2}, {0xeba09271e88d976b, 0xf7864a44c633682e},     /* -312 */
    {0x93445b8731587ea3, 0x7ab3ee6afbe0211d}, {0xb8157268fdae9e4c, 0x5960ea05bad82964},     /* -310 */
    {0xe61acf033d1a45df, 0x6fb92487298e33bd}, {0x8fd0c16206306bab, 0xa5d3b6d479f8e056},     /* -308 */
    {0xb3c4f1ba87bc8696, 0x8f48a4899877186c}, {0xe0b62e2929aba83c, 0x331acdabfe94de87},     /* -306 */
    {0x8c71dcd9ba0b4925, 0x9ff0c08b7f1d0b14}, {0xaf8e5410288e1b6f, 0x07ecf0ae5ee44dd9},     /* -304 */
    {0xdb71e91432b1a24a, 0xc9e82cd9f69d6150}, {0x892731ac9faf056e, 0xbe311c083a225cd2},     /* -302 */
    {0xab70fe17c79ac6ca, 0x6dbd630a48aaf406}, {0xd64d3d9db981787d, 0x092cbbccdad5b108},     /* -300 */
    {0x85f0468293f0eb4e, 0x25bbf56008c58ea5}, {0xa76c582338ed2621, 0xaf2af2b80af6f24e},     /* -298 */
    {0xd1476e2c07286faa, 0x1af5af660db4aee1}, {0x82cca4db847945ca, 0x50d98d9fc890ed4d},     /* -296 */
    {0xa37fce126597973c, 0xe50ff107bab528a0}, {0xcc5fc196fefd7d0c, 0x1e53ed49a96272c8},     /* -294 */
    {0xff77b1fcbebcdc4f, 0x25e8e89c13bb0f7a}, {0x9faacf3df73609b1, 0x77b191618c54e9ac},     /* -292 */
    {0xc795830d75038c1d, 0xd59df5b9ef6a2417}, {0xf97ae3d0d2446f25, 0x4b0573286b44ad1d},     /* -290 */
    {0x9becce62836ac577, 0x4ee367f9430aec32}, {0xc2e801fb244576d5, 0x229c41f793cda73f},     /* -288 */
    {0xf3a20279ed56d48a, 0x6b43527578c1110f}, {0x9845418c345644d6, 0x830a13896b78aaa9},     /* -286 */
    {0xbe5691ef416bd60c, 0x23cc986bc656d553}, {0xedec366b11c6cb8f, 0x2cbfbe86b7ec8aa8},     /* -284 */
    {0x94b3a202eb1c3f39, 0x7bf7d71432f3d6a9}, {0xb9e08a83a5e34f07, 0xdaf5ccd93fb0cc53},     /* -282 */
    {0xe858ad248f5c22c9, 0xd1b3400f8f9cff68}, {0x91376c36d99995be, 0x23100809b9c21fa1},     /* -280 */
    {0xb58547448ffffb2d, 0xabd40a0c2832a78a}, {0xe2e69915b3fff9f9, 0x16c90c8f323f516c},     /* -278 */
    {0x8dd01fad907ffc3b, 0xae3da7d97f6792e3}, {0xb1442798f49ffb4a, 0x99cd11cfdf41779c},     /* -276 */
    {0xdd95317f31c7fa1d, 0x40405643d711d583}, {0x8a7d3eef7f1cfc52, 0x482835ea666b2572},     /* -274 */
    {0xad1c8eab5ee43b66, 0xda3243650005eecf}, {0xd863b256369d4a40, 0x90bed43e40076a82},     /* -272 */
    {0x873e4f75e2224e68, 0x5a7744a6e804a291}, {0xa90de3535aaae202, 0x711515d0a205cb36},     /* -270 */
    {0xd3515c2831559a83, 0x0d5a5b44ca873e03}, {0x8412d9991ed58091, 0xe858790afe9486c2},     /* -268 */
    {0xa5178fff668ae0b6, 0x626e974dbe39a872}, {0xce5d73ff402d98e3, 0xfb0a3d212dc8128f},     /* -266 */
    {0x80fa687f881c7f8e, 0x7ce66634bc9d0b99}, {0xa139029f6a239f72, 0x1c1fffc1ebc44e80},     /* -264 */
    {0xc987434744ac874e, 0xa327ffb266b56220}, {0xfbe9141915d7a922, 0x4bf1ff9f0062baa8},     /* -262 */
    {0x9d71ac8fada6c9b5, 0x6f773fc3603db4a9}, {0xc4ce17b399107c22, 0xcb550fb4384d21d3},     /* -260 */
    {0xf6019da07f549b2b, 0x7e2a53a146606a48}, {0x99c102844f94e0fb, 0x2eda7444cbfc426d},     /* -258 */
    {0xc0314325637a1939, 0xfa911155fefb5308}, {0xf03d93eebc589f88, 0x793555ab7eba27ca},     /* -256 */
    {0x96267c7535b763b5, 0x4bc1558b2f3458de}, {0xbbb01b9283253ca2, 0x9eb1aaedfb016f16},     /* -254 */
    {0xea9c227723ee8bcb, 0x465e15a979c1cadc}, {0x92a1958a7675175f, 0x0bfacd89ec191ec9},     /* -252 */
    {0xb749faed14125d36, 0xcef980ec671f667b}, {0xe51c79a85916f484, 0x82b7e12780e7401a},     /* -250 */
    {0x8f31cc0937ae58d2, 0xd1b2ecb8b0908810}, {0xb2fe3f0b8599ef07, 0x861fa7e6dcb4aa15},     /* -248 */
    {0xdfbdcece67006ac9, 0x67a791e093e1d49a}, {0x8bd6a141006042bd, 0xe0c8bb2c5c6d24e0},     /* -246 */
    {0xaecc49914078536d, 0x58fae9f773886e18}, {0xda7f5bf590966848, 0xaf39a475506a899e},     /* -244 */
    {0x888f99797a5e012d, 0x6d8406c952429603}, {0xaab37fd7d8f58178, 0xc8e5087ba6d33b83},     /* -242 */
    {0xd5605fcdcf32e1d6, 0xfb1e4a9a90880a64}, {0x855c3be0a17fcd26, 0x5cf2eea09a55067f},     /* -240 */
    {0xa6b34ad8c9dfc06f, 0xf42faa48c0ea481e}, {0xd0601d8efc57b08b, 0xf13b94daf124da26},     /* -238 */
    {0x823c12795db6ce57, 0x76c53d08d6b70858}, {0xa2cb1717b52481ed, 0x54768c4b0c64ca6e},     /* -236 */
    {0xcb7ddcdda26da268, 0xa9942f5dcf7dfd09}, {0xfe5d54150b090b02, 0xd3f93b35435d7c4c},     /* -234 */
    {0x9efa548d26e5a6e1, 0xc47bc5014a1a6daf}, {0xc6b8e9b0709f109a, 0x359ab6419ca1091b},     /* -232 */
    {0xf867241c8cc6d4c0, 0xc30163d203c94b62}, {0x9b407691d7fc44f8, 0x79e0de63425dcf1d},     /* -230 */
    {0xc21094364dfb5636, 0x985915fc12f542e4}, {0xf294b943e17a2bc4, 0x3e6f5b7b17b2939d},     /* -228 */
    {0x979cf3ca6cec5b5a, 0xa705992ceecf9c42}, {0xbd8430bd08277231, 0x50c6ff782a838353},     /* -226 */
    {0xece53cec4a314ebd, 0xa4f8bf5635246428}, {0x940f4613ae5ed136, 0x871b7795e136be99},     /* -224 */
    {0xb913179899f68584, 0x28e2557b59846e3f}, {0xe757dd7ec07426e5, 0x331aeada2fe589cf},     /* -222 */
    {0x9096ea6f3848984f, 0x3ff0d2c85def7621}, {0xb4bca50b065abe63, 0x0fed077a756b53a9},     /* -220 */
    {0xe1ebce4dc7f16dfb, 0xd3e8495912c62894}, {0x8d3360f09cf6e4bd, 0x64712dd7abbbd95c},     /* -218 */
    {0xb080392cc4349dec, 0xbd8d794d96aacfb3}, {0xdca04777f541c567, 0xecf0d7a0fc5583a0},     /* -216 */
    {0x89e42caaf9491b60, 0xf41686c49db57244}, {0xac5d37d5b79b6239, 0x311c2875c522ced5},     /* -214 */
    {0xd77485cb25823ac7, 0x7d633293366b828b}, {0x86a8d39ef77164bc, 0xae5dff9c02033197},     /* -212 */
    {0xa8530886b54dbdeb, 0xd9f57f830283fdfc}, {0xd267caa862a12d66, 0xd072df63c324fd7b},     /* -210 */
    {0x8380dea93da4bc60, 0x4247cb9e59f71e6d}, {0xa46116538d0deb78, 0x52d9be85f074e608},     /* -208 */
    {0xcd795be870516656, 0x67902e276c921f8b}, {0x806bd9714632dff6, 0x00ba1cd8a3db53b6},     /* -206 */
    {0xa086cfcd97bf97f3, 0x80e8a40eccd228a4}, {0xc8a883c0fdaf7df0, 0x6122cd128006b2cd},     /* -204 */
    {0xfad2a4b13d1b5d6c, 0x796b805720085f81}, {0x9cc3a6eec6311a63, 0xcbe3303674053bb0},     /* -202 */
    {0xc3f490aa77bd60fc, 0xbedbfc4411068a9c}, {0xf4f1b4d515acb93b, 0xee92fb5515482d44},     /* -200 */
    {0x991711052d8bf3c5, 0x751bdd152d4d1c4a}, {0xbf5cd54678eef0b6, 0xd262d45a78a0635d},     /* -198 */
    {0xef340a98172aace4, 0x86fb897116c87c34}, {0x9580869f0e7aac0e, 0xd45d35e6ae3d4da0},     /* -196 */
    {0xbae0a846d2195712, 0x8974836059cca109}, {0xe998d258869facd7, 0x2bd1a438703fc94b},     /* -194 */
    {0x91ff83775423cc06, 0x7b6306a34627ddcf}, {0xb67f6455292cbf08, 0x1a3bc84c17b1d542},     /* -192 */
    {0xe41f3d6a7377eeca, 0x20caba5f1d9e4a93}, {0x8e938662882af53e, 0x547eb47b7282ee9c},     /* -190 */
    {0xb23867fb2a35b28d, 0xe99e619a4f23aa43}, {0xdec681f9f4c31f31, 0x6405fa00e2ec94d4},     /* -188 */
    {0x8b3c113c38f9f37e, 0xde83bc408dd3dd04}, {0xae0b158b4738705e, 0x9624ab50b148d445},     /* -186 */
    {0xd98ddaee19068c76, 0x3badd624dd9b0957}, {0x87f8a8d4cfa417c9, 0xe54ca5d70a80e5d6},     /* -184 */
    {0xa9f6d30a038d1dbc, 0x5e9fcf4ccd211f4c}, {0xd47487cc8470652b, 0x7647c3200069671f},     /* -182 */
    {0x84c8d4dfd2c63f3b, 0x29ecd9f40041e073}, {0xa5fb0a17c777cf09, 0xf468107100525890},     /* -180 */
    {0xcf79cc9db955c2cc, 0x7182148d4066eeb4}, {0x81ac1fe293d599bf, 0xc6f14cd848405530},     /* -178 */
    {0xa21727db38cb002f, 0xb8ada00e5a506a7c}, {0xca9cf1d206fdc03b, 0xa6d90811f0e4851c},     /* -176 */
    {0xfd442e4688bd304a, 0x908f4a166d1da663}, {0x9e4a9cec15763e2e, 0x9a598e4e043287fe},     /* -174 */
    {0xc5dd44271ad3cdba, 0x40eff1e1853f29fd}, {0xf7549530e188c128, 0xd12bee59e68ef47c},     /* -172 */
    {0x9a94dd3e8cf578b9, 0x82bb74f8301958ce}, {0xc13a148e3032d6e7, 0xe36a52363c1faf01},     /* -170 */
    {0xf18899b1bc3f8ca1, 0xdc44e6c3cb279ac1}, {0x96f5600f15a7b7e5, 0x29ab103a5ef8c0b9},     /* -168 */
    {0xbcb2b812db11a5de, 0x7415d448f6b6f0e7}, {0xebdf661791d60f56, 0x111b495b3464ad21},     /* -166 */
    {0x936b9fcebb25c995, 0xcab10dd900beec34}, {0xb84687c269ef3bfb, 0x3d5d514f40eea742},     /* -164 */
    {0xe65829b3046b0afa, 0x0cb4a5a3112a5112}, {0x8ff71a0fe2c2e6dc, 0x47f0e785eaba72ab},     /* -162 */
    {0xb3f4e093db73a093, 0x59ed216765690f56}, {0xe0f218b8d25088b8, 0x306869c13ec3532c},     /* -160 */
    {0x8c974f7383725573, 0x1e414218c73a13fb}, {0xafbd2350644eeacf, 0xe5d1929ef90898fa},     /* -158 */
    {0xdbac6c247d62a583, 0xdf45f746b74abf39}, {0x894bc396ce5da772, 0x6b8bba8c328eb783},     /* -156 */
    {0xab9eb47c81f5114f, 0x066ea92f3f326564}, {0xd686619ba27255a2, 0xc80a537b0efefebd},     /* -154 */
    {0x8613fd0145877585, 0xbd06742ce95f5f36}, {0xa798fc4196e952e7, 0x2c48113823b73704},     /* -152 */
    {0xd17f3b51fca3a7a0, 0xf75a15862ca504c5}, {0x82ef85133de648c4, 0x9a984d73dbe722fb},     /* -150 */
    {0xa3ab66580d5fdaf5, 0xc13e60d0d2e0ebba}, {0xcc963fee10b7d1b3, 0x318df905079926a8},     /* -148 */
    {0xffbbcfe994e5c61f, 0xfdf17746497f7052}, {0x9fd561f1fd0f9bd3, 0xfeb6ea8bedefa633},     /* -146 */
    {0xc7caba6e7c5382c8, 0xfe64a52ee96b8fc0}, {0xf9bd690a1b68637b, 0x3dfdce7aa3c673b0},     /* -144 */
    {0x9c1661a651213e2d, 0x06bea10ca65c084e}, {0xc31bfa0fe5698db8, 0x486e494fcff30a62},     /* -142 */
    {0xf3e2f893dec3f126, 0x5a89dba3c3efccfa}, {0x986ddb5c6b3a76b7, 0xf89629465a75e01c},     /* -140 */
    {0xbe89523386091465, 0xf6bbb397f1135823}, {0xee2ba6c0678b597f, 0x746aa07ded582e2c},     /* -138 */
    {0x94db483840b717ef, 0xa8c2a44eb4571cdc}, {0xba121a4650e4ddeb, 0x92f34d62616ce413},     /* -136 */
    {0xe896a0d7e51e1566, 0x77b020baf9c81d17}, {0x915e2486ef32cd60, 0x0ace1474dc1d122e},     /* -134 */
    {0xb5b5ada8aaff80b8, 0x0d819992132456ba}, {0xe3231912d5bf60e6, 0x10e1fff697ed6c69},     /* -132 */
    {0x8df5efabc5979c8f, 0xca8d3ffa1ef463c1}, {0xb1736b96b6fd83b3, 0xbd308ff8a6b17cb2},     /* -130 */
    {0xddd0467c64bce4a0, 0xac7cb3f6d05ddbde}, {0x8aa22c0dbef60ee4, 0x6bcdf07a423aa96b},     /* -128 */
    {0xad4ab7112eb3929d, 0x86c16c98d2c953c6}, {0xd89d64d57a607744, 0xe871c7bf077ba8b7},     /* -126 */
    {0x87625f056c7c4a8b, 0x11471cd764ad4972}, {0xa93af6c6c79b5d2d, 0xd598e40d3dd89bcf},     /* -124 */
    {0xd389b47879823479, 0x4aff1d108d4ec2c3}, {0x843610cb4bf160cb, 0xcedf722a585139ba},     /* -122 */
    {0xa54394fe1eedb8fe, 0xc2974eb4ee658828}, {0xce947a3da6a9273e, 0x733d226229feea32},     /* -120 */
    {0x811ccc668829b887, 0x0806357d5a3f525f}, {0xa163ff802a3426a8, 0xca07c2dcb0cf26f7},     /* -118 */
    {0xc9bcff6034c13052, 0xfc89b393dd02f0b5}, {0xfc2c3f3841f17c67, 0xbbac2078d443ace2},     /* -116 */
    {0x9d9ba7832936edc0, 0xd54b944b84aa4c0d}, {0xc5029163f384a931, 0x0a9e795e65d4df11},     /* -114 */
    {0xf64335bcf065d37d, 0x4d4617b5ff4a16d5}, {0x99ea0196163fa42e, 0x504bced1bf8e4e45},     /* -112 */
    {0xc06481fb9bcf8d39, 0xe45ec2862f71e1d6}, {0xf07da27a82c37088, 0x5d767327bb4e5a4c},     /* -110 */
    {0x964e858c91ba2655, 0x3a6a07f8d510f86f}, {0xbbe226efb628afea, 0x890489f70a55368b},     /* -108 */
    {0xeadab0aba3b2dbe5, 0x2b45ac74ccea842e}, {0x92c8ae6b464fc96f, 0x3b0b8bc90012929d},     /* -106 */
    {0xb77ada0617e3bbcb, 0x09ce6ebb40173744}, {0xe55990879ddcaabd, 0xcc420a6a101d0515},     /* -104 */
    {0x8f57fa54c2a9eab6, 0x9fa946824a12232d}, {0xb32df8e9f3546564, 0x47939822dc96abf9},     /* -102 */
    {0xdff9772470297ebd, 0x59787e2b93bc56f7}, {0x8bfbea76c619ef36, 0x57eb4edb3c55b65a},     /* -100 */
    {0xaefae51477a06b03, 0xede622920b6b23f1}, {0xdab99e59958885c4, 0xe95fab368e45eced},     /* -98 */
    {0x88b402f7fd75539b, 0x11dbcb0218ebb414}, {0xaae103b5fcd2a881, 0xd652bdc29f26a119},     /* -96 */
    {0xd59944a37c0752a2, 0x4be76d3346f0495f}, {0x857fcae62d8493a5, 0x6f70a4400c562ddb},     /* -94 */
    {0xa6dfbd9fb8e5b88e, 0xcb4ccd500f6bb952}, {0xd097ad07a71f26b2, 0x7e2000a41346a7a7},     /* -92 */
    {0x825ecc24c873782f, 0x8ed400668c0c28c8}, {0xa2f67f2dfa90563b, 0x728900802f0f32fa},     /* -90 */
    {0xcbb41ef979346bca, 0x4f2b40a03ad2ffb9}, {0xfea126b7d78186bc, 0xe2f610c84987bfa8},     /* -88 */
    {0x9f24b832e6b0f436, 0x0dd9ca7d2df4d7c9}, {0xc6ede63fa05d3143, 0x91503d1c79720dbb},     /* -86 */
    {0xf8a95fcf88747d94, 0x75a44c6397ce912a}, {0x9b69dbe1b548ce7c, 0xc986afbe3ee11aba},     /* -84 */
    {0xc24452da229b021b, 0xfbe85badce996168}, {0xf2d56790ab41c2a2, 0xfae27299423fb9c3},     /* -82 */
    {0x97c560ba6b0919a5, 0xdccd879fc967d41a}, {0xbdb6b8e905cb600f, 0x5400e987bbc1c920},     /* -80 */
    {0xed246723473e3813, 0x290123e9aab23b68}, {0x9436c0760c86e30b, 0xf9a0b6720aaf6521},     /* -78 */
    {0xb94470938fa89bce, 0xf808e40e8d5b3e69}, {0xe7958cb87392c2c2, 0xb60b1d1230b20e04},     /* -76 */
    {0x90bd77f3483bb9b9, 0xb1c6f22b5e6f48c2}, {0xb4ecd5f01a4aa828, 0x1e38aeb6360b1af3},     /* -74 */
    {0xe2280b6c20dd5232, 0x25c6da63c38de1b0}, {0x8d590723948a535f, 0x579c487e5a38ad0e},     /* -72 */
    {0xb0af48ec79ace837, 0x2d835a9df0c6d851}, {0xdcdb1b2798182244, 0xf8e431456cf88e65},     /* -70 */
    {0x8a08f0f8bf0f156b, 0x1b8e9ecb641b58ff}, {0xac8b2d36eed2dac5, 0xe272467e3d222f3f},     /* -68 */
    {0xd7adf884aa879177, 0x5b0ed81dcc6abb0f}, {0x86ccbb52ea94baea, 0x98e947129fc2b4e9},     /* -66 */
    {0xa87fea27a539e9a5, 0x3f2398d747b36224}, {0xd29fe4b18e88640e, 0x8eec7f0d19a03aad},     /* -64 */
    {0x83a3eeeef9153e89, 0x1953cf68300424ac}, {0xa48ceaaab75a8e2b, 0x5fa8c3423c052dd7},     /* -62 */
    {0xcdb02555653131b6, 0x3792f412cb06794d}, {0x808e17555f3ebf11, 0xe2bbd88bbee40bd0},     /* -60 */
    {0xa0b19d2ab70e6ed6, 0x5b6aceaeae9d0ec4}, {0xc8de047564d20a8b, 0xf245825a5a445275},     /* -58 */
    {0xfb158592be068d2e, 0xeed6e2f0f0d56712}, {0x9ced737bb6c4183d, 0x55464dd69685606b},     /* -56 */
    {0xc428d05aa4751e4c, 0xaa97e14c3c26b886}, {0xf53304714d9265df, 0xd53dd99f4b3066a8},     /* -54 */
    {0x993fe2c6d07b7fab, 0xe546a8038efe4029}, {0xbf8fdb78849a5f96, 0xde98520472bdd033},     /* -52 */
    {0xef73d256a5c0f77c, 0x963e66858f6d4440}, {0x95a8637627989aad, 0xdde7001379a44aa8},     /* -50 */
    {0xbb127c53b17ec159, 0x5560c018580d5d52}, {0xe9d71b689dde71af, 0xaab8f01e6e10b4a6},     /* -48 */
    {0x9226712162ab070d, 0xcab3961304ca70e8}, {0xb6b00d69bb55c8d1, 0x3d607b97c5fd0d22},     /* -46 */
    {0xe45c10c42a2b3b05, 0x8cb89a7db77c506a}, {0x8eb98a7a9a5b04e3, 0x77f3608e92adb242},     /* -44 */
    {0xb267ed1940f1c61c, 0x55f038b237591ed3}, {0xdf01e85f912e37a3, 0x6b6c46dec52f6688},     /* -42 */
    {0x8b61313bbabce2c6, 0x2323ac4b3b3da015}, {0xae397d8aa96c1b77, 0xabec975e0a0d081a},     /* -40 */
    {0xd9c7dced53c72255, 0x96e7bd358c904a21}, {0x881cea14545c7575, 0x7e50d64177da2e54},     /* -38 */
    {0xaa242499697392d2, 0xdde50bd1d5d0b9e9}, {0xd4ad2dbfc3d07787, 0x955e4ec64b44e864},     /* -36 */
    {0x84ec3c97da624ab4, 0xbd5af13bef0b113e}, {0xa6274bbdd0fadd61, 0xecb1ad8aeacdd58e},     /* -34 */
    {0xcfb11ead453994ba, 0x67de18eda5814af2}, {0x81ceb32c4b43fcf4, 0x80eacf948770ced7},     /* -32 */
    {0xa2425ff75e14fc31, 0xa1258379a94d028d}, {0xcad2f7f5359a3b3e, 0x096ee45813a04330},     /* -30 */
    {0xfd87b5f28300ca0d, 0x8bca9d6e188853fc}, {0x9e74d1b791e07e48, 0x775ea264cf55347d},     /* -28 */
    {0xc612062576589dda, 0x95364afe032a819d}, {0xf79687aed3eec551, 0x3a83ddbd83f52204},     /* -26 */
    {0x9abe14cd44753b52, 0xc4926a9672793542}, {0xc16d9a0095928a27, 0x75b7053c0f178293},     /* -24 */
    {0xf1c90080baf72cb1, 0x5324c68b12dd6338}, {0x971da05074da7bee, 0xd3f6fc16ebca5e03},     /* -22 */
    {0xbce5086492111aea, 0x88f4bb1ca6bcf584}, {0xec1e4a7db69561a5, 0x2b31e9e3d06c32e5},     /* -20 */
    {0x9392ee8e921d5d07, 0x3aff322e62439fcf}, {0xb877aa3236a4b449, 0x09befeb9fad487c2},     /* -18 */
    {0xe69594bec44de15b, 0x4c2ebe687989a9b3}, {0x901d7cf73ab0acd9, 0x0f9d37014bf60a10},     /* -16 */
    {0xb424dc35095cd80f, 0x538484c19ef38c94}, {0xe12e13424bb40e13, 0x2865a5f206b06fb9},     /* -14 */
    {0x8cbccc096f5088cb, 0xf93f87b7442e45d3}, {0xafebff0bcb24aafe, 0xf78f69a51539d748},     /* -12 */
    {0xdbe6fecebdedd5be, 0xb573440e5a884d1b}, {0x89705f4136b4a597, 0x31680a88f8953030},     /* -10 */
    {0xabcc77118461cefc, 0xfdc20d2b36ba7c3d}, {0xd6bf94d5e57a42bc, 0x3d32907604691b4c},     /* -8 */
    {0x8637bd05af6c69b5, 0xa63f9a49c2c1b10f}, {0xa7c5ac471b478423, 0x0fcf80dc33721d53},     /* -6 */
    {0xd1b71758e219652b, 0xd3c36113404ea4a8}, {0x83126e978d4fdf3b, 0x645a1cac083126e9},     /* -4 */
    {0xa3d70a3d70a3d70a, 0x3d70a3d70a3d70a3}, {0xcccccccccccccccc, 0xcccccccccccccccc},     /* -2 */
    {0x8000000000000000, 0x0000000000000000}, {0xa000000000000000, 0x0000000000000000},     /* 0 */
    {0xc800000000000000, 0x0000000000000000}, {0xfa00000000000000, 0x0000000000000000},     /* 2 */
    {0x9c40000000000000, 0x0000000000000000}, {0xc350000000000000, 0x0000000000000000},     /* 4 */
    {0xf424000000000000, 0x0000000000000000}, {0x9896800000000000, 0x0000000000000000},     /* 6 */
    {0xbebc200000000000, 0x0000000000000000}, {0xee6b280000000000, 0x0000000000000000},     /* 8 */
    {0x9502f90000000000, 0x0000000000000000}, {0xba43b74000000000, 0x0000000000000000},     /* 10 */
    {0xe8d4a51000000000, 0x0000000000000000}, {0x9184e72a00000000, 0x0000000000000000},     /* 12 */
    {0xb5e620f480000000, 0x0000000000000000}, {0xe35fa931a0000000, 0x0000000000000000},     /* 14 */
    {0x8e1bc9bf04000000, 0x0000000000000000}, {0xb1a2bc2ec5000000, 0x0000000000000000},     /* 16 */
    {0xde0b6b3a76400000, 0x0000000000000000}, {0x8ac7230489e80000, 0x0000000000000000},     /* 18 */
    {0xad78ebc5ac620000, 0x0000000000000000}, {0xd8d726b7177a8000, 0x0000000000000000},     /* 20 */
    {0x878678326eac9000, 0x0000000000000000}, {0xa968163f0a57b400, 0x0000000000000000},     /* 22 */
    {0xd3c21bcecceda100, 0x0000000000000000}, {0x84595161401484a0, 0x0000000000000000},     /* 24 */
    {0xa56fa5b99019a5c8, 0x0000000000000000}, {0xcecb8f27f4200f3a, 0x0000000000000000},     /* 26 */
    {0x813f3978f8940984, 0x4000000000000000}, {0xa18f07d736b90be5, 0x5000000000000000},     /* 28 */
    {0xc9f2c9cd04674ede, 0xa400000000000000}, {0xfc6f7c4045812296, 0x4d00000000000000},     /* 30 */
    {0x9dc5ada82b70b59d, 0xf020000000000000}, {0xc5371912364ce305, 0x6c28000000000000},     /* 32 */
    {0xf684df56c3e01bc6, 0xc732000000000000}, {0x9a130b963a6c115c, 0x3c7f400000000000},     /* 34 */
    {0xc097ce7bc90715b3, 0x4b9f100000000000}, {0xf0bdc21abb48db20, 0x1e86d40000000000},     /* 36 */
    {0x96769950b50d88f4, 0x1314448000000000}, {0xbc143fa4e250eb31, 0x17d955a000000000},     /* 38 */
    {0xeb194f8e1ae525fd, 0x5dcfab0800000000}, {0x92efd1b8d0cf37be, 0x5aa1cae500000000},     /* 40 */
    {0xb7abc627050305ad, 0xf14a3d9e40000000}, {0xe596b7b0c643c719, 0x6d9ccd05d0000000},     /* 42 */
    {0x8f7e32ce7bea5c6f, 0xe4820023a2000000}, {0xb35dbf821ae4f38b, 0xdda2802c8a800000},     /* 44 */
    {0xe0352f62a19e306e, 0xd50b2037ad200000}, {0x8c213d9da502de45, 0x4526f422cc340000},     /* 46 */
    {0xaf298d050e4395d6, 0x9670b12b7f410000}, {0xdaf3f04651d47b4c, 0x3c0cdd765f114000},     /* 48 */
    {0x88d8762bf324cd0f, 0xa5880a69fb6ac800}, {0xab0e93b6efee0053, 0x8eea0d047a457a00},     /* 50 */
    {0xd5d238a4abe98068, 0x72a4904598d6d880}, {0x85a36366eb71f041, 0x47a6da2b7f864750},     /* 52 */
    {0xa70c3c40a64e6c51, 0x999090b65f67d924}, {0xd0cf4b50cfe20765, 0xfff4b4e3f741cf6d},     /* 54 */
    {0x82818f1281ed449f, 0xbff8f10e7a8921a4}, {0xa321f2d7226895c7, 0xaff72d52192b6a0d},     /* 56 */
    {0xcbea6f8ceb02bb39, 0x9bf4f8a69f764490}, {0xfee50b7025c36a08, 0x02f236d04753d5b4},     /* 58 */
    {0x9f4f2726179a2245, 0x01d762422c946590}, {0xc722f0ef9d80aad6, 0x424d3ad2b7b97ef5},     /* 60 */
    {0xf8ebad2b84e0d58b, 0xd2e0898765a7deb2}, {0x9b934c3b330c8577, 0x63cc55f49f88eb2f},     /* 62 */
    {0xc2781f49ffcfa6d5, 0x3cbf6b71c76b25fb}, {0xf316271c7fc3908a, 0x8bef464e3945ef7a},     /* 64 */
    {0x97edd871cfda3a56, 0x97758bf0e3cbb5ac}, {0xbde94e8e43d0c8ec, 0x3d52eeed1cbea317},     /* 66 */
    {0xed63a231d4c4fb27, 0x4ca7aaa863ee4bdd}, {0x945e455f24fb1cf8, 0x8fe8caa93e74ef6a},     /* 68 */
    {0xb975d6b6ee39e436, 0xb3e2fd538e122b44}, {0xe7d34c64a9c85d44, 0x60dbbca87196b616},     /* 70 */
    {0x90e40fbeea1d3a4a, 0xbc8955e946fe31cd}, {0xb51d13aea4a488dd, 0x6babab6398bdbe41},     /* 72 */
    {0xe264589a4dcdab14, 0xc696963c7eed2dd1}, {0x8d7eb76070a08aec, 0xfc1e1de5cf543ca2},     /* 74 */
    {0xb0de65388cc8ada8, 0x3b25a55f43294bcb}, {0xdd15fe86affad912, 0x49ef0eb713f39ebe},     /* 76 */
    {0x8a2dbf142dfcc7ab, 0x6e3569326c784337}, {0xacb92ed9397bf996, 0x49c2c37f07965404},     /* 78 */
    {0xd7e77a8f87daf7fb, 0xdc33745ec97be906}, {0x86f0ac99b4e8dafd, 0x69a028bb3ded71a3},     /* 80 */
    {0xa8acd7c0222311bc, 0xc40832ea0d68ce0c}, {0xd2d80db02aabd62b, 0xf50a3fa490c30190},     /* 82 */
    {0x83c7088e1aab65db, 0x792667c6da79e0fa}, {0xa4b8cab1a1563f52, 0x577001b891185938},     /* 84 */
    {0xcde6fd5e09abcf26, 0xed4c0226b55e6f86}, {0x80b05e5ac60b6178, 0x544f8158315b05b4},     /* 86 */
    {0xa0dc75f1778e39d6, 0x696361ae3db1c721}, {0xc913936dd571c84c, 0x03bc3a19cd1e38e9},     /* 88 */
    {0xfb5878494ace3a5f, 0x04ab48a04065c723}, {0x9d174b2dcec0e47b, 0x62eb0d64283f9c76},     /* 90 */
    {0xc45d1df942711d9a, 0x3ba5d0bd324f8394}, {0xf5746577930d6500, 0xca8f44ec7ee36479},     /* 92 */
    {0x9968bf6abbe85f20, 0x7e998b13cf4e1ecb}, {0xbfc2ef456ae276e8, 0x9e3fedd8c321a67e},     /* 94 */
    {0xefb3ab16c59b14a2, 0xc5cfe94ef3ea101e}, {0x95d04aee3b80ece5, 0xbba1f1d158724a12},     /* 96 */
    {0xbb445da9ca61281f, 0x2a8a6e45ae8edc97}, {0xea1575143cf97226, 0xf52d09d71a3293bd},     /* 98 */
    {0x924d692ca61be758, 0x593c2626705f9c56}, {0xb6e0c377cfa2e12e, 0x6f8b2fb00c77836c},     /* 100 */
    {0xe498f455c38b997a, 0x0b6dfb9c0f956447}, {0x8edf98b59a373fec, 0x4724bd4189bd5eac},     /* 102 */
    {0xb2977ee300c50fe7, 0x58edec91ec2cb657}, {0xdf3d5e9bc0f653e1, 0x2f2967b66737e3ed},     /* 104 */
    {0x8b865b215899f46c, 0xbd79e0d20082ee74}, {0xae67f1e9aec07187, 0xecd8590680a3aa11},     /* 106 */
    {0xda01ee641a708de9, 0xe80e6f4820cc9495}, {0x884134fe908658b2, 0x3109058d147fdcdd},     /* 108 */
    {0xaa51823e34a7eede, 0xbd4b46f0599fd415}, {0xd4e5e2cdc1d1ea96, 0x6c9e18ac7007c91a},     /* 110 */
    {0x850fadc09923329e, 0x03e2cf6bc604ddb0}, {0xa6539930bf6bff45, 0x84db8346b786151c},     /* 112 */
    {0xcfe87f7cef46ff16, 0xe612641865679a63}, {0x81f14fae158c5f6e, 0x4fcb7e8f3f60c07e},     /* 114 */
    {0xa26da3999aef7749, 0xe3be5e330f38f09d}, {0xcb090c8001ab551c, 0x5cadf5bfd3072cc5},     /* 116 */
    {0xfdcb4fa002162a63, 0x73d9732fc7c8f7f6}, {0x9e9f11c4014dda7e, 0x2867e7fddcdd9afa},     /* 118 */
    {0xc646d63501a1511d, 0xb281e1fd541501b8}, {0xf7d88bc24209a565, 0x1f225a7ca91a4226},     /* 120 */
    {0x9ae757596946075f, 0x3375788de9b06958}, {0xc1a12d2fc3978937, 0x0052d6b1641c83ae},     /* 122 */
    {0xf209787bb47d6b84, 0xc0678c5dbd23a49a}, {0x9745eb4d50ce6332, 0xf840b7ba963646e0},     /* 124 */
    {0xbd176620a501fbff, 0xb650e5a93bc3d898}, {0xec5d3fa8ce427aff, 0xa3e51f138ab4cebe},     /* 126 */
    {0x93ba47c980e98cdf, 0xc66f336c36b10137}, {0xb8a8d9bbe123f017, 0xb80b0047445d4184},     /* 128 */
    {0xe6d3102ad96cec1d, 0xa60dc059157491e5}, {0x9043ea1ac7e41392, 0x87c89837ad68db2f},     /* 130 */
    {0xb454e4a179dd1877, 0x29babe4598c311fb}, {0xe16a1dc9d8545e94, 0xf4296dd6fef3d67a},     /* 132 */
    {0x8ce2529e2734bb1d, 0x1899e4a65f58660c}, {0xb01ae745b101e9e4, 0x5ec05dcff72e7f8f},     /* 134 */
    {0xdc21a1171d42645d, 0x76707543f4fa1f73}, {0x899504ae72497eba, 0x6a06494a791c53a8},     /* 136 */
    {0xabfa45da0edbde69, 0x0487db9d17636892}, {0xd6f8d7509292d603, 0x45a9d2845d3c42b6},     /* 138 */
    {0x865b86925b9bc5c2, 0x0b8a2392ba45a9b2}, {0xa7f26836f282b732, 0x8e6cac7768d7141e},     /* 140 */
    {0xd1ef0244af2364ff, 0x3207d795430cd926}, {0x8335616aed761f1f, 0x7f44e6bd49e807b8},     /* 142 */
    {0xa402b9c5a8d3a6e7, 0x5f16206c9c6209a6}, {0xcd036837130890a1, 0x36dba887c37a8c0f},     /* 144 */
    {0x802221226be55a64, 0xc2494954da2c9789}, {0xa02aa96b06deb0fd, 0xf2db9baa10b7bd6c},     /* 146 */
    {0xc83553c5c8965d3d, 0x6f92829494e5acc7}, {0xfa42a8b73abbf48c, 0xcb772339ba1f17f9},     /* 148 */
    {0x9c69a97284b578d7, 0xff2a760414536efb}, {0xc38413cf25e2d70d, 0xfef5138519684aba},     /* 150 */
    {0xf46518c2ef5b8cd1, 0x7eb258665fc25d69}, {0x98bf2f79d5993802, 0xef2f773ffbd97a61},     /* 152 */
    {0xbeeefb584aff8603, 0xaafb550ffacfd8fa}, {0xeeaaba2e5dbf6784, 0x95ba2a53f983cf38},     /* 154 */
    {0x952ab45cfa97a0b2, 0xdd945a747bf26183}, {0xba756174393d88df, 0x94f971119aeef9e4},     /* 156 */
    {0xe912b9d1478ceb17, 0x7a37cd5601aab85d}, {0x91abb422ccb812ee, 0xac62e055c10ab33a},     /* 158 */
    {0xb616a12b7fe617aa, 0x577b986b314d6009}, {0xe39c49765fdf9d94, 0xed5a7e85fda0b80b},     /* 160 */
    {0x8e41ade9fbebc27d, 0x14588f13be847307}, {0xb1d219647ae6b31c, 0x596eb2d8ae258fc8},     /* 162 */
    {0xde469fbd99a05fe3, 0x6fca5f8ed9aef3bb}, {0x8aec23d680043bee, 0x25de7bb9480d5854},     /* 164 */
    {0xada72ccc20054ae9, 0xaf561aa79a10ae6a}, {0xd910f7ff28069da4, 0x1b2ba1518094da04},     /* 166 */
    {0x87aa9aff79042286, 0x90fb44d2f05d0842}, {0xa99541bf57452b28, 0x353a1607ac744a53},     /* 168 */
    {0xd3fa922f2d1675f2, 0x42889b8997915ce8}, {0x847c9b5d7c2e09b7, 0x69956135febada11},     /* 170 */
    {0xa59bc234db398c25, 0x43fab9837e699095}, {0xcf02b2c21207ef2e, 0x94f967e45e03f4bb},     /* 172 */
    {0x8161afb94b44f57d, 0x1d1be0eebac278f5}, {0xa1ba1ba79e1632dc, 0x6462d92a69731732},     /* 174 */
    {0xca28a291859bbf93, 0x7d7b8f7503cfdcfe}, {0xfcb2cb35e702af78, 0x5cda735244c3d43e},     /* 176 */
    {0x9defbf01b061adab, 0x3a0888136afa64a7}, {0xc56baec21c7a1916, 0x088aaa1845b8fdd0},     /* 178 */
    {0xf6c69a72a3989f5b, 0x8aad549e57273d45}, {0x9a3c2087a63f6399, 0x36ac54e2f678864b},     /* 180 */
    {0xc0cb28a98fcf3c7f, 0x84576a1bb416a7dd}, {0xf0fdf2d3f3c30b9f, 0x656d44a2a11c51d5},     /* 182 */
    {0x969eb7c47859e743, 0x9f644ae5a4b1b325}, {0xbc4665b596706114, 0x873d5d9f0dde1fee},     /* 184 */
    {0xeb57ff22fc0c7959, 0xa90cb506d155a7ea}, {0x9316ff75dd87cbd8, 0x09a7f12442d588f2},     /* 186 */
    {0xb7dcbf5354e9bece, 0x0c11ed6d538aeb2f}, {0xe5d3ef282a242e81, 0x8f1668c8a86da5fa},     /* 188 */
    {0x8fa475791a569d10, 0xf96e017d694487bc}, {0xb38d92d760ec4455, 0x37c981dcc395a9ac},     /* 190 */
    {0xe070f78d3927556a, 0x85bbe253f47b1417}, {0x8c469ab843b89562, 0x93956d7478ccec8e},     /* 192 */
    {0xaf58416654a6babb, 0x387ac8d1970027b2}, {0xdb2e51bfe9d0696a, 0x06997b05fcc0319e},     /* 194 */
    {0x88fcf317f22241e2, 0x441fece3bdf81f03}, {0xab3c2fddeeaad25a, 0xd527e81cad7626c3},     /* 196 */
    {0xd60b3bd56a5586f1, 0x8a71e223d8d3b074}, {0x85c7056562757456, 0xf6872d5667844e49},     /* 198 */
    {0xa738c6bebb12d16c, 0xb428f8ac016561db}, {0xd106f86e69d785c7, 0xe13336d701beba52},     /* 200 */
    {0x82a45b450226b39c, 0xecc0024661173473}, {0xa34d721642b06084, 0x27f002d7f95d0190},     /* 202 */
    {0xcc20ce9bd35c78a5, 0x31ec038df7b441f4}, {0xff290242c83396ce, 0x7e67047175a15271},     /* 204 */
    {0x9f79a169bd203e41, 0x0f0062c6e984d386}, {0xc75809c42c684dd1, 0x52c07b78a3e60868},     /* 206 */
    {0xf92e0c3537826145, 0xa7709a56ccdf8a82}, {0x9bbcc7a142b17ccb, 0x88a66076400bb691},     /* 208 */
    {0xc2abf989935ddbfe, 0x6acff893d00ea435}, {0xf356f7ebf83552fe, 0x0583f6b8c4124d43},     /* 210 */
    {0x98165af37b2153de, 0xc3727a337a8b704a}, {0xbe1bf1b059e9a8d6, 0x744f18c0592e4c5c},     /* 212 */
    {0xeda2ee1c7064130c, 0x1162def06f79df73}, {0x9485d4d1c63e8be7, 0x8addcb5645ac2ba8},     /* 214 */
    {0xb9a74a0637ce2ee1, 0x6d953e2bd7173692}, {0xe8111c87c5c1ba99, 0xc8fa8db6ccdd0437},     /* 216 */
    {0x910ab1d4db9914a0, 0x1d9c9892400a22a2}, {0xb54d5e4a127f59c8, 0x2503beb6d00cab4b},     /* 218 */
    {0xe2a0b5dc971f303a, 0x2e44ae64840fd61d}, {0x8da471a9de737e24, 0x5ceaecfed289e5d2},     /* 220 */
    {0xb10d8e1456105dad, 0x7425a83e872c5f47}, {0xdd50f1996b947518, 0xd12f124e28f77719},     /* 222 */
    {0x8a5296ffe33cc92f, 0x82bd6b70d99aaa6f}, {0xace73cbfdc0bfb7b, 0x636cc64d1001550b},     /* 224 */
    {0xd8210befd30efa5a, 0x3c47f7e05401aa4e}, {0x8714a775e3e95c78, 0x65acfaec34810a71},     /* 226 */
    {0xa8d9d1535ce3b396, 0x7f1839a741a14d0d}, {0xd31045a8341ca07c, 0x1ede48111209a050},     /* 228 */
    {0x83ea2b892091e44d, 0x934aed0aab460432}, {0xa4e4b66b68b65d60, 0xf81da84d5617853f},     /* 230 */
    {0xce1de40642e3f4b9, 0x36251260ab9d668e}, {0x80d2ae83e9ce78f3, 0xc1d72b7c6b426019},     /* 232 */
    {0xa1075a24e4421730, 0xb24cf65b8612f81f}, {0xc94930ae1d529cfc, 0xdee033f26797b627},     /* 234 */
    {0xfb9b7cd9a4a7443c, 0x169840ef017da3b1}, {0x9d412e0806e88aa5, 0x8e1f289560ee864e},     /* 236 */
    {0xc491798a08a2ad4e, 0xf1a6f2bab92a27e2}, {0xf5b5d7ec8acb58a2, 0xae10af696774b1db},     /* 238 */
    {0x9991a6f3d6bf1765, 0xacca6da1e0a8ef29}, {0xbff610b0cc6edd3f, 0x17fd090a58d32af3},     /* 240 */
    {0xeff394dcff8a948e, 0xddfc4b4cef07f5b0}, {0x95f83d0a1fb69cd9, 0x4abdaf101564f98e},     /* 242 */
    {0xbb764c4ca7a4440f, 0x9d6d1ad41abe37f1}, {0xea53df5fd18d5513, 0x84c86189216dc5ed},     /* 244 */
    {0x92746b9be2f8552c, 0x32fd3cf5b4e49bb4}, {0xb7118682dbb66a77, 0x3fbc8c33221dc2a1},     /* 246 */
    {0xe4d5e82392a40515, 0x0fabaf3feaa5334a}, {0x8f05b1163ba6832d, 0x29cb4d87f2a7400e},     /* 248 */
    {0xb2c71d5bca9023f8, 0x743e20e9ef511012}, {0xdf78e4b2bd342cf6, 0x914da9246b255416},     /* 250 */
    {0x8bab8eefb6409c1a, 0x1ad089b6c2f7548e}, {0xae9672aba3d0c320, 0xa184ac2473b529b1},     /* 252 */
    {0xda3c0f568cc4f3e8, 0xc9e5d72d90a2741e}, {0x8865899617fb1871, 0x7e2fa67c7a658892},     /* 254 */
    {0xaa7eebfb9df9de8d, 0xddbb901b98feeab7}, {0xd51ea6fa85785631, 0x552a74227f3ea565},     /* 256 */
    {0x8533285c936b35de, 0xd53a88958f87275f}, {0xa67ff273b8460356, 0x8a892abaf368f137},     /* 258 */
    {0xd01fef10a657842c, 0x2d2b7569b0432d85}, {0x8213f56a67f6b29b, 0x9c3b29620e29fc73},     /* 260 */
    {0xa298f2c501f45f42, 0x8349f3ba91b47b8f}, {0xcb3f2f7642717713, 0x241c70a936219a73},     /* 262 */
    {0xfe0efb53d30dd4d7, 0xed238cd383aa0110}, {0x9ec95d1463e8a506, 0xf4363804324a40aa},     /* 264 */
    {0xc67bb4597ce2ce48, 0xb143c6053edcd0d5}, {0xf81aa16fdc1b81da, 0xdd94b7868e94050a},     /* 266 */
    {0x9b10a4e5e9913128, 0xca7cf2b4191c8326}, {0xc1d4ce1f63f57d72, 0xfd1c2f611f63a3f0},     /* 268 */
    {0xf24a01a73cf2dccf, 0xbc633b39673c8cec}, {0x976e41088617ca01, 0xd5be0503e085d813},     /* 270 */
    {0xbd49d14aa79dbc82, 0x4b2d8644d8a74e18}, {0xec9c459d51852ba2, 0xddf8e7d60ed1219e},     /* 272 */
    {0x93e1ab8252f33b45, 0xcabb90e5c942b503}, {0xb8da1662e7b00a17, 0x3d6a751f3b936243},     /* 274 */
    {0xe7109bfba19c0c9d, 0x0cc512670a783ad4}, {0x906a617d450187e2, 0x27fb2b80668b24c5},     /* 276 */
    {0xb484f9dc9641e9da, 0xb1f9f660802dedf6}, {0xe1a63853bbd26451, 0x5e7873f8a0396973},     /* 278 */
    {0x8d07e33455637eb2, 0xdb0b487b6423e1e8}, {0xb049dc016abc5e5f, 0x91ce1a9a3d2cda62},     /* 280 */
    {0xdc5c5301c56b75f7, 0x7641a140cc7810fb}, {0x89b9b3e11b6329ba, 0xa9e904c87fcb0a9d},     /* 282 */
    {0xac2820d9623bf429, 0x546345fa9fbdcd44}, {0xd732290fbacaf133, 0xa97c177947ad4095},     /* 284 */
    {0x867f59a9d4bed6c0, 0x49ed8eabcccc485d}, {0xa81f301449ee8c70, 0x5c68f256bfff5a74},     /* 286 */
    {0xd226fc195c6a2f8c, 0x73832eec6fff3111}, {0x83585d8fd9c25db7, 0xc831fd53c5ff7eab},     /* 288 */
    {0xa42e74f3d032f525, 0xba3e7ca8b77f5e55}, {0xcd3a1230c43fb26f, 0x28ce1bd2e55f35eb},     /* 290 */
    {0x80444b5e7aa7cf85, 0x7980d163cf5b81b3}, {0xa0555e361951c366, 0xd7e105bcc332621f},     /* 292 */
    {0xc86ab5c39fa63440, 0x8dd9472bf3fefaa7}, {0xfa856334878fc150, 0xb14f98f6f0feb951},     /* 294 */
    {0x9c935e00d4b9d8d2, 0x6ed1bf9a569f33d3}, {0xc3b8358109e84f07, 0x0a862f80ec4700c8},     /* 296 */
    {0xf4a642e14c6262c8, 0xcd27bb612758c0fa}, {0x98e7e9cccfbd7dbd, 0x8038d51cb897789c},     /* 298 */
    {0xbf21e44003acdd2c, 0xe0470a63e6bd56c3}, {0xeeea5d5004981478, 0x1858ccfce06cac74},     /* 300 */
    {0x95527a5202df0ccb, 0x0f37801e0c43ebc8}, {0xbaa718e68396cffd, 0xd30560258f54e6ba},     /* 302 */
    {0xe950df20247c83fd, 0x47c6b82ef32a2069}, {0x91d28b7416cdd27e, 0x4cdc331d57fa5441},     /* 304 */
    {0xb6472e511c81471d, 0xe0133fe4adf8e952}, {0xe3d8f9e563a198e5, 0x58180fddd97723a6},     /* 306 */
    {0x8e679c2f5e44ff8f, 0x570f09eaa7ea7648}, {0xb201833b35d63f73, 0x2cd2cc6551e513da},     /* 308 */
    {0xde81e40a034bcf4f, 0xf8077f7ea65e58d1}, {0x8b112e86420f6191, 0xfb04afaf27faf782},     /* 310 */
    {0xadd57a27d29339f6, 0x79c5db9af1f9b563}, {0xd94ad8b1c7380874, 0x18375281ae7822bc},     /* 312 */
    {0x87cec76f1c830548, 0x8f2293910d0b15b5}, {0xa9c2794ae3a3c69a, 0xb2eb3875504ddb22},     /* 314 */
    {0xd433179d9c8cb841, 0x5fa60692a46151eb}, {0x849feec281d7f328, 0xdbc7c41ba6bcd333},     /* 316 */
    {0xa5c7ea73224deff3, 0x12b9b522906c0800}, {0xcf39e50feae16bef, 0xd768226b34870a00},     /* 318 */
    {0x81842f29f2cce375, 0xe6a1158300d46640}, {0xa1e53af46f801c53, 0x60495ae3c1097fd0},     /* 320 */
    {0xca5e89b18b602368, 0x385bb19cb14bdfc4}, {0xfcf62c1dee382c42, 0x46729e03dd9ed7b5},     /* 322 */
    {0x9e19db92b4e31ba9, 0x6c07a2c26a8346d1},                                               /* 324 */
};
