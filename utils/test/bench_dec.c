/*
 * Timings of ut_dec: the operations an exchange does most.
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
                body;                                                       \
            }                                                               \
        double t = now() - t0;                                              \
        sink = acc;                                                         \
        printf("%-40s %6.2f ns\n", name, t * 1e9 / ((double)N * ROUNDS));   \
    } while (0)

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
    }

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
    return 0;
}
