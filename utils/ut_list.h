/*
 * Doubly linked list of values.
 */

# ifndef _UT_LIST_H_
# define _UT_LIST_H_

# include <stddef.h>

/*
 * Every node holds a pointer to a value. With dup, the list keeps a copy of
 * what it is given; with free, it frees its values when their nodes go.
 * compare is used by list_find() only. All three are optional.
 *
 * Not thread safe.
 */
typedef struct list_type {
    void *(*dup)(const void *value);
    void (*free)(void *value);
    int (*compare)(const void *value1, const void *value2);
} list_type;

typedef struct list_node {
    struct list_node *prev;
    struct list_node *next;
    void *value;
} list_node;

/* the fields are for reading only */
typedef struct list_t {
    list_node *head;
    list_node *tail;
    list_type  type;
    size_t     len;
} list_t;

/* lives on the stack of the caller, see list_iter_init() */
typedef struct list_iter {
    list_node *next;
    int direction;
} list_iter;

# define LIST_START_HEAD 0
# define LIST_START_TAIL 1

# define list_len(l)        ((l)->len)
# define list_head(l)       ((l)->head)
# define list_tail(l)       ((l)->tail)
# define list_prev_node(n)  ((n)->prev)
# define list_next_node(n)  ((n)->next)
# define list_node_value(n) ((n)->value)

/* type may be NULL: no dup, no free, no compare */
list_t *list_create(const list_type *type);
/* delete every node (free is called), the list stays */
void list_clear(list_t *list);
/* delete every node and free the list. NULL is allowed */
void list_release(list_t *list);

/* add a value at the head, at the tail, or before or after a node of the
 * list. Return the new node, NULL if memory runs out */
list_node *list_add_head(list_t *list, void *value);
list_node *list_add_tail(list_t *list, void *value);
list_node *list_insert(list_t *list, list_node *pos, void *value, int before);

/* take a node out and free it (and its value, with free) */
void list_del(list_t *list, list_node *node);
/* take a node out and return its value, without freeing the value */
void *list_pop(list_t *list, list_node *node);

/* move a node to the head, or to the tail */
void list_move_head(list_t *list, list_node *node);
void list_move_tail(list_t *list, list_node *node);

/* the first node whose value compare() calls equal, or (without compare)
 * that holds this pointer. NULL if none */
list_node *list_find(list_t *list, const void *value);
/* the node at index: 0 the head, -1 the tail, -2 the one before... NULL if
 * out of range */
list_node *list_index(list_t *list, long index);

/* a copy of the list (values copied with dup if set). NULL if memory runs
 * out */
list_t *list_dup(const list_t *list);

/*
 * Iteration, from the head or from the tail:
 *
 *     list_iter iter;
 *     list_node *node;
 *     list_iter_init(&iter, list, LIST_START_HEAD);
 *     while ((node = list_next(&iter)) != NULL)
 *         ...
 *
 * The node just returned may be deleted before the next call.
 */
void list_iter_init(list_iter *iter, const list_t *list, int direction);
list_node *list_next(list_iter *iter);

# endif
