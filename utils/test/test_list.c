/* ut_list and ut_skiplist against plain arrays, under ASan */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ut_list.h"
#include "ut_skiplist.h"
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static uint64_t s = 88172645463325252ULL;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }

static long live;
static void *int_dup(const void *v) { live++; int *p = malloc(sizeof(int)); *p = *(const int *)v; return p; }
static void int_free(void *v) { live--; free(v); }
static int int_cmp(const void *a, const void *b) { int x = *(const int *)a, y = *(const int *)b; return (x > y) - (x < y); }

static void test_list(void)
{
    list_type t = { int_dup, int_free, int_cmp };
    list_t *l = list_create(&t);
    int model[4096], n = 0;
    for (int i = 0; i < 200000; i++) {
        int v = (int)(rnd() % 1000), op = (int)(rnd() % 8);
        if (op == 0 || n == 0) { list_add_head(l, &v); memmove(model + 1, model, n * sizeof(int)); model[0] = v; n++; }
        else if (op == 1) { list_add_tail(l, &v); model[n++] = v; }
        else if (op == 2) {                               /* insert before or after index k */
            int k = (int)(rnd() % n), before = (int)(rnd() & 1);
            list_insert(l, list_index(l, k), &v, before);
            int at = before ? k : k + 1;
            memmove(model + at + 1, model + at, (n - at) * sizeof(int)); model[at] = v; n++;
        } else if (op == 3) {                             /* delete at index k, negative too */
            int k = (int)(rnd() % n);
            list_del(l, list_index(l, (rnd() & 1) ? k : k - n));
            memmove(model + k, model + k + 1, (n - k - 1) * sizeof(int)); n--;
        } else if (op == 4) {                             /* move to head / tail */
            int k = (int)(rnd() % n), x = model[k];
            if (rnd() & 1) { list_move_head(l, list_index(l, k)); memmove(model + 1, model, k * sizeof(int)); model[0] = x; }
            else { list_move_tail(l, list_index(l, k)); memmove(model + k, model + k + 1, (n - k - 1) * sizeof(int)); model[n - 1] = x; }
        } else if (op == 5) {                             /* find: the first equal */
            list_node *f = list_find(l, &v); int k = -1;
            for (int j = 0; j < n; j++) if (model[j] == v) { k = j; break; }
            CHECK((f == NULL) == (k < 0)); if (f) CHECK(f == list_index(l, k));
        }
        if (n > 4000) { list_clear(l); n = 0; }
        if (i % 1000 == 0) {                              /* both directions, deleting on the way */
            CHECK(list_len(l) == (size_t)n);
            list_iter it; list_node *node; int j = 0;
            list_iter_init(&it, l, LIST_START_HEAD);
            while ((node = list_next(&it)) != NULL) CHECK(*(int *)node->value == model[j++]);
            CHECK(j == n);
            list_iter_init(&it, l, LIST_START_TAIL); j = n;
            while ((node = list_next(&it)) != NULL) CHECK(*(int *)node->value == model[--j]);
            list_t *d = list_dup(l); CHECK(d && list_len(d) == (size_t)n); list_release(d);
        }
    }
    list_iter it; list_node *node;
    list_iter_init(&it, l, LIST_START_HEAD);
    while ((node = list_next(&it)) != NULL) list_del(l, node);
    CHECK(list_len(l) == 0 && list_head(l) == NULL && list_tail(l) == NULL);
    list_release(l);
    CHECK(live == 0);
}

/* the values of an order book: price, then id */
typedef struct { int price; int id; } ord;
static int ord_cmp(const void *a, const void *b)
{
    const ord *x = a, *y = b;
    if (x->price != y->price) return (x->price > y->price) - (x->price < y->price);
    return (x->id > y->id) - (x->id < y->id);
}
static int ord_qcmp(const void *a, const void *b) { return ord_cmp(a, b); }

static void test_skiplist(void)
{
    static ord pool[300000];
    static ord model[300000];
    skiplist_type t = { NULL, NULL, ord_cmp };
    skiplist_t *sl = skiplist_create(&t);
    int n = 0, next_id = 1;
    char *in = calloc(300000, 1);
    for (int i = 0; i < 600000; i++) {
        int op = (int)(rnd() % 10);
        if (op < 5 && next_id < 300000) {
            ord *o = &pool[next_id]; o->price = (int)(rnd() % 500); o->id = next_id++;
            CHECK(skiplist_insert(sl, o) != NULL); in[o->id] = 1; n++;
            CHECK(skiplist_insert(sl, o) == NULL);           /* equal value: refused */
        } else if (op < 7 && n > 0) {                        /* remove by value */
            int id = 1 + (int)(rnd() % (next_id - 1));
            CHECK(skiplist_remove(sl, &pool[id]) == in[id]);
            if (in[id]) { in[id] = 0; n--; }
        } else if (op < 8 && n > 0) {                        /* best: find, then delete the node */
            skiplist_node *f = skiplist_first(sl);
            ord *o = f->value;
            CHECK(skiplist_find(sl, o) == f);
            skiplist_delete(sl, f); in[o->id] = 0; n--;
        } else {                                             /* lower bound */
            ord key = { (int)(rnd() % 500), 0 };
            skiplist_node *g = skiplist_find_ge(sl, &key);
            int best = -1;
            for (int id = 1; id < next_id; id++)
                if (in[id] && ord_cmp(&pool[id], &key) >= 0 && (best < 0 || ord_cmp(&pool[id], &pool[best]) < 0)) best = id;
            if (i % 50 == 0) { CHECK((g == NULL) == (best < 0)); if (g) CHECK(g->value == &pool[best]); }
        }
        if (i % 20000 == 0) {
            int m = 0;
            for (int id = 1; id < next_id; id++) if (in[id]) model[m++] = pool[id];
            qsort(model, m, sizeof(ord), ord_qcmp);
            CHECK(m == n && skiplist_len(sl) == (size_t)n);
            skiplist_iter it; skiplist_node *node; int j = 0;
            skiplist_iter_init(&it, sl);
            while ((node = skiplist_next(&it)) != NULL) { CHECK(j < m && ord_cmp(node->value, &model[j]) == 0); j++; }
            CHECK(j == m);
        }
    }
    printf("skiplist: %zu values, %d levels\n", skiplist_len(sl), sl->level);
    skiplist_iter it; skiplist_node *node;                   /* delete while iterating */
    skiplist_iter_init(&it, sl);
    while ((node = skiplist_next(&it)) != NULL) skiplist_delete(sl, node);
    CHECK(skiplist_len(sl) == 0 && skiplist_first(sl) == NULL && sl->level == 1);
    skiplist_release(sl);

    skiplist_type t2 = { int_dup, int_free, int_cmp };     /* dup and free */
    skiplist_t *s2 = skiplist_create(&t2);
    for (int i = 0; i < 1000; i++) { int v = (int)(rnd() % 300); skiplist_insert(s2, &v); }
    skiplist_release(s2);
    CHECK(live == 0);
    CHECK(skiplist_create(&(skiplist_type){ NULL, NULL, NULL }) == NULL);
    free(in);
}

int main(void)
{
    test_list();
    test_skiplist();
    printf(fails ? "%d failures\n" : "list and skiplist ok\n", fails);
    return fails != 0;
}
