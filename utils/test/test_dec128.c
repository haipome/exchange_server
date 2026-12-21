/*
 * dec128_t: every function, with results worked out by hand or with
 * Python's decimal; and on values that fit in int64, the same answers as
 * dec_t on random inputs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ut_dec.h"

static int checks;
static int fails;

#define CHECK(cond) do {                                                    \
        checks++;                                                           \
        if (!(cond)) {                                                      \
            fails++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                   \
    } while (0)

typedef __int128 i128;
#define I128_MAX ((i128)(~(unsigned __int128)0 >> 1))
#define I128_MIN (-I128_MAX - 1)

/* the number of decimals written in s */
static int ws(const char *s)
{
    const char *dot = strchr(s, '.');
    return dot ? (int)strlen(dot + 1) : 0;
}

/* a test value, with the scale it is written with */
static dec128_t d(const char *s)
{
    dec128_t r = DEC128_INIT(0, 0);
    if (dec128_from_str(&r, s, ws(s), DEC_ROUND_DOWN) != DEC_OK)
        fprintf(stderr, "bad test value %s\n", s);
    return r;
}

static int is(dec128_t r, const char *s)
{
    char buf[DEC128_STR_SIZE];
    if (dec128_to_str(buf, sizeof(buf), r, false) < 0)
        return 0;
    if (strcmp(buf, s) != 0)
        fprintf(stderr, "  got %s, want %s\n", buf, s);
    return strcmp(buf, s) == 0;
}

static const dec128_t untouched = DEC128_INIT(111, 7);

static int is_untouched(dec128_t r)
{
    return r.coef == 111 && r.scale == 7;
}

