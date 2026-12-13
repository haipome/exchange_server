/*
 * Generic hash table: keys and values of any type, given by callbacks.
 */

# ifndef _UT_DICT_H_
# define _UT_DICT_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>

/*
 * The table chains its entries and keeps the hash of every key, so a lookup
 * compares keys only when the hashes are equal, and growing the table does
 * not hash again. It doubles when it holds as many entries as it has
 * buckets, and only in dict_add() / dict_replace(): deleting never moves
 * anything, which is what makes deleting while iterating safe.
 *
 * Not thread safe: see ut_dict_mt.h for a table shared by threads.
 *
 * For keys that come from outside (a client id, a name in a request), use a
 * hash that has the seed in it, dict_hash_bytes() or dict_hash_str():
 * someone who knows the hash can choose keys that all fall in one bucket.
 */

/*
 * Who owns a key and a value given to an insert:
 * - with key_dup / val_dup, the table keeps a copy of its own, and the
 *   caller keeps what it gave, whatever happens;
 * - without, the table keeps the pointer: once the insert succeeds, it is
 *   the table's, freed by the destructor (if any) when the entry goes. If
 *   the insert does not happen (the key is there, memory ran out), it is
 *   still the caller's.
 * A dup that returns NULL has run out of memory: the insert fails.
 */
typedef struct dict_types {
    /* must: hash of a key, and comparison of two keys, 0 if equal */
    uint32_t (*hash_function)(const void *key);
    int (*key_compare)(const void *key1, const void *key2);
    /* optional: copy on insert, free when the entry goes */
    void *(*key_dup)(const void *key);
    void *(*val_dup)(const void *val);
    void (*key_destructor)(void *key);
    void (*val_destructor)(void *val);
} dict_types;

typedef struct dict_entry {
    void *key;
    void *val;
    struct dict_entry *next;
    uint32_t hash;
} dict_entry;

/* the fields are for reading only */
typedef struct dict_t {
    dict_entry **table;
    dict_types type;
    uint32_t size;          /* buckets, a power of two */
    uint32_t mask;
    uint32_t used;          /* entries */
} dict_t;

/* lives on the stack of the caller, see dict_iter_init() */
typedef struct dict_iterator {
    dict_t *dt;
    uint32_t index;
    dict_entry *next_entry;
} dict_iterator;

# define dict_size(dt) ((dt)->used)

/*
 * Hashes for dict_types.hash_function. dict_hash_bytes() and dict_hash_str()
 * are SipHash-1-3 with a key that is drawn at random once per process, the
 * hash of the strings of Python and Rust: keys can't be chosen to collide.
 * dict_hash_u32() and dict_hash_u64() mix integer keys (ids, indexes).
 */
uint32_t dict_hash_bytes(const void *data, size_t len);
uint32_t dict_hash_str(const char *s);
uint32_t dict_hash_u32(uint32_t v);
uint32_t dict_hash_u64(uint64_t v);

/* create a table. returns NULL if hash_function or key_compare is missing,
 * or memory runs out */
dict_t *dict_create(const dict_types *type, uint32_t init_size);
/* delete every entry (destructors are called), the table stays */
void dict_clear(dict_t *dt);
/* delete every entry and free the table. NULL is allowed */
void dict_release(dict_t *dt);

/* the entry of a key, or NULL */
dict_entry *dict_find(dict_t *dt, const void *key);
/* insert a key that is not there yet. returns the new entry, or NULL if
 * the key is there already or memory runs out (key and val are then still
 * the caller's) */
dict_entry *dict_add(dict_t *dt, void *key, void *val);
/* insert, or replace the value of a key that is there (the old value is
 * freed by val_destructor). returns 1 if inserted, 0 if replaced, -1 if
 * memory ran out (nothing changed; key and val are still the caller's) */
int dict_replace(dict_t *dt, void *key, void *val);
/* delete a key. returns 1 if it was there, 0 if not */
int dict_delete(dict_t *dt, const void *key);
/* make room for `size` entries at once. returns 0, or -1 if memory ran
 * out (the table is as it was) */
int dict_expand(dict_t *dt, uint32_t size);

/*
 * Iteration, in no particular order:
 *
 *     dict_iterator iter;
 *     dict_entry *entry;
 *     dict_iter_init(&iter, dt);
 *     while ((entry = dict_next(&iter)) != NULL)
 *         ...
 *
 * The entry just returned may be deleted (dict_delete with its key)
 * before the next call. Deleting any other entry, or adding one, during
 * the iteration is not allowed: the next one is already noted, and an add
 * may grow and rearrange the table.
 */
void dict_iter_init(dict_iterator *iter, dict_t *dt);
dict_entry *dict_next(dict_iterator *iter);

# endif
