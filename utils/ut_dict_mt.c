/*
 * Hash table shared by threads, see ut_dict_mt.h.
 */

# define _GNU_SOURCE
# include <stdlib.h>
# include <string.h>

# include "ut_dict_mt.h"

static void rwlock_init(pthread_rwlock_t *lock)
{
    pthread_rwlockattr_t attr;
    pthread_rwlockattr_init(&attr);
    pthread_rwlockattr_setkind_np(&attr, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
    pthread_rwlock_init(lock, &attr);
    pthread_rwlockattr_destroy(&attr);
}

static uint32_t next_power(uint32_t size)
{
    uint32_t n = 4;
    while (n < size && n < (1u << 31))
        n *= 2;
    return n;
}

/*
 * References. While an entry is linked, the table holds one; every thread
 * that holds a pointer to it holds another (a pin). Unlinking drops the one
 * of the table, and whoever takes the count to zero frees the entry: one
 * atomic count decides, so exactly one thread frees it. `deleted` only
 * tells a thread that waited for the entry that it is gone.
 */

static void free_entry(dict_mt_t *dt, dict_mt_entry *entry)
{
    if (dt->type.key_destructor)
        dt->type.key_destructor(entry->key);
    if (dt->type.val_destructor)
        dt->type.val_destructor(entry->val);
    pthread_rwlock_destroy(&entry->lock);
    free(entry);
}

/* an entry that was never in the table: another thread added the key first.
 * Its key and val are the caller's, who keeps them (the key is there, see
 * dict_mt_add and dict_mt_add_wlock), unless they are copies of its own */
static void discard_entry(dict_mt_t *dt, dict_mt_entry *entry)
{
    if (dt->type.key_dup && dt->type.key_destructor)
        dt->type.key_destructor(entry->key);
    if (dt->type.val_dup && dt->type.val_destructor)
        dt->type.val_destructor(entry->val);
    pthread_rwlock_destroy(&entry->lock);
    free(entry);
}

static inline void pin(dict_mt_entry *entry)
{
    __atomic_add_fetch(&entry->refs, 1, __ATOMIC_SEQ_CST);
}

static inline void unpin(dict_mt_t *dt, dict_mt_entry *entry)
{
    if (__atomic_sub_fetch(&entry->refs, 1, __ATOMIC_ACQ_REL) == 0)
        free_entry(dt, entry);
}

static inline bool is_deleted(dict_mt_entry *entry)
{
    return __atomic_load_n(&entry->deleted, __ATOMIC_SEQ_CST);
}

/* under the table lock */
static dict_mt_entry *find(dict_mt_t *dt, const void *key, uint32_t hash)
{
    dict_mt_entry *entry = dt->table[hash & dt->mask];
    while (entry) {
        if (entry->hash == hash && dt->type.key_compare(key, entry->key) == 0)
            return entry;
        entry = entry->next;
    }
    return NULL;
}

/* under the table write lock, by a thread that holds a pin (so that the
 * count can't reach zero here): take a linked entry out, mark it, and drop
 * the reference of the table */
static void unlink_entry(dict_mt_t *dt, dict_mt_entry *entry)
{
    dict_mt_entry **link = &dt->table[entry->hash & dt->mask];
    while (*link && *link != entry)
        link = &(*link)->next;
    if (*link == NULL)
        return;
    *link = entry->next;
    __atomic_sub_fetch(&dt->used, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&entry->deleted, 1, __ATOMIC_SEQ_CST);
    __atomic_sub_fetch(&entry->refs, 1, __ATOMIC_ACQ_REL);
}

/* under the table write lock */
static void expand_if_needed(dict_mt_t *dt)
{
    if (dt->used < dt->size || dt->size >= (1u << 31))
        return;
    uint32_t new_size = dt->size * 2;
    dict_mt_entry **table = calloc(new_size, sizeof(dict_mt_entry *));
    if (table == NULL)
        return;         /* longer chains, not a failed insert */
    uint32_t mask = new_size - 1;
    for (uint32_t i = 0; i < dt->size; i++) {
        dict_mt_entry *entry = dt->table[i];
        while (entry) {
            dict_mt_entry *next = entry->next;
            uint32_t index = entry->hash & mask;
            entry->next = table[index];
            table[index] = entry;
            entry = next;
        }
    }
    free(dt->table);
    dt->table = table;
    dt->size = new_size;
    dt->mask = mask;
}

/* a new entry, made outside the table lock: key and value are copied
 * here, so that the dup functions do not run under it. pinned once. NULL
 * if memory ran out (key and val are still the caller's) */
static dict_mt_entry *new_entry(dict_mt_t *dt, void *key, void *val, uint32_t hash)
{
    dict_mt_entry *entry = malloc(sizeof(dict_mt_entry));
    if (entry == NULL)
        return NULL;
    entry->key = key;
    if (dt->type.key_dup) {
        entry->key = dt->type.key_dup(key);
        if (entry->key == NULL) {
            free(entry);
            return NULL;
        }
    }
    entry->val = val;
    if (dt->type.val_dup) {
        entry->val = dt->type.val_dup(val);
        if (entry->val == NULL) {
            if (dt->type.key_dup && dt->type.key_destructor)
                dt->type.key_destructor(entry->key);
            free(entry);
            return NULL;
        }
    }
    entry->next = NULL;
    entry->hash = hash;
    entry->refs = 1;
    entry->deleted = 0;
    rwlock_init(&entry->lock);
    return entry;
}

/* under the table write lock: the table takes a reference */
static void link_entry(dict_mt_t *dt, dict_mt_entry *entry)
{
    __atomic_add_fetch(&entry->refs, 1, __ATOMIC_RELAXED);
    expand_if_needed(dt);
    uint32_t index = entry->hash & dt->mask;
    entry->next = dt->table[index];
    dt->table[index] = entry;
    __atomic_add_fetch(&dt->used, 1, __ATOMIC_RELAXED);
}

dict_mt_t *dict_mt_create(const dict_types *type, uint32_t init_size)
{
    if (type == NULL || type->hash_function == NULL || type->key_compare == NULL)
        return NULL;
    dict_mt_t *dt = calloc(1, sizeof(dict_mt_t));
    if (dt == NULL)
        return NULL;
    dt->type = *type;
    dt->size = next_power(init_size);
    dt->mask = dt->size - 1;
    dt->table = calloc(dt->size, sizeof(dict_mt_entry *));
    if (dt->table == NULL) {
        free(dt);
        return NULL;
    }
    rwlock_init(&dt->lock);
    return dt;
}

void dict_mt_release(dict_mt_t *dt)
{
    if (dt == NULL)
        return;
    for (uint32_t i = 0; i < dt->size; i++) {
        dict_mt_entry *entry = dt->table[i];
        while (entry) {
            dict_mt_entry *next = entry->next;
            free_entry(dt, entry);
            entry = next;
        }
    }
    pthread_rwlock_destroy(&dt->lock);
    free(dt->table);
    free(dt);
}

size_t dict_mt_size(dict_mt_t *dt)
{
    return __atomic_load_n(&dt->used, __ATOMIC_RELAXED);
}

bool dict_mt_exist(dict_mt_t *dt, const void *key)
{
    uint32_t hash = dt->type.hash_function(key);
    pthread_rwlock_rdlock(&dt->lock);
    bool found = find(dt, key, hash) != NULL;
    pthread_rwlock_unlock(&dt->lock);
    return found;
}

/* find and pin under the table read lock, then lock the entry without it */
static dict_mt_entry *get_locked(dict_mt_t *dt, const void *key, bool write)
{
    uint32_t hash = dt->type.hash_function(key);
    pthread_rwlock_rdlock(&dt->lock);
    dict_mt_entry *entry = find(dt, key, hash);
    if (entry)
        pin(entry);
    pthread_rwlock_unlock(&dt->lock);
    if (entry == NULL)
        return NULL;

    if (write)
        pthread_rwlock_wrlock(&entry->lock);
    else
        pthread_rwlock_rdlock(&entry->lock);
    if (is_deleted(entry)) {
        /* deleted while this thread waited: as if it had not been there */
        pthread_rwlock_unlock(&entry->lock);
        unpin(dt, entry);
        return NULL;
    }
    return entry;
}

dict_mt_entry *dict_mt_get_rlock(dict_mt_t *dt, const void *key)
{
    return get_locked(dt, key, false);
}

dict_mt_entry *dict_mt_get_wlock(dict_mt_t *dt, const void *key)
{
    return get_locked(dt, key, true);
}

void dict_mt_restore(dict_mt_t *dt, dict_mt_entry *entry)
{
    pthread_rwlock_unlock(&entry->lock);
    unpin(dt, entry);
}

int dict_mt_add(dict_mt_t *dt, void *key, void *val)
{
    uint32_t hash = dt->type.hash_function(key);
    if (dict_mt_exist(dt, key))
        return 1;
    dict_mt_entry *entry = new_entry(dt, key, val, hash);
    if (entry == NULL)
        return -1;

    pthread_rwlock_wrlock(&dt->lock);
    if (find(dt, key, hash) != NULL) {
        /* added by another thread in between */
        pthread_rwlock_unlock(&dt->lock);
        discard_entry(dt, entry);
        return 1;
    }
    link_entry(dt, entry);
    pthread_rwlock_unlock(&dt->lock);
    unpin(dt, entry);           /* the pin of new_entry(): not held */
    return 0;
}

dict_mt_entry *dict_mt_add_wlock(dict_mt_t *dt, void *key, void *val, bool *exist)
{
    for (;;) {
        dict_mt_entry *entry = get_locked(dt, key, true);
        if (entry) {
            if (exist)
                *exist = true;
            return entry;
        }

        uint32_t hash = dt->type.hash_function(key);
        dict_mt_entry *fresh = new_entry(dt, key, val, hash);
        if (fresh == NULL)
            return NULL;
        /* locked before anyone can see it: nobody waits on it here */
        pthread_rwlock_wrlock(&fresh->lock);

        pthread_rwlock_wrlock(&dt->lock);
        if (find(dt, key, hash) != NULL) {
            /* added by another thread in between: take that one */
            pthread_rwlock_unlock(&dt->lock);
            pthread_rwlock_unlock(&fresh->lock);
            discard_entry(dt, fresh);
            continue;
        }
        link_entry(dt, fresh);
        pthread_rwlock_unlock(&dt->lock);
        if (exist)
            *exist = false;
        return fresh;           /* the pin of new_entry() is the caller's */
    }
}

int dict_mt_delete(dict_mt_t *dt, const void *key)
{
    uint32_t hash = dt->type.hash_function(key);
    pthread_rwlock_wrlock(&dt->lock);
    dict_mt_entry *entry = find(dt, key, hash);
    if (entry == NULL) {
        pthread_rwlock_unlock(&dt->lock);
        return 0;
    }
    pin(entry);
    unlink_entry(dt, entry);
    pthread_rwlock_unlock(&dt->lock);
    unpin(dt, entry);           /* frees it, unless someone holds it */
    return 1;
}

void dict_mt_delete_locked(dict_mt_t *dt, dict_mt_entry *entry)
{
    /* the entry lock is held and the table lock taken after it: allowed,
     * since no thread waits for an entry while it holds the table */
    pthread_rwlock_wrlock(&dt->lock);
    if (!is_deleted(entry))
        unlink_entry(dt, entry);
    pthread_rwlock_unlock(&dt->lock);
    dict_mt_restore(dt, entry);
}

int dict_mt_delete_if(dict_mt_t *dt, const void *key, bool (*can_delete)(const void *key, const void *val))
{
    dict_mt_entry *entry = get_locked(dt, key, true);
    if (entry == NULL)
        return 0;
    if (!can_delete(entry->key, entry->val)) {
        dict_mt_restore(dt, entry);
        return 0;
    }
    dict_mt_delete_locked(dt, entry);
    return 1;
}

int dict_mt_iter_init(dict_mt_iterator *iter, dict_mt_t *dt, bool write)
{
    memset(iter, 0, sizeof(*iter));
    iter->dt = dt;
    iter->write = write;

    pthread_rwlock_rdlock(&dt->lock);
    size_t n = dt->used;
    if (n > 0) {
        iter->items = malloc(n * sizeof(dict_mt_entry *));
        if (iter->items == NULL) {
            pthread_rwlock_unlock(&dt->lock);
            return -1;
        }
        for (uint32_t i = 0; i < dt->size; i++) {
            for (dict_mt_entry *entry = dt->table[i]; entry; entry = entry->next) {
                pin(entry);
                iter->items[iter->count++] = entry;
            }
        }
    }
    pthread_rwlock_unlock(&dt->lock);
    return 0;
}

dict_mt_entry *dict_mt_iter_next(dict_mt_iterator *iter)
{
    if (iter->current) {
        dict_mt_restore(iter->dt, iter->current);
        iter->current = NULL;
    }
    while (iter->pos < iter->count) {
        dict_mt_entry *entry = iter->items[iter->pos++];
        if (iter->write)
            pthread_rwlock_wrlock(&entry->lock);
        else
            pthread_rwlock_rdlock(&entry->lock);
        if (is_deleted(entry)) {
            dict_mt_restore(iter->dt, entry);
            continue;
        }
        iter->current = entry;
        return entry;
    }
    return NULL;
}

void dict_mt_iter_release(dict_mt_iterator *iter)
{
    if (iter->current) {
        dict_mt_restore(iter->dt, iter->current);
        iter->current = NULL;
    }
    while (iter->pos < iter->count)
        unpin(iter->dt, iter->items[iter->pos++]);
    free(iter->items);
    iter->items = NULL;
    iter->count = 0;
}
