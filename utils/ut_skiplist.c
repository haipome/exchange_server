/*
 * Skip list, see ut_skiplist.h.
 */

# include <stdlib.h>
# include <string.h>

# include "ut_skiplist.h"

static skiplist_node *new_node(int level, void *value)
{
    skiplist_node *node = malloc(sizeof(skiplist_node) + (size_t)level * sizeof(skiplist_link));
    if (node == NULL)
        return NULL;
    node->value = value;
    node->level = level;
    memset(node->link, 0, (size_t)level * sizeof(skiplist_link));
    return node;
}

skiplist_t *skiplist_create(const skiplist_type *type)
{
    if (type == NULL || type->compare == NULL)
        return NULL;
    skiplist_t *list = calloc(1, sizeof(skiplist_t));
    if (list == NULL)
        return NULL;
    list->type = *type;
    list->level = 1;
    /* a different sequence for every list, never 0 for xorshift */
    list->rand = (uint64_t)(uintptr_t)list * 0x9E3779B97F4A7C15ULL | 1;
    list->header = new_node(SKIPLIST_MAX_LEVEL, NULL);
    if (list->header == NULL) {
        free(list);
        return NULL;
    }
    return list;
}

/* a level with probability 1/4 to go one higher: two random bits a step */
static int random_level(skiplist_t *list)
{
    uint64_t x = list->rand;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    list->rand = x;
    /* the high bits of xorshift are the better ones; the bit set on top
     * caps the level at SKIPLIST_MAX_LEVEL */
    uint64_t bits = (x >> 16) | (1ULL << (2 * (SKIPLIST_MAX_LEVEL - 1)));
    return 1 + __builtin_ctzll(bits) / 2;
}

/*
 * For every level, the last node before the place of `value`. Returns the
 * node after the place at level 0: the first one >= value.
 */
static skiplist_node *search(skiplist_t *list, const void *value, skiplist_node **update)
{
    skiplist_node *node = list->header;
    for (int i = list->level - 1; i >= 0; i--) {
        while (node->link[i].next && list->type.compare(node->link[i].next->value, value) < 0)
            node = node->link[i].next;
        if (update)
            update[i] = node;
    }
    return node->link[0].next;
}

skiplist_node *skiplist_insert(skiplist_t *list, void *value)
{
    skiplist_node *update[SKIPLIST_MAX_LEVEL];
    skiplist_node *next = search(list, value, update);
    if (next && list->type.compare(next->value, value) == 0)
        return NULL;

    int level = random_level(list);
    skiplist_node *node = new_node(level, value);
    if (node == NULL)
        return NULL;
    if (list->type.dup) {
        node->value = list->type.dup(value);
    }
    if (level > list->level) {
        for (int i = list->level; i < level; i++)
            update[i] = list->header;
        list->level = level;
    }
    /* between update[i] and the node after it, at every level of the node */
    for (int i = 0; i < level; i++) {
        skiplist_node *after = update[i]->link[i].next;
        node->link[i].next = after;
        node->link[i].prev = update[i];
        update[i]->link[i].next = node;
        if (after)
            after->link[i].prev = node;
    }
    list->len++;
    return node;
}

skiplist_node *skiplist_find(skiplist_t *list, const void *value)
{
    skiplist_node *node = search(list, value, NULL);
    if (node && list->type.compare(node->value, value) == 0)
        return node;
    return NULL;
}

skiplist_node *skiplist_find_ge(skiplist_t *list, const void *value)
{
    return search(list, value, NULL);
}

void skiplist_delete(skiplist_t *list, skiplist_node *node)
{
    /* the node before and the one after it are joined, at every level of
     * it: no search */
    for (int i = 0; i < node->level; i++) {
        skiplist_node *before = node->link[i].prev;
        skiplist_node *after = node->link[i].next;
        before->link[i].next = after;
        if (after)
            after->link[i].prev = before;
    }
    while (list->level > 1 && list->header->link[list->level - 1].next == NULL)
        list->level--;
    if (list->type.free)
        list->type.free(node->value);
    free(node);
    list->len--;
}

int skiplist_remove(skiplist_t *list, const void *value)
{
    skiplist_node *node = search(list, value, NULL);
    if (node == NULL || list->type.compare(node->value, value) != 0)
        return 0;
    skiplist_delete(list, node);
    return 1;
}

void skiplist_clear(skiplist_t *list)
{
    skiplist_node *node = list->header->link[0].next;
    while (node) {
        skiplist_node *next = node->link[0].next;
        if (list->type.free)
            list->type.free(node->value);
        free(node);
        node = next;
    }
    memset(list->header->link, 0, SKIPLIST_MAX_LEVEL * sizeof(skiplist_link));
    list->level = 1;
    list->len = 0;
}

void skiplist_release(skiplist_t *list)
{
    if (list == NULL)
        return;
    skiplist_clear(list);
    free(list->header);
    free(list);
}

void skiplist_iter_init(skiplist_iter *iter, const skiplist_t *list)
{
    iter->next = list->header->link[0].next;
}

void skiplist_iter_from(skiplist_iter *iter, skiplist_node *node)
{
    iter->next = node;
}

skiplist_node *skiplist_next(skiplist_iter *iter)
{
    skiplist_node *node = iter->next;
    if (node)
        iter->next = node->link[0].next;
    return node;
}
