/*
 * Skip list: values kept in order, found, added and taken out in O(log n);
 * a node already in hand (the one skiplist_insert returned) is taken out
 * in O(1) on average, as each level links a node both ways.
 */

# ifndef _UT_SKIPLIST_H_
# define _UT_SKIPLIST_H_

# include <stddef.h>
# include <stdint.h>

/*
 * The order is the one of compare, which must be total: two values it calls
 * equal are the same value, and a list holds it once. An order book sorts
 * by price, then by order id, so that orders of one price are kept in the
 * order they came.
 *
 * With dup, the list keeps a copy of what it is given; with free, it frees
 * its values when their nodes go. Both optional, compare must be there.
 *
 * Not thread safe.
 */
typedef struct skiplist_type {
    void *(*dup)(const void *value);
    void (*free)(void *value);
    int (*compare)(const void *value1, const void *value2);
} skiplist_type;

# define SKIPLIST_MAX_LEVEL 24      /* 4^24 values before it slows down */

/* a node's place at one level: the nodes before and after it there */
typedef struct skiplist_link {
    struct skiplist_node *next;     /* NULL at the end of the level */
    struct skiplist_node *prev;     /* the header at the front of the level */
} skiplist_link;

typedef struct skiplist_node {
    void *value;
    int level;
    skiplist_link link[];           /* link[0] .. link[level - 1] */
} skiplist_node;

/* the fields are for reading only */
typedef struct skiplist_t {
    skiplist_type type;
    skiplist_node *header;      /* holds no value */
    int level;
    size_t len;
    uint64_t rand;              /* the levels of new nodes come from it */
} skiplist_t;

/* lives on the stack of the caller, see skiplist_iter_init() */
typedef struct skiplist_iter {
    skiplist_node *next;
} skiplist_iter;

# define skiplist_len(l)        ((l)->len)
# define skiplist_node_value(n) ((n)->value)
/* the first node, the smallest value (best price of a book), or NULL */
# define skiplist_first(l)      ((l)->header->link[0].next)

/* NULL if compare is missing or memory runs out */
skiplist_t *skiplist_create(const skiplist_type *type);
/* delete every node (free is called), the list stays */
void skiplist_clear(skiplist_t *list);
/* delete every node and free the list. NULL is allowed */
void skiplist_release(skiplist_t *list);

/* add a value. Returns its node, or NULL if an equal value is there
 * already (nothing changes) or memory runs out */
skiplist_node *skiplist_insert(skiplist_t *list, void *value);

/* the node of a value equal to `value`, or NULL */
skiplist_node *skiplist_find(skiplist_t *list, const void *value);
/* the node of the smallest value >= `value`, or NULL */
skiplist_node *skiplist_find_ge(skiplist_t *list, const void *value);

/* take a node of the list out and free it (and its value, with free), by
 * its links: no search, O(1) on average. The node must be in the list */
void skiplist_delete(skiplist_t *list, skiplist_node *node);
/* find a value equal to `value` and delete its node: a search, then
 * skiplist_delete. Returns 1 if there was one, 0 if not */
int skiplist_remove(skiplist_t *list, const void *value);

/*
 * Iteration in order, from the smallest value:
 *
 *     skiplist_iter iter;
 *     skiplist_node *node;
 *     skiplist_iter_init(&iter, list);
 *     while ((node = skiplist_next(&iter)) != NULL)
 *         ...
 *
 * The node just returned may be deleted before the next call. Starting
 * from a node: skiplist_iter_from(&iter, skiplist_find_ge(list, &v)).
 */
void skiplist_iter_init(skiplist_iter *iter, const skiplist_t *list);
void skiplist_iter_from(skiplist_iter *iter, skiplist_node *node);
skiplist_node *skiplist_next(skiplist_iter *iter);

# endif
