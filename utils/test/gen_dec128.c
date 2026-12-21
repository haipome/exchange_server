/*
 * Random cases for dec128_t, written one per line for check_dec128.py, which
 * works them out again with Python's integers:
 *
 *     ./gen_dec128 [count] | python3 -I check_dec128.py
 *
 * Values over the whole range of int128 and scales 0..38, every function,
 * strings changed at random, and the 256/128-bit division of ut_dec.c
 * itself, on digits picked to reach its rare branches.
 */
#include <stdio.h>
#include <stdlib.h>
#include "ut_dec.c"         /* for udiv256_128 */

static uint64_t seed = 0x243F6A8885A308D3ULL;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }

static i128 rv(void)
{
    u128 u;
    switch (rnd() % 10) {
    case 0:  u = ((u128)rnd() << 64) | rnd(); return (i128)u;
    case 1:  u = ((((u128)rnd() << 64) | rnd()) >> (rnd() % 128)) >> 1; return (rnd() & 1) ? -(i128)u : (i128)u;
    case 2:  return (i128)(rnd() % 2001) - 1000;
    case 3: {
        i128 m = (i128)(rnd() % 100000) - 50000;
        for (int i = (int)(rnd() % 33); i > 0; i--)
            m *= 10;
        return m + ((rnd() % 3) == 0 ? 5 : 0);
    }
    case 4: {
        i128 v = (i128)(~(u128)0 >> 1) - (i128)(rnd() % 3);
        return (rnd() & 1) ? v : -v - (i128)(rnd() & 1);
    }
    case 5:  return (i128)(int64_t)rnd();
    case 6:  u = ((((u128)rnd() << 64) | rnd()) >> (rnd() % 64)) | ((u128)1 << 120); return (rnd() & 1) ? (i128)(u >> 1) : -(i128)(u >> 1);
    case 7:  { i128 e = ((i128)1 << 63) + (i128)(rnd() % 7) - 3; return (rnd() & 1) ? e : -e; }   /* around 2^63 */
    case 8:  return (i128)(rnd() % 3037000499ULL) * ((rnd() & 1) ? 1 : -1);
    default: return (i128)pow10_128[rnd() % 39] * ((rnd() & 1) ? 1 : -1) + (i128)(rnd() % 3) - 1;
    }
}

static int rscale(void)
{
    return rnd() % 16 ? (int)(rnd() % 39) : (int)(rnd() % 43) - 2;     /* now and then a bad one */
}

static void hex128(i128 v)
{
    u128 u = (u128)v;
    printf(" %016llx%016llx", (unsigned long long)(u >> 64), (unsigned long long)u);
}

static void hexstr(const char *s, size_t len)
{
    putchar(' ');
    if (len == 0)
        putchar('-');
    for (size_t i = 0; i < len; i++)
        printf("%02x", (unsigned char)s[i]);
}

/* the result, or the untouched output after an error */
static void out(int e, dec128_t r)
{
    printf(" %d", e);
    hex128(r.coef);
    printf(" %lld\n", (long long)r.scale);
}

static uint64_t digit(void)
{
    static const uint64_t ex[] = { 0, 1, 2, 0x7fffffffffffffffULL, 0x8000000000000000ULL,
                                   0x8000000000000001ULL, 0xfffffffffffffffeULL, 0xffffffffffffffffULL };
    return rnd() % 3 ? ex[rnd() % 8] : rnd();
}

