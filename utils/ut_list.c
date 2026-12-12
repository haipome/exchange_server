/*
 * Doubly linked list of values, see ut_list.h.
 */

# include <stdlib.h>
# include <string.h>

# include "ut_list.h"

list_t *list_create(const list_type *type)
{
    list_t *list = calloc(1, sizeof(list_t));
    if (list == NULL)
        return NULL;
    if (type)
        list->type = *type;
    return list;
}

static list_node *new_node(list_t *list, void *value)
{
    list_node *node = malloc(sizeof(list_node));
    if (node == NULL)
        return NULL;
    node->value = list->type.dup ? list->type.dup(value) : value;
    node->prev = node->next = NULL;
    return node;
}

/* link a node that is in no list before `pos`, or at the tail if pos is
 * NULL */
static void link_before(list_t *list, list_node *node, list_node *pos)
{
    node->next = pos;
    node->prev = pos ? pos->prev : list->tail;
    if (node->prev)
        node->prev->next = node;
    else
        list->head = node;
    if (pos)
        pos->prev = node;
    else
        list->tail = node;
    list->len++;
}

static void unlink_node(list_t *list, list_node *node)
{
    if (node->prev)
        node->prev->next = node->next;
    else
        list->head = node->next;
    if (node->next)
        node->next->prev = node->prev;
    else
        list->tail = node->prev;
    node->prev = node->next = NULL;
    list->len--;
}

list_node *list_add_head(list_t *list, void *value)
{
    list_node *node = new_node(list, value);
    if (node)
        link_before(list, node, list->head);
    return node;
}

list_node *list_add_tail(list_t *list, void *value)
{
    list_node *node = new_node(list, value);
    if (node)
        link_before(list, node, NULL);
    return node;
}

list_node *list_insert(list_t *list, list_node *pos, void *value, int before)
{
    list_node *node = new_node(list, value);
    if (node)
        link_before(list, node, before ? pos : pos->next);
    return node;
}

void *list_pop(list_t *list, list_node *node)
{
    void *value = node->value;
    unlink_node(list, node);
    free(node);
    return value;
}

void list_del(list_t *list, list_node *node)
{
    void *value = list_pop(list, node);
    if (list->type.free)
        list->type.free(value);
}

void list_move_head(list_t *list, list_node *node)
{
    if (list->head == node)
        return;
    unlink_node(list, node);
    link_before(list, node, list->head);
}

void list_move_tail(list_t *list, list_node *node)
{
    if (list->tail == node)
        return;
    unlink_node(list, node);
    link_before(list, node, NULL);
}

void list_clear(list_t *list)
{
    list_node *node = list->head;
    while (node) {
        list_node *next = node->next;
        if (list->type.free)
            list->type.free(node->value);
        free(node);
        node = next;
    }
    list->head = list->tail = NULL;
    list->len = 0;
}

void list_release(list_t *list)
{
    if (list == NULL)
        return;
    list_clear(list);
    free(list);
}

list_node *list_find(list_t *list, const void *value)
{
    for (list_node *node = list->head; node; node = node->next) {
        if (list->type.compare ? list->type.compare(node->value, value) == 0 : node->value == value)
            return node;
    }
    return NULL;
}

list_node *list_index(list_t *list, long index)
{
    list_node *node;
    if (index < 0) {
        for (node = list->tail, index = -index - 1; node && index > 0; index--)
            node = node->prev;
    } else {
        for (node = list->head; node && index > 0; index--)
            node = node->next;
    }
    return node;
}

list_t *list_dup(const list_t *orig)
{
    list_t *copy = list_create(&orig->type);
    if (copy == NULL)
        return NULL;
    for (list_node *node = orig->head; node; node = node->next) {
        if (list_add_tail(copy, node->value) == NULL) {
            list_release(copy);
            return NULL;
        }
    }
    return copy;
}

void list_iter_init(list_iter *iter, const list_t *list, int direction)
{
    iter->direction = direction;
    iter->next = direction == LIST_START_HEAD ? list->head : list->tail;
}

list_node *list_next(list_iter *iter)
{
    list_node *node = iter->next;
    if (node)
        iter->next = iter->direction == LIST_START_HEAD ? node->next : node->prev;
    return node;
}
