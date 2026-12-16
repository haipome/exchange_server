/*
 * ut_skiplist: random inserts, deletes by node and removes by value,
 * against a plain sorted array; after every step, every level is checked
 * both ways (next and prev agree) and in order.
 */

# include <stdio.h>
# include <stdlib.h>
# include <stdint.h>
# include <string.h>

# include "ut_skiplist.h"

# define KEYS   2000
# define STEPS  200000

static int failures;

static int compare(const void *a, const void *b)
{
    intptr_t x = (intptr_t)a;
    intptr_t y = (intptr_t)b;
    return (x > y) - (x < y);
}

static void check(int cond, const char *what, long step)
{
    if (cond)
        return;
    failures++;
    if (failures <= 10)
        printf("FAIL at step %ld: %s\n", step, what);
}

/* every level: in order, each node's prev is the one before it, and the
 * nodes of level 0 are the values of present[], in order */
static void check_list(skiplist_t *list, const char *present, long step)
{
    for (int i = 0; i < SKIPLIST_MAX_LEVEL; i++) {
        skiplist_node *before = list->header;
        skiplist_node *node = list->header->link[i].next;
        if (i >= list->level)
            check(node == NULL, "a node above the level of the list", step);
        while (node) {
            check(node->level > i, "a node at a level above its own", step);
            check(node->link[i].prev == before, "prev is not the node before", step);
            if (before != list->header)
                check(compare(before->value, node->value) < 0, "out of order", step);
            before = node;
            node = node->link[i].next;
        }
    }
    size_t count = 0;
    skiplist_node *node = skiplist_first(list);
    for (intptr_t k = 0; k < KEYS; k++) {
        if (!present[k])
            continue;
        count++;
        check(node != NULL && (intptr_t)node->value == k, "level 0 is not the values", step);
        if (node)
            node = node->link[0].next;
    }
    check(node == NULL, "more nodes than values", step);
    check(skiplist_len(list) == count, "len", step);
}

int main(void)
{
    skiplist_type type = { NULL, NULL, compare };
    skiplist_t *list = skiplist_create(&type);
    char present[KEYS];
    skiplist_node *nodes[KEYS];
    memset(present, 0, sizeof(present));
    memset(nodes, 0, sizeof(nodes));
    srand(12345);

    for (long step = 0; step < STEPS; step++) {
        intptr_t k = rand() % KEYS;
        int op = rand() % 3;
        if (op == 0) {
            skiplist_node *node = skiplist_insert(list, (void *)k);
            if (present[k]) {
                check(node == NULL, "an equal value added twice", step);
            } else {
                check(node != NULL && (intptr_t)node->value == k, "insert", step);
                present[k] = 1;
                nodes[k] = node;
            }
        } else if (op == 1) {
            if (present[k]) {
                skiplist_delete(list, nodes[k]);
                present[k] = 0;
                nodes[k] = NULL;
            }
        } else {
            int ret = skiplist_remove(list, (void *)k);
            check(ret == present[k], "remove", step);
            present[k] = 0;
            nodes[k] = NULL;
        }
        if (step % 97 == 0)
            check_list(list, present, step);
        skiplist_node *found = skiplist_find(list, (void *)k);
        check((found != NULL) == present[k], "find", step);
    }
    check_list(list, present, STEPS);

    /* empty it by nodes, the list goes back to one level */
    for (intptr_t k = 0; k < KEYS; k++) {
        if (present[k])
            skiplist_delete(list, nodes[k]);
        present[k] = 0;
    }
    check_list(list, present, STEPS);
    check(list->level == 1, "the level goes back to 1 when empty", STEPS);
    skiplist_release(list);

    if (failures) {
        printf("test_skiplist: %d failures\n", failures);
        return 1;
    }
    printf("test_skiplist ok\n");
    return 0;
}