static void test_basics(void)
{
    CHECK(sizeof(dec128_t) == 32);
    CHECK(_Alignof(dec128_t) == 16);

    dec128_t r = untouched, wei = DEC128_INIT(1, 18);
    CHECK(is(wei, "0.000000000000000001"));
    CHECK(dec128_make(&r, I128_MAX, 38) == DEC_OK);
    CHECK(is(r, "1.70141183460469231731687303715884105727"));
    r = untouched;
    CHECK(dec128_make(&r, 1, 39) == DEC_EINVAL);
    CHECK(dec128_make(&r, 1, -1) == DEC_EINVAL);
    CHECK(is_untouched(r));
    CHECK(dec128_valid(wei));
    CHECK(!dec128_valid((dec128_t)DEC128_INIT(1, 39)));
    CHECK(dec128_sign(d("-0.1")) == -1 && dec128_sign(d("0.000")) == 0 && dec128_sign(d("5")) == 1);
    CHECK(dec128_is_zero(d("0.00")) && !dec128_is_zero(wei));

    /* every byte defined: equal results are equal in memory */
    dec128_t x, y;
    memset(&x, 0xAA, sizeof(x));
    memset(&y, 0x55, sizeof(y));
    CHECK(dec128_mul(&x, d("1.5"), d("2"), 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(dec128_add(&y, d("1.00"), d("2.00")) == DEC_OK);
    CHECK(memcmp(&x, &y, sizeof(x)) == 0);

    /* to and from dec_t */
    dec_t a = DEC_INIT(-150, 2), b;
    x = dec128_from_dec(a);
    CHECK(x.coef == -150 && x.scale == 2 && x.reserved == 0);
    CHECK(dec128_to_dec(&b, d("-9223372036854775.808")) == DEC_OK);
    CHECK(b.coef == INT64_MIN && b.scale == 3);
    b = (dec_t)DEC_INIT(111, 7);
    CHECK(dec128_to_dec(&b, d("9223372036854775.808")) == DEC_EOVERFLOW);
    CHECK(dec128_to_dec(&b, wei) == DEC_OK);
    CHECK(dec128_to_dec(&b, (dec128_t)DEC128_INIT(1, 19)) == DEC_EINVAL);
}

static void test_add_cmp(void)
{
    dec128_t r, max = DEC128_INIT(I128_MAX, 0), min = DEC128_INIT(I128_MIN, 0);
    CHECK(dec128_add(&r, d("1234567.123456789012345678"), d("0.000000000000000001")) == DEC_OK);
    CHECK(is(r, "1234567.123456789012345679"));
    CHECK(dec128_sub(&r, d("1"), d("0.00000000000000000000000000000000000001")) == DEC_OK);
    CHECK(is(r, "0.99999999999999999999999999999999999999"));
    CHECK(dec128_add(&r, max, d("-1")) == DEC_OK);
    CHECK(r.coef == I128_MAX - 1);
    CHECK(dec128_sub(&r, d("-1"), max) == DEC_OK);
    CHECK(r.coef == I128_MIN);

    /* different scales: a * 10 is past 128 bits, the result is not */
    dec128_t a = d("17014118346046923173168730371588410573"), b = d("17014118346046923173168730371588410572.7");
    CHECK(dec128_sub(&r, a, b) == DEC_OK);
    CHECK(is(r, "0.3"));
    CHECK(dec128_add(&r, d("-17014118346046923173168730371588410573"), b) == DEC_OK);
    CHECK(is(r, "-0.3"));

    r = untouched;
    CHECK(dec128_add(&r, max, d("1")) == DEC_EOVERFLOW);
    CHECK(dec128_sub(&r, min, d("1")) == DEC_EOVERFLOW);
    CHECK(dec128_add(&r, max, d("0.1")) == DEC_EOVERFLOW);
    CHECK(dec128_add(&r, d("1"), (dec128_t)DEC128_INIT(1, 39)) == DEC_EINVAL);
    CHECK(is_untouched(r));

    CHECK(dec128_cmp(d("1.5"), d("1.50000000000000000000000000000000000000")) == 0);
    CHECK(dec128_cmp(a, b) == 1);
    CHECK(dec128_cmp(b, a) == -1);
    CHECK(dec128_cmp(d("-0.00000000000000000000000000000000000001"), d("0")) == -1);
    CHECK(dec128_cmp(d("-17014118346046923173168730371588410573"), d("-17014118346046923173168730371588410572.7")) == -1);
    CHECK(dec128_cmp(min, d("-17014118346046923173168730371588410572.8")) == -1);
    CHECK(dec128_cmp((dec128_t)DEC128_INIT(1, 50), d("1")) != 2);    /* bad scale: no crash */
}

static void test_mul(void)
{
    dec128_t r, wei = d("1234567.123456789012345678"), price = d("3456.78901234");
    CHECK(dec128_mul(&r, wei, price, 8, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "4267638067.36162853"));
    CHECK(dec128_mul(&r, wei, price, 18, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "4267638067.361628536654180320"));
    CHECK(dec128_mul(&r, wei, d("0.001500000000000000"), 18, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "1851.850685185183518519"));

    /* rounding of a tie, past 64 bits */
    const char *want[4] = { "100000000000000000000000000000.2", "100000000000000000000000000000.3",
                            "100000000000000000000000000000.3", "100000000000000000000000000000.2" };
    for (int m = 0; m < 4; m++) {
        CHECK(dec128_mul(&r, d("100000000000000000000000000000.25"), d("1"), 1, m) == DEC_OK);
        CHECK(is(r, want[m]));
    }
    CHECK(dec128_mul(&r, d("-100000000000000000000000000000.35"), d("1"), 1, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "-100000000000000000000000000000.4"));

    /* more than 38 digits to drop: scales 37 + 38 */
    dec128_t x = d("1.2345678901234567890123456789012345678");
    dec128_t y = d("0.99999999999999999999999999999999999999");
    CHECK(dec128_mul(&r, x, y, 0, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "1"));
    CHECK(dec128_mul(&r, x, y, 2, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "1.23"));
    CHECK(dec128_mul(&r, x, y, 38, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1.23456789012345678901234567890123456778"));

    CHECK(dec128_mul(&r, d("12345678901234567890"), d("12345678901234567890"), 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "152415787532388367501905199875019052100"));

    /* more than 38 digits to drop, just past, at and below the half */
    dec128_t one37 = d("1.0000000000000000000000000000000000000");
    CHECK(dec128_mul(&r, d("0.50000000000000000000000000000000000001"), one37, 0, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "1"));
    CHECK(dec128_mul(&r, d("0.50000000000000000000000000000000000000"), one37, 0, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "0"));
    CHECK(dec128_mul(&r, d("0.50000000000000000000000000000000000000"), one37, 0, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "1"));
    CHECK(dec128_mul(&r, d("0.49999999999999999999999999999999999999"), one37, 0, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "0"));
    CHECK(dec128_mul(&r, d("-1.50000000000000000000000000000000000000"), one37, 0, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "-2"));
    CHECK(dec128_mul(&r, d("0.00000000000000000000000000000000000001"), one37, 0, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "1"));

    /* a result scale above the sum of the scales */
    CHECK(dec128_mul(&r, d("12345678901234567890"), d("2"), 18, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "24691357802469135780.000000000000000000"));

    r = untouched;
    CHECK(dec128_mul(&r, d("170141183460469231731687303715884105727"), d("2"), 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_mul(&r, d("20000000000000000000"), d("10000000000000000000"), 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_mul(&r, d("1"), d("1"), 39, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec128_mul(&r, d("1"), d("1"), 2, 4) == DEC_EINVAL);
    CHECK(is_untouched(r));
}

static void test_div(void)
{
    dec128_t r, quote = d("4267638067.36162853");
    CHECK(dec128_div(&r, quote, d("3456.78901234"), 18, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1234567.123456789010420718"));
    CHECK(dec128_div(&r, quote, d("1234567.123456789012345678"), 8, DEC_ROUND_DOWN) == DEC_OK);    /* divisor past 2^64 */
    CHECK(is(r, "3456.78901233"));
    CHECK(dec128_div(&r, d("170141183460469231731687303715884105727"), d("18446744073709551629"), 0, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "9223372036854775802"));

    /* more than 38 digits to scale the dividend by */
    dec128_t y = d("0.99999999999999999999999999999999999999");
    CHECK(dec128_div(&r, d("1"), y, 38, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1.00000000000000000000000000000000000001"));
    CHECK(dec128_div(&r, d("1"), y, 38, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "1.00000000000000000000000000000000000002"));

    /* a divisor scaled past 2^128: the quotient is 0, UP moves it */
    dec128_t tiny = d("0.00000000000000000000000000000000000001"), big = d("1000000000000000000000000000000");
    CHECK(dec128_div(&r, tiny, big, 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "0"));
    CHECK(dec128_div(&r, tiny, big, 0, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "1"));
    CHECK(dec128_div(&r, d("-0.00000000000000000000000000000000000001"), big, 0, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "-1"));
    CHECK(dec128_div(&r, tiny, big, 0, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "0"));

    /* 1/3 in every mode, and a tie */
    CHECK(dec128_div(&r, d("1"), d("3"), 38, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "0.33333333333333333333333333333333333334"));
    CHECK(dec128_div(&r, d("-2"), d("3"), 38, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "-0.66666666666666666666666666666666666667"));
    CHECK(dec128_div(&r, d("100000000000000000000000000000.5"), d("2"), 1, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "50000000000000000000000000000.2"));

    r = untouched;
    CHECK(dec128_div(&r, d("1"), d("0.000"), 2, DEC_ROUND_DOWN) == DEC_EDIVZERO);
    CHECK(dec128_div(&r, d("170141183460469231731687303715884105727"), d("0.5"), 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_div(&r, d("1"), d("0.00000000000000000000000000000000000001"), 38, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(is_untouched(r));
}

static void test_rescale(void)
{
    dec128_t r, max = d("1.70141183460469231731687303715884105727");
    CHECK(dec128_rescale(&r, max, 0, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "2"));
    CHECK(dec128_rescale(&r, max, 20, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1.70141183460469231731"));
    CHECK(dec128_rescale(&r, d("-1.5"), 0, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "-2"));
    CHECK(dec128_rescale(&r, d("1234567.123456789012345678"), 30, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1234567.123456789012345678000000000000"));
    r = untouched;
    CHECK(dec128_rescale(&r, d("1234567.123456789012345678"), 33, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_rescale(&r, d("1"), 39, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(is_untouched(r));

    CHECK(is(dec128_normalize(d("1.50000000000000000000000000000000000000")), "1.5"));
    CHECK(is(dec128_normalize(d("0.000")), "0"));
    CHECK(is(dec128_normalize(d("-100")), "-100"));
}

static void test_str(void)
{
    char buf[DEC128_STR_SIZE];
    dec128_t r;

    /* the longest strings */
    CHECK(dec128_to_str(buf, sizeof(buf), (dec128_t)DEC128_INIT(I128_MIN, 38), false) == 41);
    CHECK(strcmp(buf, "-1.70141183460469231731687303715884105728") == 0);
    CHECK(dec128_to_str(buf, sizeof(buf), (dec128_t)DEC128_INIT(I128_MIN, 1), false) == 41);
    CHECK(strcmp(buf, "-17014118346046923173168730371588410572.8") == 0);
    CHECK(dec128_to_str(buf, sizeof(buf), (dec128_t)DEC128_INIT(-1, 38), false) == 41);
    CHECK(dec128_to_str(buf, sizeof(buf), (dec128_t)DEC128_INIT(I128_MIN, 0), false) == 40);
    CHECK(strcmp(buf, "-170141183460469231731687303715884105728") == 0);

    /* trim, and a buffer that fits the trimmed string only */
    char small[4];
    CHECK(dec128_to_str(buf, sizeof(buf), d("12.50000000000000000000000"), true) == 4);
    CHECK(strcmp(buf, "12.5") == 0);
    CHECK(dec128_to_str(small, sizeof(small), d("2.00000000000000000000000"), true) == 1);
    CHECK(dec128_to_str(small, sizeof(small), d("12.50"), false) == DEC_ESIZE);
    CHECK(dec128_to_str(buf, sizeof(buf), (dec128_t)DEC128_INIT(1, 39), false) == DEC_EINVAL);

    /* from_str: a given scale, missing decimals padded, extra ones rounded */
    CHECK(dec128_from_str(&r, "-170141183460469231731687303715884105728", 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(r.coef == I128_MIN);
    CHECK(dec128_from_str(&r, "1.5", 38, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1.50000000000000000000000000000000000000"));
    CHECK(dec128_from_str(&r, "1.000000000000000000000000000000000000005", 38, DEC_ROUND_HALF_EVEN) == 1);
    CHECK(is(r, "1.00000000000000000000000000000000000000"));
    CHECK(dec128_from_str(&r, "1.000000000000000000000000000000000000015", 38, DEC_ROUND_HALF_EVEN) == 1);
    CHECK(is(r, "1.00000000000000000000000000000000000002"));
    CHECK(dec128_from_str(&r, "123456789012345678901234567890.123456789", 8, DEC_ROUND_UP) == 1);
    CHECK(is(r, "123456789012345678901234567890.12345679"));
    CHECK(dec128_from_str(&r, "170141183460469231731687303715884105727.4", 0, DEC_ROUND_HALF_UP) == 1);
    CHECK(dec128_from_strn(&r, "12.345xyz", 6, 3, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "12.345"));

    r = untouched;
    CHECK(dec128_from_str(&r, "170141183460469231731687303715884105728", 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_from_str(&r, "170141183460469231731687303715884105727.5", 0, DEC_ROUND_HALF_UP) == DEC_EOVERFLOW);
    CHECK(dec128_from_str(&r, "17014118346046923173168730371588410572.8", 2, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_from_str(&r, "999999999999999999999999999999999999999999x", 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_from_str(&r, "340282366920938463463374607431768211455.5", 0, DEC_ROUND_UP) == DEC_EOVERFLOW);   /* 2^128 - 1, up */
    CHECK(dec128_from_str(&r, "1.2.3", 1, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec128_from_str(&r, "", 0, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec128_from_str(&r, ".", 0, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec128_from_str(&r, "1", 39, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(is_untouched(r));

    /* auto: the scale as written */
    CHECK(dec128_from_str_auto(&r, "1234567.123456789012345678") == DEC_OK);
    CHECK(r.scale == 18 && is(r, "1234567.123456789012345678"));
    CHECK(dec128_from_str_auto(&r, "1.00000000000000000000000000000000000000000000") == DEC_OK);
    CHECK(r.scale == 38);
    CHECK(dec128_from_str_auto(&r, "170141183460469231731687303715884105727.000") == DEC_OK);
    CHECK(r.coef == I128_MAX && r.scale == 0);
    r = untouched;
    CHECK(dec128_from_str_auto(&r, "0.000000000000000000000000000000000000001") == DEC_EPRECISION);
    CHECK(dec128_from_str_auto(&r, "170141183460469231731687303715884105728") == DEC_EOVERFLOW);
    CHECK(dec128_from_str_auto(&r, "1.5x") == DEC_EINVAL);
    CHECK(is_untouched(r));

    /* exponents */
    CHECK(dec128_from_str(&r, "1.234567123456789012345678e6", 18, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1234567.123456789012345678"));
    CHECK(dec128_from_str(&r, "1.70141183460469231731687303715884105727E38", 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(r.coef == I128_MAX);
    CHECK(dec128_from_str(&r, "-1e-38", 38, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(r.coef == -1 && r.scale == 38);
    CHECK(dec128_from_str(&r, "1.5e-39", 38, DEC_ROUND_HALF_EVEN) == 1);
    CHECK(is(r, "0.00000000000000000000000000000000000000"));
    CHECK(dec128_from_str(&r, "9e-40", 38, DEC_ROUND_HALF_UP) == 1);      /* a zero is dropped first */
    CHECK(is(r, "0.00000000000000000000000000000000000000"));
    CHECK(dec128_from_str(&r, "2.5e-38", 38, DEC_ROUND_HALF_EVEN) == 1);
    CHECK(is(r, "0.00000000000000000000000000000000000002"));
    CHECK(dec128_from_str_auto(&r, "1.50e-30") == DEC_OK);
    CHECK(r.coef == 150 && r.scale == 32);
    r = untouched;
    CHECK(dec128_from_str(&r, "1.7014118346046923173168730371588410573e38", 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_from_str(&r, "1e39", 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_from_str(&r, "1e", 0, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec128_from_str_auto(&r, "1e-39") == DEC_EPRECISION);
    CHECK(is_untouched(r));

    /* dec128_str */
    char line[160];
    snprintf(line, sizeof(line), "%s %s %s", dec128_str(d("1.50"), false), dec128_str(d("1.50"), true),
             dec128_str((dec128_t)DEC128_INIT(1, 39), false));
    CHECK(strcmp(line, "1.50 1.5 (invalid)") == 0);
}

/* a string of n digits: "0." and n zeros and "1", or "1" and n zeros, then tail */
static char *long_str(int frac, size_t n, const char *tail)
{
    char *s = malloc(n + strlen(tail) + 4), *p = s;
    if (frac) {
        memcpy(p, "0.", 2);
        p += 2;
        memset(p, '0', n);
        p += n;
        *p++ = '1';
    } else {
        *p++ = '1';
        memset(p, '0', n);
        p += n;
    }
    strcpy(p, tail);
    return s;
}

static void test_edges(void)
{
    dec128_t r = untouched;

    CHECK(dec128_from_strn(&r, NULL, 0, 2, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec128_from_strn_auto(&r, NULL, 0) == DEC_EINVAL);

    /* rounding up past 2^128 - 1 must not wrap to 0, with an exponent too */
    CHECK(dec128_from_str(&r, "340282366920938463463374607431768211455.5e0", 0, DEC_ROUND_UP) == DEC_EOVERFLOW);
    CHECK(dec128_from_str(&r, "3402823669209384634633746074317682114555e-1", 0, DEC_ROUND_UP) == DEC_EOVERFLOW);
    CHECK(is_untouched(r));

    char *s = long_str(1, 5000000, "e30000000");
    CHECK(dec128_from_str(&r, s, 2, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec128_from_str_auto(&r, s) == DEC_EOVERFLOW);
    CHECK(is_untouched(r));
    free(s);
    s = long_str(0, 2000000, "e-1000000000");
    CHECK(dec128_from_str(&r, s, 38, DEC_ROUND_UP) == 1);
    CHECK(is(r, "0.00000000000000000000000000000000000001"));
    CHECK(dec128_from_str_auto(&r, s) == DEC_EPRECISION);
    free(s);

    /* normalize: reserved back to 0 whatever came in */
    dec128_t g = { 150, 2, 12345 };
    dec128_t z = dec128_normalize(g);
    CHECK(z.coef == 15 && z.scale == 1 && z.reserved == 0);
    g.coef = 0;
    z = dec128_normalize(g);
    CHECK(z.scale == 0 && z.reserved == 0);
}

/* on values that fit in int64, dec128_t answers as dec_t does */
static uint64_t seed = 0x9E3779B97F4A7C15ULL;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }
static int64_t rv(void)
{
    switch (rnd() % 5) {
    case 0:  return (int64_t)rnd();
    case 1:  return (int64_t)(rnd() % 2001) - 1000;
    case 2:  return (int64_t)(rnd() >> (rnd() % 63)) * ((rnd() & 1) ? 1 : -1);
    case 3:  return ((int64_t[]){ INT64_MAX, INT64_MIN, 0, 1, -1, 5, -5, 15, 25 })[rnd() % 9];
    default: return (int64_t)(rnd() % 3037000499ULL) * ((rnd() & 1) ? 1 : -1);
    }
}

static int same(int e64, dec_t r64, int e128, dec128_t r128)
{
    if (e64 == DEC_EOVERFLOW)
        return 1;                       /* dec128_t may well hold it */
    return e64 == e128 && (e64 < 0 || (r64.coef == r128.coef && r64.scale == r128.scale));
}

static void test_like_dec(void)
{
    int differ = 0;
    for (int i = 0; i < 300000; i++) {
        dec_t a = { rv(), (int64_t)(rnd() % 19) }, b = { rv(), (int64_t)(rnd() % 19) }, r = { 0, 0 };
        dec128_t A = dec128_from_dec(a), B = dec128_from_dec(b), R;
        int sc = (int)(rnd() % 19), rm = (int)(rnd() % 4);
        if (rnd() % 4 == 0)
            b.scale = B.scale = a.scale;
        differ += !same(dec_add(&r, a, b), r, dec128_add(&R, A, B), R);
        differ += !same(dec_sub(&r, a, b), r, dec128_sub(&R, A, B), R);
        differ += dec_cmp(a, b) != dec128_cmp(A, B);
        differ += !same(dec_mul(&r, a, b, sc, rm), r, dec128_mul(&R, A, B, sc, rm), R);
        differ += !same(dec_div(&r, a, b, sc, rm), r, dec128_div(&R, A, B, sc, rm), R);
        differ += !same(dec_rescale(&r, a, sc, rm), r, dec128_rescale(&R, A, sc, rm), R);
        char s1[DEC128_STR_SIZE], s2[DEC128_STR_SIZE];
        bool trim = rnd() & 1;
        dec_to_str(s1, sizeof(s1), a, trim);
        dec128_to_str(s2, sizeof(s2), A, trim);
        differ += strcmp(s1, s2) != 0;
        differ += !same(dec_from_str(&r, s1, sc, rm), r, dec128_from_str(&R, s1, sc, rm), R);
        differ += !same(dec_from_str_auto(&r, s1), r, dec128_from_str_auto(&R, s1), R);

        /* and with an exponent */
        size_t l = strlen(s1);
        snprintf(s1 + l, sizeof(s1) - l, "%s%d", rnd() & 1 ? "e" : "E", (int)(rnd() % 61) - 30);
        differ += !same(dec_from_str(&r, s1, sc, rm), r, dec128_from_str(&R, s1, sc, rm), R);
        if (!same(dec_from_str_auto(&r, s1), r, dec128_from_str_auto(&R, s1), R)) {
            /* dec_t stops at 18 decimals where dec128_t takes up to 38 */
            int e64 = dec_from_str_auto(&r, s1);
            differ += !(e64 == DEC_EPRECISION || (e64 == DEC_OK && R.scale > r.scale && dec128_cmp(R, dec128_from_dec(r)) == 0));
        }
    }
    CHECK(differ == 0);
}

int main(void)
{
    test_basics();
    test_add_cmp();
    test_mul();
    test_div();
    test_rescale();
    test_str();
    test_edges();
    test_like_dec();
    if (fails) {
        printf("test_dec128: %d of %d checks failed\n", fails, checks);
        return 1;
    }
    printf("test_dec128: %d checks ok\n", checks);
    return 0;
}
