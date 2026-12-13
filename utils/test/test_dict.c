/*
 * ut_dict and ut_dict_mt.
 *   one thread: random operations checked against a plain array model
 *   threads: adds, lookups, changes, deletes and iterations at once on few
 *   keys, checked by sums that every thread keeps (run under ASan and TSan)
 *   threads adding the same new keys at once to a table that keeps the
 *   caller's keys and values: the loser keeps its value, freed once
 *   a dup that runs out of memory: the insert fails, nothing is kept or
 *   leaked (ASan), a replaced value stays
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "ut_dict_mt.h"

/* ut_dict.c itself, for what is static in it: SipHash and its random key */
#include "../ut_dict.c"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* keys: strings, copied by the table; values: malloc'd ints, freed by it */
static uint32_t str_hash(const void *k) { return dict_hash_str(k); }
static int str_cmp(const void *a, const void *b) { return strcmp(a, b); }
static void *str_dup(const void *k) { return strdup(k); }
static void *int_dup(const void *v) { int *p = malloc(sizeof(int)); *p = *(const int *)v; return p; }
static long live_vals;          /* values not yet freed, checked at the end */
static void *int_dup_counted(const void *v) { __atomic_add_fetch(&live_vals, 1, __ATOMIC_RELAXED); return int_dup(v); }
static void int_free_counted(void *v) { __atomic_sub_fetch(&live_vals, 1, __ATOMIC_RELAXED); free(v); }

static uint64_t s = 88172645463325252ULL;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }

static void test_siphash(void)
{
    /* vectors of the SipHash paper: key 00..0f, messages 00, 00 01, ... */
    uint8_t msg[64];
    for (int i = 0; i < 64; i++)
        msg[i] = (uint8_t)i;
    uint64_t k0 = 0x0706050403020100ULL, k1 = 0x0f0e0d0c0b0a0908ULL;
    CHECK(ut_siphash(k0, k1, msg, 0, 2, 4) == 0x726fdb47dd0e0e31ULL);
    CHECK(ut_siphash(k0, k1, msg, 15, 2, 4) == 0xa129ca6149be45e5ULL);
    /* a string hashes the same every time in a process */
    uint32_t a = dict_hash_str("BTCUSDT");
    CHECK(a == dict_hash_str("BTCUSDT"));
    /* the hash depends on the key */
    CHECK(ut_siphash(1, 2, "BTCUSDT", 7, 1, 3) != ut_siphash(3, 4, "BTCUSDT", 7, 1, 3));
    /* and the key is drawn at random: drawn again, it is another one */
    uint64_t k0_was = sip_k0;
    uint64_t k1_was = sip_k1;
    sip_seed();
    CHECK(sip_k0 != k0_was || sip_k1 != k1_was);
    sip_k0 = k0_was;
    sip_k1 = k1_was;
}

#define NKEYS 512
static void test_dict(void)
{
    dict_types t = { str_hash, str_cmp, str_dup, int_dup_counted, free, int_free_counted };
    dict_t *dt = dict_create(&t, 0);
    int model[NKEYS];
    int present[NKEYS] = { 0 };
    char key[32];

    for (int i = 0; i < 400000; i++) {
        int k = (int)(rnd() % NKEYS), v = (int)(rnd() % 1000000);
        snprintf(key, sizeof(key), "key-%d", k);
        switch (rnd() % 5) {
        case 0: {
            dict_entry *e = dict_add(dt, key, &v);
            CHECK((e != NULL) == !present[k]);
            if (e) { present[k] = 1; model[k] = v; }
            break;
        }
        case 1: {
            int r = dict_replace(dt, key, &v);
            CHECK(r == (present[k] ? 0 : 1));
            present[k] = 1; model[k] = v;
            break;
        }
        case 2: {
            CHECK(dict_delete(dt, key) == present[k]);
            present[k] = 0;
            break;
        }
        default: {
            dict_entry *e = dict_find(dt, key);
            CHECK((e != NULL) == present[k]);
            if (e) CHECK(*(int *)e->val == model[k]);
        }
        }
        if (i % 50000 == 0) {
            /* every entry once, deleting half of them on the way */
            long n = 0, want = 0;
            for (int j = 0; j < NKEYS; j++) want += present[j];
            dict_iterator it;
            dict_entry *e;
            dict_iter_init(&it, dt);
            while ((e = dict_next(&it)) != NULL) {
                int j = atoi((char *)e->key + 4);
                CHECK(present[j] && *(int *)e->val == model[j]);
                n++;
                if (rnd() & 1) { present[j] = 0; dict_delete(dt, e->key); }
            }
            CHECK(n == want);
        }
    }
    long n = 0;
    for (int j = 0; j < NKEYS; j++) n += present[j];
    CHECK((long)dict_size(dt) == n);
    dict_clear(dt);
    CHECK(dict_size(dt) == 0 && dict_find(dt, "key-1") == NULL);
    dict_release(dt);
    CHECK(live_vals == 0);
}

