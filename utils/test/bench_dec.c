/*
 * Timings of ut_dec: the operations an exchange does most, with dec_t, then
 * with dec128_t on the same values and on values past int64.
 *
 *     make bench
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "ut_dec.h"

#define N 4096
#define ROUNDS 2000

static dec_t price[N], amount[N], quote[N], rate[N], bal[N];
static char str[N][32];
static dec128_t P[N], A[N], Q[N], R[N], B[N];
static dec128_t wamount[N], wprice[N], wquote[N], wrate[N];
static char wstr[N][48];
static volatile int64_t sink;

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

#define BENCH(name, body)                                                   \
    do {                                                                    \
        int64_t acc = 0;                                                    \
        double t0 = now();                                                  \
        for (int k = 0; k < ROUNDS; k++)                                    \
            for (int i = 0; i < N; i++) {                                   \
                int j = (i + k) & (N - 1);                                  \
                (void)j;                                                    \
                body;                                                       \
            }                                                               \
        double t = now() - t0;                                              \
        sink = acc;                                                         \
        printf("%-44s %6.2f ns\n", name, t * 1e9 / ((double)N * ROUNDS));   \
    } while (0)

/*
 * Values past int64, for dec128_t: an amount with 18 decimals up to 10^6
 * (coef up to 10^24), a price with 8 decimals from 1 to 5000, their quote
 * with 8, a rate with 18 from 0.001 to 0.004. The same in bench_mpdec.c.
 */
static uint64_t wseed = 12345;
static uint64_t wrnd(void) { wseed ^= wseed << 13; wseed ^= wseed >> 7; wseed ^= wseed << 17; return wseed; }

static void wide_values(dec128_t *amount, dec128_t *price, dec128_t *quote, dec128_t *rate)
{
    __int128 whole = (__int128)(wrnd() % 1000000), frac = (__int128)(wrnd() % 1000000000000000000ULL);
    dec128_make(amount, whole * 1000000000000000000LL + frac, 18);
    dec128_make(price, (__int128)(100000000ULL + wrnd() % 500000000000ULL), 8);
    dec128_mul(quote, *amount, *price, 8, DEC_ROUND_DOWN);
    dec128_make(rate, (__int128)(1000000000000000ULL + wrnd() % 3000000000000000ULL), 18);
}

