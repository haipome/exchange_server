/*
 * dec_str: the ring of buffers of a thread, and threads that use it at
 * the same time.
 */
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include "ut_dec.h"
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static void *worker(void *arg)
{
    long id = (long)arg;
    char want[DEC_STR_SIZE];
    for (int i = 0; i < 200000; i++) {
        dec_t a = { id * 1000003 + i, (int64_t)(i % 19) };
        dec_to_str(want, sizeof want, a, false);
        if (strcmp(dec_str(a, false), want) != 0) __atomic_add_fetch(&fails, 1, __ATOMIC_RELAXED);
        a.coef *= (int64_t)(i % 7 == 0 ? 1000 : 1);     /* some with trailing zeros */
        dec_to_str(want, sizeof want, dec_normalize(a), false);
        { char tw[DEC_STR_SIZE]; dec_to_str(tw, sizeof tw, a, true); if (strcmp(tw, want) != 0) __atomic_add_fetch(&fails, 1, __ATOMIC_RELAXED); }
        if (strcmp(dec_str(a, true), want) != 0) __atomic_add_fetch(&fails, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
int main(void)
{
    dec_t a = DEC_INIT(150, 2), b = DEC_INIT(-5, 3), bad = DEC_INIT(1, 19);
    char line[128];
    snprintf(line, sizeof line, "%s %s %s", dec_str(a, false), dec_str(b, false), dec_str(bad, false));
    CHECK(strcmp(line, "1.50 -0.005 (invalid)") == 0);
    const char *s[DEC_STR_RING];
    for (int i = 0; i < DEC_STR_RING; i++) { dec_t x = { i, 0 }; s[i] = dec_str(x, false); }
    for (int i = 0; i < DEC_STR_RING; i++) { char w[12]; snprintf(w, sizeof w, "%d", i); CHECK(strcmp(s[i], w) == 0); }
    pthread_t th[8];
    for (long i = 0; i < 8; i++) pthread_create(&th[i], NULL, worker, (void *)i);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    printf(fails ? "%d failures\n" : "dec_str ok\n", fails);
    return fails != 0;
}