/*
 * Threads. Every key holds a counter. A thread that adds a key with value 1,
 * or adds 1 to a key under its write lock, counts +1; a thread that deletes
 * a key counts minus the value it saw under the lock (dict_mt_delete_if).
 * At the end the counters still in the table plus those deleted must equal
 * all the increments.
 */
#define MT_KEYS 64
#define MT_THREADS 8
#define MT_OPS 200000

static dict_mt_t *mt;
static long increments[MT_THREADS], removed[MT_THREADS];

static __thread long saw;
static bool take_value(const void *k, const void *v) { (void)k; saw = *(const int *)v; return true; }

static void *worker(void *arg)
{
    long id = (long)arg;
    uint64_t r = 0x9E3779B97F4A7C15ULL * (uint64_t)(id + 1);
    char key[32];
    for (int i = 0; i < MT_OPS; i++) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        snprintf(key, sizeof(key), "k%d", (int)(r % MT_KEYS));
        int one = 1;
        switch ((r >> 20) % 8) {
        case 0: case 1: case 2: {                       /* get or add, then +1 */
            bool exist;
            dict_mt_entry *e = dict_mt_add_wlock(mt, key, &one, &exist);
            if (exist)
                (*(int *)e->val)++;
            increments[id]++;
            dict_mt_restore(mt, e);
            break;
        }
        case 3: {                                       /* +1 only if there */
            dict_mt_entry *e = dict_mt_get_wlock(mt, key);
            if (e) { (*(int *)e->val)++; increments[id]++; dict_mt_restore(mt, e); }
            break;
        }
        case 4: {                                       /* read */
            dict_mt_entry *e = dict_mt_get_rlock(mt, key);
            if (e) { if (*(int *)e->val <= 0) abort(); dict_mt_restore(mt, e); }
            break;
        }
        case 5:                                         /* delete, keeping what it held */
            if (dict_mt_delete_if(mt, key, take_value))
                removed[id] += saw;
            break;
        case 6: {                                       /* delete from under the lock */
            dict_mt_entry *e = dict_mt_get_wlock(mt, key);
            if (e) { removed[id] += *(int *)e->val; dict_mt_delete_locked(mt, e); }
            break;
        }
        default: {                                      /* walk, now and then */
            if ((r >> 40) % 64 == 0) {
                dict_mt_iterator it;
                dict_mt_entry *e;
                if (dict_mt_iter_init(&it, mt, true) == 0) {
                    while ((e = dict_mt_iter_next(&it)) != NULL) {
                        (*(int *)e->val)++;
                        increments[id]++;
                    }
                    dict_mt_iter_release(&it);
                }
            }
        }
        }
    }
    return NULL;
}

static void test_dict_mt(void)
{
    dict_types t = { str_hash, str_cmp, str_dup, int_dup_counted, free, int_free_counted };
    mt = dict_mt_create(&t, 0);
    pthread_t th[MT_THREADS];
    for (long i = 0; i < MT_THREADS; i++)
        pthread_create(&th[i], NULL, worker, (void *)i);
    for (int i = 0; i < MT_THREADS; i++)
        pthread_join(th[i], NULL);

    long inc = 0, rem = 0, left = 0, n = 0;
    for (int i = 0; i < MT_THREADS; i++) { inc += increments[i]; rem += removed[i]; }
    dict_mt_iterator it;
    dict_mt_entry *e;
    CHECK(dict_mt_iter_init(&it, mt, false) == 0);
    while ((e = dict_mt_iter_next(&it)) != NULL) { left += *(int *)e->val; n++; }
    dict_mt_iter_release(&it);
    printf("dict_mt: %ld increments, %ld deleted with their keys, %ld left in %ld keys\n", inc, rem, left, n);
    CHECK(inc == rem + left);
    CHECK((long)dict_mt_size(mt) == n);

    /* single thread semantics */
    int v = 7;
    CHECK(dict_mt_add(mt, "x", &v) == 0);
    CHECK(dict_mt_add(mt, "x", &v) == 1);
    CHECK(dict_mt_exist(mt, "x"));
    CHECK(dict_mt_delete(mt, "x") == 1 && dict_mt_delete(mt, "x") == 0);
    CHECK(dict_mt_get_rlock(mt, "x") == NULL);
    dict_mt_release(mt);
    CHECK(live_vals == 0);
}

/*
 * A table that keeps the caller's keys and values as they are (no dup),
 * as the balances of matchengine: threads add the same new keys at once.
 * The one that adds a key gives its value to the table; the others get
 * the entry with *exist, and free their own (dict_mt_add_wlock), or get 1
 * (dict_mt_add). Every value is freed once: ASan sees a second free.
 */
#define RACE_THREADS 8
#define RACE_KEYS 4
#define RACE_ROUNDS 2000

static dict_mt_t *race;
static pthread_barrier_t race_start;
static long race_vals;          /* values not yet freed */

