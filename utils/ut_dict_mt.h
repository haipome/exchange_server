/*
 * Hash table shared by threads, with a lock on every entry.
 */

# ifndef _UT_DICT_MT_H_
# define _UT_DICT_MT_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>

# include "ut_dict.h"
# include "ut_rwlock.h"

/*
 * Two kinds of locks: one for the table, held for moments, to find an entry
 * or to link and unlink one; and one on every entry, held by the caller for
 * as long as it works on the value. Both are ut_rwlock: they spin a while
 * before they sleep.
 *
 * The rule that keeps it free of deadlocks and of convoys: no thread waits
 * for an entry lock while it holds the table lock. A lookup finds the
 * entry under the table lock and pins it (a count of the threads that hold
 * a pointer to it), lets the table go, and only then waits for the entry.
 * A deleted entry is unlinked at once, and freed by the last thread that
 * lets it go: a thread that was waiting for it finds it deleted and gets
 * NULL, as if the key had not been there.
 *
 *     dict_mt_entry *e = dict_mt_get_wlock(dt, &key);   locked and pinned
 *     if (e) {
 *         ... e->val ...
 *         dict_mt_restore(dt, e);                       unlocked and unpinned
 *     }
 *
 * While a thread holds an entry, it may take the entry lock of another of
 * the same table only in an order that all threads keep (by key, say):
 * two threads that take two entries in opposite orders deadlock, as with
 * any two locks.
 *
 * The table lock prefers writers, and is never held for long: a writer that
 * adds or deletes waits for lookups in progress, which take a moment, and
 * new lookups wait for it.
 */

typedef struct dict_mt_entry {
    void *key;
    void *val;                  /* read and changed under the entry lock */
    struct dict_mt_entry *next;
    uint32_t hash;
    int refs;                   /* the table while linked, and the pins: atomic */
    int deleted;                /* atomic */
    rwlock_t lock;              /* ut_rwlock: held for moments, spins before it sleeps */
} dict_mt_entry;

/* the fields are for reading only */
typedef struct dict_mt_t {
    dict_mt_entry **table;
    dict_types type;
    uint32_t size;
    uint32_t mask;
    uint32_t used;              /* read it with dict_mt_size() */
    rwlock_t lock;             /* the table lock, ut_rwlock too */
} dict_mt_t;

/* lives on the stack of the caller, see dict_mt_iter_init() */
typedef struct dict_mt_iterator {
    dict_mt_t *dt;
    dict_mt_entry **items;      /* pinned when the iteration began */
    size_t count;
    size_t pos;
    dict_mt_entry *current;     /* locked, released by the next call */
    bool write;
} dict_mt_iterator;

/* create a table, dict_types as for dict_t. NULL if hash_function or
 * key_compare is missing, or memory runs out */
dict_mt_t *dict_mt_create(const dict_types *type, uint32_t init_size);
/* free the table and every entry. No other thread may use it any more,
 * and no entry may be held */
void dict_mt_release(dict_mt_t *dt);

size_t dict_mt_size(dict_mt_t *dt);
bool dict_mt_exist(dict_mt_t *dt, const void *key);

/* insert a key that is not there. returns 0, 1 if it is there already
 * (nothing changed), -1 if memory ran out. Who owns key and val: as in
 * ut_dict.h; with 1 or -1 they are still the caller's */
int dict_mt_add(dict_mt_t *dt, void *key, void *val);

/* the entry of a key, read locked or write locked, and pinned; NULL if
 * the key is not there. Give it back with dict_mt_restore() */
dict_mt_entry *dict_mt_get_rlock(dict_mt_t *dt, const void *key);
dict_mt_entry *dict_mt_get_wlock(dict_mt_t *dt, const void *key);

/* the entry of a key, write locked; inserted with `val` if the key is not
 * there (then *exist is false). NULL only if memory ran out. Who owns key
 * and val: as in ut_dict.h; with *exist true, or NULL, they are still the
 * caller's (without val_dup, free val then) */
dict_mt_entry *dict_mt_add_wlock(dict_mt_t *dt, void *key, void *val, bool *exist);

/* unlock and unpin an entry from any of the functions above */
void dict_mt_restore(dict_mt_t *dt, dict_mt_entry *entry);

/* delete a key: returns 1 if it was there, 0 if not. A thread that holds
 * the entry keeps it, value included, until it restores it */
int dict_mt_delete(dict_mt_t *dt, const void *key);
/* delete a key if can_delete(key, val) says so, checked under the entry
 * lock. returns 1 if deleted, 0 if not (not there, or kept) */
int dict_mt_delete_if(dict_mt_t *dt, const void *key, bool (*can_delete)(const void *key, const void *val));
/* delete the entry the caller holds write locked, and restore it: for the
 * case where the work on the value decides that it goes (it became empty) */
void dict_mt_delete_locked(dict_mt_t *dt, dict_mt_entry *entry);

/*
 * Iteration over the entries that were there when it began, in no
 * particular order. Each entry is returned locked (read or write, as asked)
 * and stays locked until the next call or dict_mt_iter_release(), which
 * must always be called. Entries deleted in the meantime are skipped, and
 * the table lock is not held while it runs: other threads go on adding,
 * deleting and looking up. It holds one entry lock at a time. The entry
 * returned may be deleted with dict_mt_delete(), but not given back with
 * dict_mt_restore() or dict_mt_delete_locked(): the iterator does that.
 *
 *     dict_mt_iterator iter;
 *     dict_mt_entry *e;
 *     if (dict_mt_iter_init(&iter, dt, false) == 0) {
 *         while ((e = dict_mt_iter_next(&iter)) != NULL)
 *             ...
 *         dict_mt_iter_release(&iter);
 *     }
 *
 * dict_mt_iter_init() returns -1 if memory ran out: it notes every entry
 * at the start, one pointer each.
 */
int dict_mt_iter_init(dict_mt_iterator *iter, dict_mt_t *dt, bool write);
dict_mt_entry *dict_mt_iter_next(dict_mt_iterator *iter);
void dict_mt_iter_release(dict_mt_iterator *iter);

# endif