int main(void)
{
    srand(42);
    for (int i = 0; i < N; i++) {
        long p = 1 + rand() % 10000000;                 /* 0.01 .. 100000.00 */
        long a = 1 + ((long)rand() * 1000 + rand() % 1000) % 1000000000;
        dec_make(&price[i], p, 2);
        dec_make(&amount[i], a, 6);
        dec_mul(&quote[i], price[i], amount[i], 8, DEC_ROUND_DOWN);
        dec_make(&rate[i], 10 + rand() % 30, 4);        /* 0.0010 .. 0.0039 */
        dec_make(&bal[i], (int64_t)rand() * 1000, 8);
        dec_to_str(str[i], sizeof(str[i]), quote[i], false);
        P[i] = dec128_from_dec(price[i]);
        A[i] = dec128_from_dec(amount[i]);
        Q[i] = dec128_from_dec(quote[i]);
        R[i] = dec128_from_dec(rate[i]);
        B[i] = dec128_from_dec(bal[i]);
        wide_values(&wamount[i], &wprice[i], &wquote[i], &wrate[i]);
        dec128_to_str(wstr[i], sizeof(wstr[i]), wamount[i], false);
    }

    printf("dec_t\n");

    dec_t r;
    BENCH("add, same scale", { dec_add(&r, bal[i], quote[j]); acc += r.coef; });
    BENCH("cmp, same scale", { acc += dec_cmp(bal[i], quote[j]); });
    BENCH("add, scales 2 and 6", { dec_add(&r, price[i], amount[j]); acc += r.coef; });
    BENCH("mul price(2) x amount(6) -> 8, exact", { dec_mul(&r, price[i], amount[j], 8, DEC_ROUND_DOWN); acc += r.coef; });
    BENCH("mul quote(8) x rate(4) -> 8, UP", { dec_mul(&r, quote[i], rate[j], 8, DEC_ROUND_UP); acc += r.coef; });
    BENCH("mul price(2) x amount(6) -> 4, HALF_EVEN", { dec_mul(&r, price[i], amount[j], 4, DEC_ROUND_HALF_EVEN); acc += r.coef; });
    BENCH("div quote(8) / amount(6) -> 2, DOWN", { dec_div(&r, quote[i], amount[j], 2, DEC_ROUND_DOWN); acc += r.coef; });
    BENCH("div quote(8) / amount(6) -> 8, DOWN", { dec_div(&r, quote[i], amount[j], 8, DEC_ROUND_DOWN); acc += r.coef; });
    BENCH("rescale 8 -> 2, DOWN", { dec_rescale(&r, quote[i], 2, DEC_ROUND_DOWN); acc += r.coef; });
    BENCH("rescale 2 -> 8", { dec_rescale(&r, price[i], 8, DEC_ROUND_DOWN); acc += r.coef; });
    char buf[DEC_STR_SIZE];
    BENCH("to_str (8 decimals)", { acc += dec_to_str(buf, sizeof(buf), quote[i], false); });
    BENCH("from_str (8 decimals)", { dec_from_str(&r, str[i], 8, DEC_ROUND_DOWN); acc += r.coef; });

    dec128_t x;
    printf("\ndec128_t, the same values\n");
    BENCH("add, same scale", { dec128_add(&x, B[i], Q[j]); acc += (int64_t)x.coef; });
    BENCH("cmp, same scale", { acc += dec128_cmp(B[i], Q[j]); });
    BENCH("add, scales 2 and 6", { dec128_add(&x, P[i], A[j]); acc += (int64_t)x.coef; });
    BENCH("mul price(2) x amount(6) -> 8, exact", { dec128_mul(&x, P[i], A[j], 8, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    BENCH("mul quote(8) x rate(4) -> 8, UP", { dec128_mul(&x, Q[i], R[j], 8, DEC_ROUND_UP); acc += (int64_t)x.coef; });
    BENCH("mul price(2) x amount(6) -> 4, HALF_EVEN", { dec128_mul(&x, P[i], A[j], 4, DEC_ROUND_HALF_EVEN); acc += (int64_t)x.coef; });
    BENCH("div quote(8) / amount(6) -> 2, DOWN", { dec128_div(&x, Q[i], A[j], 2, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    BENCH("div quote(8) / amount(6) -> 8, DOWN", { dec128_div(&x, Q[i], A[j], 8, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    BENCH("rescale 8 -> 2, DOWN", { dec128_rescale(&x, Q[i], 2, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    BENCH("rescale 2 -> 8", { dec128_rescale(&x, P[i], 8, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    char buf128[DEC128_STR_SIZE];
    BENCH("to_str (8 decimals)", { acc += dec128_to_str(buf128, sizeof(buf128), Q[i], false); });
    BENCH("from_str (8 decimals)", { dec128_from_str(&x, str[i], 8, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });

    printf("\ndec128_t, values past int64: amount(18) up to 10^6\n");
    BENCH("add amount(18) + amount(18)", { dec128_add(&x, wamount[i], wamount[j]); acc += (int64_t)x.coef; });
    BENCH("mul amount(18) x price(8) -> 8, DOWN", { dec128_mul(&x, wamount[i], wprice[j], 8, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    BENCH("mul amount(18) x rate(18) -> 18, UP", { dec128_mul(&x, wamount[i], wrate[j], 18, DEC_ROUND_UP); acc += (int64_t)x.coef; });
    BENCH("div quote(8) / price(8) -> 18, DOWN", { dec128_div(&x, wquote[i], wprice[j], 18, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    BENCH("div quote(8) / amount(18) -> 8, DOWN", { dec128_div(&x, wquote[i], wamount[j], 8, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    BENCH("rescale 18 -> 8, DOWN", { dec128_rescale(&x, wamount[i], 8, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    BENCH("to_str (18 decimals)", { acc += dec128_to_str(buf128, sizeof(buf128), wamount[i], false); });
    BENCH("from_str (18 decimals)", { dec128_from_str(&x, wstr[i], 18, DEC_ROUND_DOWN); acc += (int64_t)x.coef; });
    return 0;
}
