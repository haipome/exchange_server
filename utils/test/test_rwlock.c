/*
 * Stress test of ut_rwlock: writers and readers on a few locks, checking
 * that a writer is alone and that readers see no half done change; then
 * the time of a contended lock against pthread_rwlock.
 *
 *     test_rwlock [seconds] [spin_ns]
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdint.h>
# include <pthread.h>
# include <time.h>
# include <unistd.h>

# include "ut_rwlock.h"

# define LOCKS 3

typedef struct guarded {
    rwlock_t lock;
    uint64_t a, b;              /* changed together by writers */
    int      writers_in;        /* checked with atomics */
    int      readers_in;
    uint64_t writes, reads;
    int      max_readers;
} guarded;

static guarded g[LOCKS];
static int stop;
static int failed;

static void fail(const char *what)
{
    fprintf(stderr, "FAIL: %s\n", what);
    __atomic_store_n(&failed, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
}

static void work(int n)
{
    for (volatile int i = 0; i < n; i++)
        ;
}

static void *writer(void *arg)
{
    uint64_t seed = (uintptr_t)arg * 7919 + 1;
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        guarded *x = &g[(seed >> 33) % LOCKS];
        if ((seed >> 20) % 8 == 0) {
            if (!rwlock_trywrlock(&x->lock))
                continue;
        } else {
            rwlock_wrlock(&x->lock);
        }
        if (__atomic_add_fetch(&x->writers_in, 1, __ATOMIC_RELAXED) != 1 ||
                __atomic_load_n(&x->readers_in, __ATOMIC_RELAXED) != 0)
            fail("a writer is not alone");
        x->a++;
        work((int)((seed >> 40) % 200));
        x->b++;
        x->writes++;
        __atomic_sub_fetch(&x->writers_in, 1, __ATOMIC_RELAXED);
        rwlock_unlock(&x->lock);
        work((int)((seed >> 48) % 300));
    }
    return NULL;
}

static void *reader(void *arg)
{
    uint64_t seed = (uintptr_t)arg * 104729 + 3;
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        guarded *x = &g[(seed >> 33) % LOCKS];
        if ((seed >> 20) % 8 == 0) {
            if (!rwlock_tryrdlock(&x->lock))
                continue;
        } else {
            rwlock_rdlock(&x->lock);
        }
        int in = __atomic_add_fetch(&x->readers_in, 1, __ATOMIC_RELAXED);
        if (__atomic_load_n(&x->writers_in, __ATOMIC_RELAXED) != 0)
            fail("a reader with a writer in");
        int m = __atomic_load_n(&x->max_readers, __ATOMIC_RELAXED);
        while (in > m && !__atomic_compare_exchange_n(&x->max_readers, &m, in, false,
                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            ;
        uint64_t a = x->a;
        work((int)((seed >> 40) % 100));
        if (x->b != a)
            fail("a reader saw a half done write");
        __atomic_add_fetch(&x->reads, 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&x->readers_in, 1, __ATOMIC_RELAXED);
        rwlock_unlock(&x->lock);
        work((int)((seed >> 48) % 500));
    }
    return NULL;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int stress(int seconds, int nw, int nr)
{
    memset(g, 0, sizeof(g));
    for (int i = 0; i < LOCKS; i++)
        rwlock_init(&g[i].lock);
    __atomic_store_n(&stop, 0, __ATOMIC_RELAXED);
    pthread_t th[64];
    int n = 0;
    for (int i = 0; i < nw; i++)
        pthread_create(&th[n++], NULL, writer, (void *)(uintptr_t)(i + 1));
    for (int i = 0; i < nr; i++)
        pthread_create(&th[n++], NULL, reader, (void *)(uintptr_t)(i + 100));
    for (int s = 0; s < seconds * 10 && !__atomic_load_n(&stop, __ATOMIC_RELAXED); s++)
        usleep(100000);
    __atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < n; i++)
        pthread_join(th[i], NULL);
    uint64_t w = 0, r = 0;
    int maxr = 0;
    for (int i = 0; i < LOCKS; i++) {
        if (g[i].a != g[i].writes || g[i].b != g[i].writes)
            fail("a write was lost");
        w += g[i].writes;
        r += g[i].reads;
        if (g[i].max_readers > maxr)
            maxr = g[i].max_readers;
        if (g[i].lock.state || g[i].lock.writers || g[i].lock.wsleep || g[i].lock.rsleep)
            fail("the lock is not left free");
    }
    uint64_t waits, sleeps;
    rwlock_stats(&waits, &sleeps);
    printf("  %d writers, %d readers: %llu writes, %llu reads, up to %d readers together; "
            "waits %llu, sleeps %llu\n", nw, nr, (unsigned long long)w, (unsigned long long)r, maxr,
            (unsigned long long)waits, (unsigned long long)sleeps);
    return failed;
}

/* the time of n lock/unlock pairs of a few writers on one lock, holding
 * it for `hold` turns of work */
static pthread_rwlock_t plock;
static rwlock_t ulock;
static int use_pthread, hold_turns;
static uint64_t shared_counter;

static void *bench_writer(void *arg)
{
    long n = (long)(intptr_t)arg;
    for (long i = 0; i < n; i++) {
        if (use_pthread)
            pthread_rwlock_wrlock(&plock);
        else
            rwlock_wrlock(&ulock);
        shared_counter++;
        work(hold_turns);
        if (use_pthread)
            pthread_rwlock_unlock(&plock);
        else
            rwlock_unlock(&ulock);
        work(hold_turns);
    }
    return NULL;
}

static void bench(int threads, long n, int hold)
{
    hold_turns = hold;
    for (use_pthread = 1; use_pthread >= 0; use_pthread--) {
        pthread_rwlock_init(&plock, NULL);
        rwlock_init(&ulock);
        shared_counter = 0;
        pthread_t th[16];
        double t0 = now();
        for (int i = 0; i < threads; i++)
            pthread_create(&th[i], NULL, bench_writer, (void *)(intptr_t)n);
        for (int i = 0; i < threads; i++)
            pthread_join(th[i], NULL);
        double t = now() - t0;
        if (shared_counter != (uint64_t)threads * (uint64_t)n)
            fail("bench: a count was lost");
        printf("  %-14s %d threads, hold %d: %.0f ns a lock\n", use_pthread ? "pthread_rwlock" : "ut_rwlock",
                threads, hold, t * 1e9 / ((double)threads * (double)n));
    }
}

int main(int argc, char *argv[])
{
    int seconds = argc > 1 ? atoi(argv[1]) : 3;
    if (argc > 2)
        rwlock_set_spin((uint32_t)atoi(argv[2]));
    printf("stress:\n");
    if (stress(seconds, 2, 0) || stress(seconds, 4, 2) || stress(seconds, 1, 4) || stress(seconds, 3, 3))
        return 1;
    rwlock_set_spin(0);
    printf("stress, no spin:\n");
    if (stress(seconds, 4, 2))
        return 1;
    if (argc > 2)
        rwlock_set_spin((uint32_t)atoi(argv[2]));
    else
        rwlock_set_spin(20000);
    printf("bench:\n");
    bench(2, 2000000, 200);
    bench(4, 1000000, 200);
    printf(failed ? "FAILED\n" : "ok\n");
    return failed;
}
