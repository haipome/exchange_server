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
        dec_to_str(want, sizeof want, a);
        if (strcmp(dec_str(a), want) != 0) __atomic_add_fetch(&fails, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
int main(void)
{
    dec_t a = DEC_INIT(150, 2), b = DEC_INIT(-5, 3), bad = DEC_INIT(1, 19);
    char line[128];
    snprintf(line, sizeof line, "%s %s %s", dec_str(a), dec_str(b), dec_str(bad));
    CHECK(strcmp(line, "1.50 -0.005 (invalid)") == 0);
    const char *s[DEC_STR_RING];
    for (int i = 0; i < DEC_STR_RING; i++) { dec_t x = { i, 0 }; s[i] = dec_str(x); }
    for (int i = 0; i < DEC_STR_RING; i++) { char w[4]; snprintf(w, sizeof w, "%d", i); CHECK(strcmp(s[i], w) == 0); }
    pthread_t th[8];
    for (long i = 0; i < 8; i++) pthread_create(&th[i], NULL, worker, (void *)i);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    printf(fails ? "%d failures\n" : "dec_str ok\n", fails);
    return fails != 0;
}