int main(int argc, char **argv)
{
    long n = argc > 1 ? atol(argv[1]) : 1000000;
    for (long i = 0; i < n; i++) {
        dec128_t a = { rv(), rscale(), 0 }, b = { rv(), rscale(), 0 }, r = DEC128_INIT(111, 7);
        if (rnd() % 8)
            a.scale = rnd() % 39, b.scale = rnd() % 39;
        if (rnd() % 4 == 0)
            b.scale = a.scale;
        if (rnd() % 16 == 0) {
            /* a product near a half: 5 * 10^j, a little off, times 10^m */
            a.coef = (i128)pow10_128[rnd() % 38] * 5 + ((rnd() & 1) ? 0 : (i128)pow10_128[rnd() % 38] * ((rnd() & 1) ? 1 : -1));
            b.coef = (i128)pow10_128[rnd() % 39];
            a.coef = (rnd() & 1) ? a.coef : -a.coef;
        }
        int sc = rscale(), rm = rnd() % 32 ? (int)(rnd() % 4) : (int)(rnd() % 6) - 1;
        int op = (int)(rnd() % 10), e;
        char buf[DEC128_STR_SIZE + 8];

        if (op <= 5 && !(dec128_valid(a) && dec128_valid(b)) && op >= 3)
            op = 6;                     /* the inline add/sub/cmp take valid inputs only */
        switch (op) {
        case 0: case 1: case 2:
            e = op == 0 ? dec128_mul(&r, a, b, sc, rm) : op == 1 ? dec128_div(&r, a, b, sc, rm) : dec128_rescale(&r, a, sc, rm);
            printf("%c", "MDR"[op]);
            hex128(a.coef); printf(" %lld", (long long)a.scale);
            hex128(b.coef); printf(" %lld %d %d", (long long)b.scale, sc, rm);
            out(e, r);
            break;
        case 3: case 4: case 5:
            e = op == 3 ? dec128_add(&r, a, b) : op == 4 ? dec128_sub(&r, a, b) : dec128_cmp(a, b);
            printf("%c", "ASC"[op - 3]);
            hex128(a.coef); printf(" %lld", (long long)a.scale);
            hex128(b.coef); printf(" %lld", (long long)b.scale);
            out(e, r);
            break;
        case 6: {
            /* to_str, normalize, to_dec */
            bool trim = rnd() & 1;
            size_t size = rnd() % 6 ? sizeof(buf) : rnd() % 44;
            e = dec128_to_str(buf, size, a, trim);
            printf("P"); hex128(a.coef); printf(" %lld %d %d", (long long)a.scale, trim, (int)size);
            printf(" %d", e);
            hexstr(buf, e > 0 ? (size_t)e : 0);
            putchar('\n');
            dec128_t z = dec128_normalize(a);
            printf("N"); hex128(a.coef); printf(" %lld", (long long)a.scale); out(0, z);
            dec_t d64 = DEC_INIT(111, 7);
            e = dec128_to_dec(&d64, a);
            printf("T"); hex128(a.coef); printf(" %lld", (long long)a.scale);
            printf(" %d", e); hex128(d64.coef); printf(" %lld\n", (long long)d64.scale);
            break;
        }
        default: {
            /* from_str of a value's string, changed at random */
            char t[96];
            if (!dec128_valid(a))
                a.scale = rnd() % 39;
            dec128_to_str(t, sizeof(t), a, rnd() & 1);
            size_t len = strlen(t);
            switch (rnd() % 7) {
            case 5: case 6: {   /* an exponent, often near the digits */
                long ex = rnd() % 8 ? (long)(rnd() % 101) - 50 : (long)(rnd() % 600) - 300;
                if (len < 60)
                    len += (size_t)sprintf(t + len, "%s%s%0*ld", rnd() % 4 ? "e" : "E",
                                           ex >= 0 && rnd() % 3 == 0 ? "+" : "", (int)(rnd() % 3) + 1, ex);
                if (rnd() % 8 == 0)
                    t[rnd() % len] = "0123456789.+-eE"[rnd() % 15];
                break;
            }
            case 1:
                t[rnd() % (len + 1)] = "0123456789.+-x \0e"[rnd() % 17];
                len = strlen(t);
                break;
            case 2:         /* digits inside */
                if (len < 60) {
                    size_t z = rnd() % 30;
                    memmove(t + 1 + z, t + 1, len);
                    for (size_t q = 0; q < z; q++)
                        t[1 + q] = (rnd() % 3) ? '0' : "123456789."[rnd() % 10];
                    len += z;
                    t[len] = 0;
                }
                break;
            case 3:         /* decimals at the end */
                if (len < 60) {
                    size_t z = rnd() % 30;
                    for (size_t q = 0; q < z; q++)
                        t[len + q] = (rnd() % 4) ? '0' : "123456789."[rnd() % 10];
                    len += z;
                    t[len] = 0;
                }
                break;
            case 4:         /* a length short of the string */
                len = rnd() % (len + 1);
                break;
            }
            int fs = rnd() % 4 ? (int)a.scale + (int)(rnd() % 7) - 3 : rscale();
            r = (dec128_t)DEC128_INIT(111, 7);
            e = dec128_from_strn(&r, t, len, fs, rm);
            printf("F"); hexstr(t, len); printf(" %d %d", fs, rm); out(e, r);
            r = (dec128_t)DEC128_INIT(111, 7);
            e = dec128_from_strn_auto(&r, t, len);
            printf("U"); hexstr(t, len); out(e, r);
            break;
        }
        }
    }

    /* the division itself, on digits that reach its rare branches */
    for (long i = 0; i < n / 4; i++) {
        u128 d = ((u128)digit() << 64) | digit();
        if (rnd() % 2)
            d >>= rnd() % 127;
        if (d == 0)
            d = 1;
        u128 nh = ((u128)digit() << 64) | digit(), nl = ((u128)digit() << 64) | digit();
        if (nh >= d)
            nh %= d;
        if (rnd() % 4 == 0 && d > 1)
            nh = d - 1 - (u128)(rnd() % 1000) % d;      /* top digits equal to the divisor's */
        u128 rem, q = udiv256_128(nh, nl, d, &rem);
        printf("K");
        hex128((i128)nh); hex128((i128)nl); hex128((i128)d); hex128((i128)q); hex128((i128)rem);
        putchar('\n');
    }
    printf("END\n");         /* so that a crash cannot pass for a run */
    return 0;
}