static uint32_t id_hash(const void *k) { return dict_hash_u32((uint32_t)(uintptr_t)k); }
static int id_cmp(const void *a, const void *b) { return a != b; }
static void *counted_val(void)
{
    __atomic_add_fetch(&race_vals, 1, __ATOMIC_RELAXED);
    return malloc(16);
}
static void counted_free(void *v)
{
    __atomic_sub_fetch(&race_vals, 1, __ATOMIC_RELAXED);
    free(v);
}

static void *racer(void *arg)
{
    long id = (long)arg;
    pthread_barrier_wait(&race_start);
    for (uintptr_t k = 1; k <= RACE_KEYS; k++) {
        void *val = counted_val();
        if (id % 2 == 0) {
            bool exist;
            dict_mt_entry *e = dict_mt_add_wlock(race, (void *)k, val, &exist);
            if (exist)
                counted_free(val);
            dict_mt_restore(race, e);
        } else {
            if (dict_mt_add(race, (void *)k, val) != 0)
                counted_free(val);
        }
    }
    return NULL;
}

static void test_dict_mt_race(void)
{
    dict_types t = { id_hash, id_cmp, NULL, NULL, NULL, counted_free };
    for (int round = 0; round < RACE_ROUNDS; round++) {
        race = dict_mt_create(&t, 0);
        pthread_barrier_init(&race_start, NULL, RACE_THREADS);
        pthread_t th[RACE_THREADS];
        for (long i = 0; i < RACE_THREADS; i++)
            pthread_create(&th[i], NULL, racer, (void *)i);
        for (int i = 0; i < RACE_THREADS; i++)
            pthread_join(th[i], NULL);
        CHECK(dict_mt_size(race) == RACE_KEYS);
        CHECK(race_vals == RACE_KEYS);
        dict_mt_release(race);
        pthread_barrier_destroy(&race_start);
        CHECK(race_vals == 0);
    }
    printf("dict_mt: %d rounds of %d threads adding the same %d keys\n", RACE_ROUNDS, RACE_THREADS, RACE_KEYS);
}

/*
 * A dup that runs out of memory, made to fail on purpose: the insert
 * fails, the table is as it was, and a copy made before (the key, when the
 * value fails) is freed, which the leak check of ASan sees.
 */
enum { FAIL_NONE, FAIL_KEY, FAIL_VAL };
static int fail_dup;    /* the next dup of this kind returns NULL */

static void *str_dup_or_fail(const void *k)
{
    if (fail_dup == FAIL_KEY) {
        fail_dup = FAIL_NONE;
        return NULL;
    }
    return strdup(k);
}

static void *int_dup_or_fail(const void *v)
{
    if (fail_dup == FAIL_VAL) {
        fail_dup = FAIL_NONE;
        return NULL;
    }
    return int_dup_counted(v);
}

static void test_dup_fail(void)
{
    dict_types t = { str_hash, str_cmp, str_dup_or_fail, int_dup_or_fail, free, int_free_counted };
    long live_before = live_vals;
    int one = 1;
    int two = 2;

    dict_t *d = dict_create(&t, 0);
    fail_dup = FAIL_KEY;
    CHECK(dict_add(d, "a", &one) == NULL);
    fail_dup = FAIL_VAL;
    CHECK(dict_add(d, "a", &one) == NULL);
    CHECK(dict_size(d) == 0);
    CHECK(dict_find(d, "a") == NULL);
    fail_dup = FAIL_VAL;
    CHECK(dict_replace(d, "a", &one) == -1);
    CHECK(dict_size(d) == 0);
    /* a replace that can't copy the new value keeps the old one */
    CHECK(dict_add(d, "a", &one) != NULL);
    fail_dup = FAIL_VAL;
    CHECK(dict_replace(d, "a", &two) == -1);
    CHECK(*(int *)dict_find(d, "a")->val == 1);
    dict_release(d);

    dict_mt_t *m = dict_mt_create(&t, 0);
    bool exist;
    fail_dup = FAIL_KEY;
    CHECK(dict_mt_add(m, "a", &one) == -1);
    fail_dup = FAIL_VAL;
    CHECK(dict_mt_add(m, "a", &one) == -1);
    fail_dup = FAIL_KEY;
    CHECK(dict_mt_add_wlock(m, "a", &one, &exist) == NULL);
    fail_dup = FAIL_VAL;
    CHECK(dict_mt_add_wlock(m, "a", &one, &exist) == NULL);
    CHECK(dict_mt_size(m) == 0);
    CHECK(dict_mt_exist(m, "a") == false);
    dict_mt_release(m);

    CHECK(live_vals == live_before);
    printf("dup failures: inserts fail, nothing kept\n");
}

int main(void)
{
    test_siphash();
    test_dict();
    test_dict_mt();
    test_dict_mt_race();
    test_dup_fail();
    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("dict tests ok\n");
    return 0;
}
