/*
 * Tests of ut_dec with values worked out by hand: every function, every
 * rounding mode, the errors, and that the output is left untouched on an
 * error.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ut_dec.h"

static int checks;
static int fails;

#define CHECK(cond) do {                                                    \
    checks++;                                                               \
    if (!(cond)) {                                                          \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
        fails++;                                                            \
    }                                                                       \
} while (0)

/* r is the value of the string s, with the scale of s */
static int is(dec_t r, const char *s)
{
    char buf[DEC_STR_SIZE];
    if (dec_to_str(buf, sizeof(buf), r, false) < 0)
        return 0;
    return strcmp(buf, s) == 0;
}

/* the number of decimals written in s */
static int ws(const char *s)
{
    const char *dot = strchr(s, '.');
    return dot ? (int)strlen(dot + 1) : 0;
}

/* a test value, with the scale it is written with: d("1.50") is {150, 2} */
static dec_t d(const char *s)
{
    dec_t r = { 0, 0 };
    if (dec_from_str(&r, s, ws(s), DEC_ROUND_DOWN) != DEC_OK)
        fprintf(stderr, "bad test value %s\n", s);
    return r;
}

/* what an error must leave in the output */
static const dec_t untouched = { 111, 7 };

static int is_untouched(dec_t r)
{
    return r.coef == untouched.coef && r.scale == untouched.scale;
}

static void test_make(void)
{
    dec_t r = untouched;
    CHECK(dec_make(&r, 150, 2) == DEC_OK);
    CHECK(r.coef == 150);
    CHECK(r.scale == 2);
    CHECK(dec_make(&r, 1, 18) == DEC_OK);

    r = untouched;
    CHECK(dec_make(&r, 1, 19) == DEC_EINVAL);
    CHECK(dec_make(&r, 1, -1) == DEC_EINVAL);
    CHECK(is_untouched(r));

    dec_t fee = DEC_INIT(2, 3);
    CHECK(is(fee, "0.002"));

    dec_t bad = { 1, 19 };
    CHECK(dec_valid(fee));
    CHECK(!dec_valid(bad));
}

static void test_add_sub(void)
{
    dec_t r;
    /* the same scale */
    CHECK(dec_add(&r, d("1.25"), d("2.50")) == DEC_OK);
    CHECK(is(r, "3.75"));
    CHECK(dec_sub(&r, d("1.25"), d("2.50")) == DEC_OK);
    CHECK(is(r, "-1.25"));

    /* scales differ: the result has the larger one, exact */
    CHECK(dec_add(&r, d("1.5"), d("0.001")) == DEC_OK);
    CHECK(is(r, "1.501"));
    CHECK(dec_sub(&r, d("100"), d("0.000001")) == DEC_OK);
    CHECK(is(r, "99.999999"));

    /* overflow, at the same scale and when a side is scaled up */
    dec_t max = { INT64_MAX, 0 };
    dec_t min = { INT64_MIN, 0 };
    dec_t one = { 1, 0 };
    r = untouched;
    CHECK(dec_add(&r, max, one) == DEC_EOVERFLOW);
    CHECK(dec_sub(&r, min, one) == DEC_EOVERFLOW);
    CHECK(dec_add(&r, max, d("0.1")) == DEC_EOVERFLOW);
    CHECK(is_untouched(r));
}

static void test_cmp(void)
{
    CHECK(dec_cmp(d("1.5"), d("1.50")) == 0);
    CHECK(dec_cmp(d("1.5"), d("1.49")) == 1);
    CHECK(dec_cmp(d("-1.5"), d("1.49")) == -1);
    CHECK(dec_cmp(d("0.000000000000000001"), d("0")) == 1);

    /* the larger scale can't hold the other side: still compared right */
    dec_t big = { INT64_MAX, 0 };
    CHECK(dec_cmp(big, d("0.5")) == 1);
    CHECK(dec_cmp(d("0.5"), big) == -1);

    /* a bad scale: the answer means nothing, but no out-of-bounds read */
    dec_t bad1 = { 1, 40 }, bad2 = { 1, -3 };
    int c1 = dec_cmp(bad1, d("1")), c2 = dec_cmp(d("1"), bad2);
    CHECK(c1 >= -1 && c1 <= 1);
    CHECK(c2 >= -1 && c2 <= 1);

    CHECK(dec_sign(d("-0.1")) == -1);
    CHECK(dec_sign(d("0.00")) == 0);
    CHECK(dec_sign(d("3")) == 1);
    CHECK(dec_is_zero(d("0.000")));
    CHECK(!dec_is_zero(d("0.001")));
}

static void test_mul(void)
{
    dec_t r;
    /* exact: 0.1 x 0.02 */
    CHECK(dec_mul(&r, d("0.1"), d("0.02"), 3, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "0.002"));

    /* 1.25 x 0.1 = 0.125, to 2 decimals, a tie */
    CHECK(dec_mul(&r, d("1.25"), d("0.1"), 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "0.12"));
    CHECK(dec_mul(&r, d("1.25"), d("0.1"), 2, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "0.13"));
    CHECK(dec_mul(&r, d("1.25"), d("0.1"), 2, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "0.13"));
    CHECK(dec_mul(&r, d("1.25"), d("0.1"), 2, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "0.12"));

    /* negative: down is toward zero, up away from it */
    CHECK(dec_mul(&r, d("-1.25"), d("0.1"), 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "-0.12"));
    CHECK(dec_mul(&r, d("-1.25"), d("0.1"), 2, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "-0.13"));
    CHECK(dec_mul(&r, d("-1.25"), d("0.1"), 2, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "-0.13"));
    CHECK(dec_mul(&r, d("-1.25"), d("0.1"), 2, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "-0.12"));

    /* half even: 0.135 goes to 0.14 */
    CHECK(dec_mul(&r, d("1.35"), d("0.1"), 2, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "0.14"));

    /* a trade: price x amount, the product needs more than 64 bits on
     * the way, not in the result */
    CHECK(dec_mul(&r, d("50000.12"), d("1.234567"), 8, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "61728.49814804"));
    CHECK(dec_mul(&r, d("9223372036.854775807"), d("1000000000"), 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "9223372036854775807"));

    /* errors */
    r = untouched;
    CHECK(dec_mul(&r, d("9223372036854775807"), d("2"), 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec_mul(&r, d("1"), d("1"), 19, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_mul(&r, d("1"), d("1"), 2, 9) == DEC_EINVAL);
    CHECK(is_untouched(r));
}

static void test_div(void)
{
    dec_t r;
    CHECK(dec_div(&r, d("1"), d("3"), 4, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "0.3333"));
    CHECK(dec_div(&r, d("1"), d("3"), 4, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "0.3334"));
    CHECK(dec_div(&r, d("2"), d("3"), 4, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "0.6667"));
    CHECK(dec_div(&r, d("-2"), d("3"), 4, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "-0.6666"));

    /* a tie: 0.25 / 2 = 0.125 */
    CHECK(dec_div(&r, d("0.25"), d("2"), 2, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "0.13"));
    CHECK(dec_div(&r, d("0.25"), d("2"), 2, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "0.12"));

    /* the average price of a fill: quote / amount */
    CHECK(dec_div(&r, d("61728.49814804"), d("1.234567"), 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "50000.12"));
    CHECK(dec_div(&r, d("61728.49814803"), d("1.234567"), 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "50000.11"));

    /* errors */
    r = untouched;
    CHECK(dec_div(&r, d("1"), d("0.000"), 2, DEC_ROUND_DOWN) == DEC_EDIVZERO);
    CHECK(dec_div(&r, d("9223372036854775807"), d("0.1"), 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(is_untouched(r));
}

static void test_rescale(void)
{
    dec_t r;
    /* down to 2 decimals */
    CHECK(dec_rescale(&r, d("1.005"), 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1.00"));
    CHECK(dec_rescale(&r, d("1.005"), 2, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "1.01"));
    CHECK(dec_rescale(&r, d("1.005"), 2, DEC_ROUND_HALF_UP) == DEC_OK);
    CHECK(is(r, "1.01"));
    CHECK(dec_rescale(&r, d("1.005"), 2, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "1.00"));
    CHECK(dec_rescale(&r, d("1.015"), 2, DEC_ROUND_HALF_EVEN) == DEC_OK);
    CHECK(is(r, "1.02"));
    CHECK(dec_rescale(&r, d("-1.001"), 2, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "-1.01"));

    /* up: exact */
    CHECK(dec_rescale(&r, d("1.5"), 6, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1.500000"));

    /* errors */
    dec_t max = { INT64_MAX, 0 };
    r = untouched;
    CHECK(dec_rescale(&r, max, 1, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec_rescale(&r, d("1"), -1, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(is_untouched(r));
}

static void test_normalize(void)
{
    CHECK(is(dec_normalize(d("1.500")), "1.5"));
    CHECK(is(dec_normalize(d("0.00")), "0"));
    CHECK(is(dec_normalize(d("100")), "100"));
    CHECK(is(dec_normalize(d("-2.010")), "-2.01"));
}

static void test_from_str(void)
{
    dec_t r;
    CHECK(dec_from_str(&r, "1.50", 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(r.coef == 150);
    CHECK(r.scale == 2);
    CHECK(dec_from_str(&r, "-0.005", 3, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(r.coef == -5);
    CHECK(r.scale == 3);
    CHECK(dec_from_str(&r, "+3", 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "3"));
    CHECK(dec_from_str(&r, ".5", 1, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "0.5"));
    CHECK(dec_from_str(&r, "5.", 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "5"));
    CHECK(dec_from_str(&r, "00001.10", 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "1.10"));
    CHECK(dec_from_str(&r, "9223372036854775807", 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(dec_from_str(&r, "-9223372036854775808", 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(dec_from_str(&r, "-9.223372036854775808", 18, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(r.coef == INT64_MIN);

    /* a length, not a NUL */
    CHECK(dec_from_strn(&r, "12.345xyz", 6, 3, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "12.345"));
    CHECK(dec_from_strn(&r, "12.345xyz", 5, 3, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "12.340"));

    /* missing decimals padded */
    CHECK(dec_from_str(&r, "1.5", 4, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(r.coef == 15000 && r.scale == 4);
    CHECK(dec_from_str(&r, "7", 2, DEC_ROUND_UP) == DEC_OK);
    CHECK(is(r, "7.00"));

    /* extra decimals rounded off */
    const struct { const char *s; int scale; const char *down, *up, *half_up, *half_even; } rc[] = {
        { "1.235",      2, "1.23",  "1.24",  "1.24",  "1.24"  },  /* tie, 3 odd */
        { "1.245",      2, "1.24",  "1.25",  "1.25",  "1.24"  },  /* tie, 4 even */
        { "1.2450001",  2, "1.24",  "1.25",  "1.25",  "1.25"  },  /* past the tie */
        { "1.2449999",  2, "1.24",  "1.25",  "1.24",  "1.24"  },
        { "1.230000",   2, "1.23",  "1.23",  "1.23",  "1.23"  },  /* zeros only */
        { "1.2300001",  2, "1.23",  "1.24",  "1.23",  "1.23"  },
        { "-1.235",     2, "-1.23", "-1.24", "-1.24", "-1.24" },
        { "-0.009",     2, "0.00",  "-0.01", "-0.01", "-0.01" },
        { ".5",         0, "0",     "1",     "1",     "0"     },
        { "1.5",        0, "1",     "2",     "2",     "2"     },
        { "0.12345678901234567891234", 18,
          "0.123456789012345678", "0.123456789012345679", "0.123456789012345679", "0.123456789012345679" },
    };
    for (size_t i = 0; i < sizeof(rc) / sizeof(rc[0]); i++) {
        const char *want[4] = { rc[i].down, rc[i].up, rc[i].half_up, rc[i].half_even };
        for (int m = 0; m < 4; m++) {
            int exact = strcmp(rc[i].s, "1.230000") == 0;   /* only zeros dropped */
            CHECK(dec_from_str(&r, rc[i].s, rc[i].scale, m) == (exact ? DEC_OK : 1));
            CHECK(r.scale == rc[i].scale);
            CHECK(is(r, want[m]));
        }
    }
    CHECK(dec_from_str(&r, "-9223372036854775807.9", 0, DEC_ROUND_UP) == 1);
    CHECK(r.coef == INT64_MIN);
    CHECK(dec_from_str(&r, "922337203685477580.8", 0, DEC_ROUND_DOWN) == 1);

    /* 1 tells a rounded value from an exact one, whatever the mode */
    CHECK(dec_from_str(&r, "1.2300", 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(dec_from_str(&r, "1.23", 4, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(dec_from_str(&r, "1.239", 2, DEC_ROUND_DOWN) == 1);
    CHECK(is(r, "1.23"));
    CHECK(dec_from_str(&r, "1.2300000000000000000000001", 2, DEC_ROUND_DOWN) == 1);
    CHECK(dec_from_str(&r, "0.000", 0, DEC_ROUND_UP) == DEC_OK);
    CHECK(dec_from_str(&r, "-0.001", 2, DEC_ROUND_DOWN) == 1);
    CHECK(r.coef == 0);

    /* errors */
    r = untouched;
    CHECK(dec_from_str(&r, "", 0, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "-", 0, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, ".", 0, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "1..2", 2, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "1f5", 0, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, " 1", 0, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "abc", 0, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "1.23x", 1, DEC_ROUND_DOWN) == DEC_EINVAL);     /* dropped decimals are still checked */
    CHECK(dec_from_str(&r, "1.2.3", 1, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "1", 19, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "1", -1, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "1", 2, -1) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "1", 2, 4) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "9223372036854775808", 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec_from_str(&r, "9223372036854775807", 1, DEC_ROUND_DOWN) == DEC_EOVERFLOW);   /* by the padding */
    CHECK(dec_from_str(&r, "9223372036854775807.5", 0, DEC_ROUND_HALF_UP) == DEC_EOVERFLOW); /* by the rounding */
    CHECK(dec_from_str(&r, "-9.223372036854775809", 18, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(is_untouched(r));
}

static void test_from_str_exp(void)
{
    dec_t r;
    const struct { const char *s; int scale, round, rc; const char *want; } ok[] = {
        { "1e-7",               8, DEC_ROUND_DOWN,      0, "0.00000010" },
        { "1.5E+3",             2, DEC_ROUND_DOWN,      0, "1500.00" },
        { "-1.239e1",           1, DEC_ROUND_HALF_UP,   1, "-12.4" },
        { "1.25e-1",            2, DEC_ROUND_HALF_EVEN, 1, "0.12" },
        { "1.35e-1",            2, DEC_ROUND_HALF_EVEN, 1, "0.14" },
        { ".5e1",               0, DEC_ROUND_DOWN,      0, "5" },
        { "5.e1",               0, DEC_ROUND_DOWN,      0, "50" },
        { "1E05",               0, DEC_ROUND_DOWN,      0, "100000" },
        { "+12345e-5",          4, DEC_ROUND_UP,        1, "0.1235" },
        { "123456789012345678901234e-20", 4, DEC_ROUND_DOWN, 1, "1234.5678" },  /* digits past int64, dropped */
        { "9.223372036854775807e18", 0, DEC_ROUND_DOWN, 0, "9223372036854775807" },
        { "-9223372036854775808e-18", 18, DEC_ROUND_DOWN, 0, "-9.223372036854775808" },
        { "0e999999999999",     2, DEC_ROUND_DOWN,      0, "0.00" },
        { "1e-999999999999",    2, DEC_ROUND_DOWN,      1, "0.00" },
        { "1e-999999999999",    2, DEC_ROUND_UP,        1, "0.01" },
        { "-1e-30",             18, DEC_ROUND_UP,       1, "-0.000000000000000001" },
        { "5e-3",               2, DEC_ROUND_HALF_UP,   1, "0.01" },     /* 0.005: a tie */
        { "5e-4",               2, DEC_ROUND_HALF_UP,   1, "0.00" },     /* 0.0005: a zero is dropped first */
        { "9e-4",               2, DEC_ROUND_HALF_EVEN, 1, "0.00" },
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        CHECK(dec_from_str(&r, ok[i].s, ok[i].scale, ok[i].round) == ok[i].rc);
        CHECK(r.scale == ok[i].scale);
        CHECK(is(r, ok[i].want));
    }
    CHECK(dec_from_strn(&r, "2.5e3xyz", 5, 0, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "2500"));

    r = untouched;
    const char *bad[] = { "e5", "1e", "1e+", "1e-", "1e2.5", "1ee2", "1e2e3", "1.2.3e1", " 1e2", "1e 2", ".e1", "-e1", "1e+-2", "0x1e2" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(dec_from_str(&r, bad[i], 2, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_str(&r, "1e19", 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec_from_str(&r, "9.2233720368547758075e18", 0, DEC_ROUND_HALF_UP) == DEC_EOVERFLOW);
    CHECK(dec_from_str(&r, "1e999999999999", 0, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec_from_str(&r, "1e2", 19, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(is_untouched(r));

    /* auto: the decimals written, less the exponent */
    const struct { const char *s; int64_t coef, scale; } aok[] = {
        { "1e-7", 1, 7 }, { "1.5E+3", 1500, 0 }, { "1.50e1", 150, 1 }, { "150e-2", 150, 2 },
        { "0.000e-3", 0, 6 }, { "12.3400e-15", 12340, 18 }, { "1e-999999999999", 0, 0 },
    };
    for (size_t i = 0; i < sizeof(aok) / sizeof(aok[0]) - 1; i++) {
        r = untouched;
        CHECK(dec_from_str_auto(&r, aok[i].s) == DEC_OK);
        CHECK(r.coef == aok[i].coef && r.scale == aok[i].scale);
    }
    r = untouched;
    CHECK(dec_from_str_auto(&r, "12.3400e-30") == DEC_EPRECISION);
    CHECK(dec_from_str_auto(&r, "1e-999999999999") == DEC_EPRECISION);
    CHECK(dec_from_str_auto(&r, "1e19") == DEC_EOVERFLOW);
    CHECK(dec_from_str_auto(&r, "1e") == DEC_EINVAL);
    CHECK(is_untouched(r));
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
    dec_t r = untouched;

    /* NULL with no bytes is an empty string */
    CHECK(dec_from_strn(&r, NULL, 0, 2, DEC_ROUND_DOWN) == DEC_EINVAL);
    CHECK(dec_from_strn_auto(&r, NULL, 0) == DEC_EINVAL);

    /* rounding up past 2^64 - 1 must not wrap to 0 */
    CHECK(dec_from_str(&r, "18446744073709551615.5", 0, DEC_ROUND_UP) == DEC_EOVERFLOW);

    /* the slow path of add checks the scales */
    dec_t bad = DEC_INIT(1, 40);
    CHECK(dec_add(&r, d("1.00"), bad) == DEC_EINVAL);
    CHECK(dec_sub(&r, bad, d("1.00")) == DEC_EINVAL);
    CHECK(is_untouched(r));

    /* exponents far past the digits of a long string: no cap may change the result */
    char *s = long_str(1, 5000000, "e30000000");        /* about 10^24999999 */
    CHECK(dec_from_str(&r, s, 2, DEC_ROUND_DOWN) == DEC_EOVERFLOW);
    CHECK(dec_from_str_auto(&r, s) == DEC_EOVERFLOW);
    CHECK(is_untouched(r));
    free(s);
    s = long_str(0, 2000000, "e-1000000000");           /* about 10^-999998000 */
    CHECK(dec_from_str(&r, s, 2, DEC_ROUND_DOWN) == 1);
    CHECK(is(r, "0.00"));
    CHECK(dec_from_str(&r, s, 2, DEC_ROUND_UP) == 1);
    CHECK(is(r, "0.01"));
    CHECK(dec_from_str_auto(&r, s) == DEC_EPRECISION);
    free(s);
    s = long_str(1, 3000000, "e3000005");               /* 1 * 10^4: exactly 10000 */
    CHECK(dec_from_str(&r, s, 2, DEC_ROUND_DOWN) == DEC_OK);
    CHECK(is(r, "10000.00"));
    CHECK(dec_from_str_auto(&r, s) == DEC_OK);
    CHECK(is(r, "10000"));
    free(s);
}

static void test_from_str_auto(void)
{
    dec_t r;
    const struct { const char *s; int64_t coef, scale; } ok[] = {
        { "1.50",       150, 2 },
        { "-0.005",     -5, 3 },
        { "+3",         3, 0 },
        { "5.",         5, 0 },
        { ".5",         5, 1 },
        { "0.000",      0, 3 },
        { "-0",         0, 0 },
        { "9223372036854775807.000",        INT64_MAX, 0 },  /* zeros dropped to fit */
        { "-9.223372036854775808",          INT64_MIN, 18 },
        { "1.0000000000000000000000",       1000000000000000000LL, 18 },
        { "50000.1200000000000000",         5000012000000000000LL, 14 },
        { "0.1234567890123456780000",       123456789012345678LL, 18 },
        { "0.000000000000000001",           1, 18 },
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        r = untouched;
        CHECK(dec_from_str_auto(&r, ok[i].s) == DEC_OK);
        CHECK(r.coef == ok[i].coef && r.scale == ok[i].scale);
    }
    CHECK(dec_from_strn_auto(&r, "12.3400xyz", 7) == DEC_OK);
    CHECK(r.coef == 123400 && r.scale == 4);

    /* the output of dec_to_str reads back unchanged */
    dec_t values[] = { { 0, 0 }, { 0, 5 }, { -1, 18 }, { INT64_MAX, 3 }, { INT64_MIN, 0 }, { 120, 1 } };
    char buf[DEC_STR_SIZE];
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        CHECK(dec_to_str(buf, sizeof(buf), values[i], false) > 0);
        CHECK(dec_from_str_auto(&r, buf) == DEC_OK);
        CHECK(r.coef == values[i].coef && r.scale == values[i].scale);
    }

    r = untouched;
    CHECK(dec_from_str_auto(&r, "") == DEC_EINVAL);
    CHECK(dec_from_str_auto(&r, ".") == DEC_EINVAL);
    CHECK(dec_from_str_auto(&r, "1.2.3") == DEC_EINVAL);
    CHECK(dec_from_str_auto(&r, "abc") == DEC_EINVAL);
    CHECK(dec_from_str_auto(&r, "1.0000000000000000000000x") == DEC_EINVAL);
    CHECK(dec_from_str_auto(&r, "1.1234567890123456789x") == DEC_EINVAL);    /* bad string before too precise */
    CHECK(dec_from_str_auto(&r, "0.1234567890123456789") == DEC_EPRECISION);
    CHECK(dec_from_str_auto(&r, "12.0000000000000000001") == DEC_EPRECISION);
    CHECK(dec_from_str_auto(&r, "9223372036854775808") == DEC_EOVERFLOW);
    CHECK(dec_from_str_auto(&r, "922337203685477580.81") == DEC_EOVERFLOW);
    CHECK(dec_from_str_auto(&r, "99999999999999999999.1234567890123456789") == DEC_EOVERFLOW);
    CHECK(is_untouched(r));
    CHECK(strcmp(dec_strerror(DEC_EPRECISION), "too many decimals") == 0);
}

static void test_to_str(void)
{
    char buf[DEC_STR_SIZE];
    CHECK(dec_to_str(buf, sizeof(buf), d("1.50"), false) == 4);
    CHECK(strcmp(buf, "1.50") == 0);
    CHECK(dec_to_str(buf, sizeof(buf), d("-0.005"), false) == 6);
    CHECK(strcmp(buf, "-0.005") == 0);

    /* the longest: INT64_MIN with 1 to 18 decimals fills DEC_STR_SIZE */
    dec_t min = { INT64_MIN, 18 };
    CHECK(dec_to_str(buf, sizeof(buf), min, false) == 21);
    CHECK(strcmp(buf, "-9.223372036854775808") == 0);
    dec_t min1 = { INT64_MIN, 1 };
    CHECK(dec_to_str(buf, sizeof(buf), min1, false) == 21);
    CHECK(strcmp(buf, "-922337203685477580.8") == 0);

    /* a buffer of exactly the length and the NUL is enough */
    char small[5];
    CHECK(dec_to_str(small, sizeof(small), d("1.50"), false) == 4);
    CHECK(dec_to_str(small, 4, d("1.50"), false) == DEC_ESIZE);

    /* trim: trailing zeros and a bare dot dropped; the size needed is the trimmed one */
    CHECK(dec_to_str(buf, sizeof(buf), d("1.5000"), true) == 3);
    CHECK(strcmp(buf, "1.5") == 0);
    CHECK(dec_to_str(buf, sizeof(buf), d("-2.00"), true) == 2);
    CHECK(strcmp(buf, "-2") == 0);
    CHECK(dec_to_str(buf, sizeof(buf), d("100"), true) == 3);
    CHECK(strcmp(buf, "100") == 0);
    CHECK(dec_to_str(small, 4, d("1.50"), true) == 3);
    CHECK(strcmp(small, "1.5") == 0);

    /* every value comes back from its string, scale included */
    dec_t values[] = { { 0, 0 }, { 0, 5 }, { -1, 18 }, { INT64_MAX, 3 }, { 120, 1 } };
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        dec_t back;
        CHECK(dec_to_str(buf, sizeof(buf), values[i], false) > 0);
        CHECK(dec_from_str(&back, buf, (int)values[i].scale, DEC_ROUND_DOWN) == DEC_OK);
        CHECK(back.coef == values[i].coef);
        CHECK(back.scale == values[i].scale);
    }
}

static void test_str(void)
{
    dec_t price = DEC_INIT(5000012, 2);
    dec_t bad = DEC_INIT(1, 19);
    char line[128];
    snprintf(line, sizeof(line), "%s %s", dec_str(price, false), dec_str(bad, false));
    CHECK(strcmp(line, "50000.12 (invalid)") == 0);
    CHECK(strcmp(dec_str(bad, true), "(invalid)") == 0);

    /* trim: trailing zeros and a bare dot dropped */
    CHECK(strcmp(dec_str((dec_t)DEC_INIT(15000, 4), false), "1.5000") == 0);
    CHECK(strcmp(dec_str((dec_t)DEC_INIT(15000, 4), true), "1.5") == 0);
    CHECK(strcmp(dec_str((dec_t)DEC_INIT(-1200, 3), true), "-1.2") == 0);
    CHECK(strcmp(dec_str((dec_t)DEC_INIT(200, 2), true), "2") == 0);
    CHECK(strcmp(dec_str((dec_t)DEC_INIT(100, 0), true), "100") == 0);
    CHECK(strcmp(dec_str((dec_t)DEC_INIT(0, 3), true), "0") == 0);
    CHECK(strcmp(dec_str((dec_t)DEC_INIT(1, 18), true), "0.000000000000000001") == 0);
    CHECK(strcmp(dec_str((dec_t)DEC_INIT(5000012, 2), true), "50000.12") == 0);
    CHECK(strcmp(dec_str((dec_t)DEC_INIT(INT64_MIN, 18), true), "-9.223372036854775808") == 0);

    CHECK(strcmp(dec_strerror(DEC_OK), dec_strerror(DEC_EOVERFLOW)) != 0);
    CHECK(dec_strerror(12345) != NULL);
}

int main(void)
{
    test_make();
    test_add_sub();
    test_cmp();
    test_mul();
    test_div();
    test_rescale();
    test_normalize();
    test_from_str();
    test_from_str_auto();
    test_from_str_exp();
    test_edges();
    test_to_str();
    test_str();
    if (fails) {
        printf("test_dec_unit: %d of %d checks failed\n", fails, checks);
        return 1;
    }
    printf("test_dec_unit: %d checks ok\n", checks);
    return 0;
}
