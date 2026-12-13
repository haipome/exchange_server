/*
 * Generic hash table, see ut_dict.h.
 */

# define _GNU_SOURCE
# include <stdlib.h>
# include <string.h>
# include <time.h>
# include <unistd.h>
# include <pthread.h>
# include <sys/random.h>

# include "ut_dict.h"

/*
 * SipHash-1-3, keyed with 128 random bits per process.
 */

static uint64_t sip_k0, sip_k1;
static pthread_once_t sip_once = PTHREAD_ONCE_INIT;

static void sip_seed(void)
{
    uint64_t k[2];
    if (getrandom(k, sizeof(k), 0) != (ssize_t)sizeof(k)) {
        /* no getrandom: something that differs between runs */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        k[0] = (uint64_t)ts.tv_nsec * 0x9E3779B97F4A7C15ULL ^ (uint64_t)ts.tv_sec;
        k[1] = ((uint64_t)getpid() << 32) ^ (uint64_t)(uintptr_t)&k ^ k[0] * 0xBF58476D1CE4E5B9ULL;
    }
    sip_k0 = k[0];
    sip_k1 = k[1];
}

# define ROTL(x, b) (uint64_t)(((x) << (b)) | ((x) >> (64 - (b))))

# define SIPROUND do {                                                       \
    v0 += v1; v1 = ROTL(v1, 13); v1 ^= v0; v0 = ROTL(v0, 32);               \
    v2 += v3; v3 = ROTL(v3, 16); v3 ^= v2;                                  \
    v0 += v3; v3 = ROTL(v3, 21); v3 ^= v0;                                  \
    v2 += v1; v1 = ROTL(v1, 17); v1 ^= v2; v2 = ROTL(v2, 32);               \
} while (0)

static inline uint64_t load_le64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
# if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap64(v);
# endif
    return v;
}

/* SipHash with c compression and d finalization rounds (the tests check
 * 2-4 against the vectors of the paper) */
static uint64_t ut_siphash(uint64_t k0, uint64_t k1, const void *data, size_t len, int c, int d)
{
    const uint8_t *p = data;
    uint64_t v0 = k0 ^ 0x736f6d6570736575ULL;
    uint64_t v1 = k1 ^ 0x646f72616e646f6dULL;
    uint64_t v2 = k0 ^ 0x6c7967656e657261ULL;
    uint64_t v3 = k1 ^ 0x7465646279746573ULL;
    size_t blocks = len / 8;

    for (size_t i = 0; i < blocks; i++, p += 8) {
        uint64_t m = load_le64(p);
        v3 ^= m;
        for (int r = 0; r < c; r++)
            SIPROUND;
        v0 ^= m;
    }

    uint64_t b = (uint64_t)len << 56;
    switch (len & 7) {
    case 7: b |= (uint64_t)p[6] << 48; /* fall through */
    case 6: b |= (uint64_t)p[5] << 40; /* fall through */
    case 5: b |= (uint64_t)p[4] << 32; /* fall through */
    case 4: b |= (uint64_t)p[3] << 24; /* fall through */
    case 3: b |= (uint64_t)p[2] << 16; /* fall through */
    case 2: b |= (uint64_t)p[1] << 8;  /* fall through */
    case 1: b |= (uint64_t)p[0];       /* fall through */
    default: break;
    }
    v3 ^= b;
    for (int r = 0; r < c; r++)
        SIPROUND;
    v0 ^= b;

    v2 ^= 0xff;
    for (int r = 0; r < d; r++)
        SIPROUND;
    return v0 ^ v1 ^ v2 ^ v3;
}

uint32_t dict_hash_bytes(const void *data, size_t len)
{
    pthread_once(&sip_once, sip_seed);
    return (uint32_t)ut_siphash(sip_k0, sip_k1, data, len, 1, 3);
}

uint32_t dict_hash_str(const char *s)
{
    return dict_hash_bytes(s, strlen(s));
}

/* the finalizer of splitmix64: every bit of the key moves every bit */
uint32_t dict_hash_u64(uint64_t v)
{
    v ^= v >> 30;
    v *= 0xBF58476D1CE4E5B9ULL;
    v ^= v >> 27;
    v *= 0x94D049BB133111EBULL;
    v ^= v >> 31;
    return (uint32_t)v;
}

uint32_t dict_hash_u32(uint32_t v)
{
    return dict_hash_u64(v);
}

/*
 * The table.
 */

static uint32_t next_power(uint32_t size)
{
    uint32_t n = 4;
    while (n < size && n < (1u << 31))
        n *= 2;
    return n;
}

static void free_entry(dict_t *dt, dict_entry *entry)
{
    if (dt->type.key_destructor)
        dt->type.key_destructor(entry->key);
    if (dt->type.val_destructor)
        dt->type.val_destructor(entry->val);
    free(entry);
}

dict_t *dict_create(const dict_types *type, uint32_t init_size)
{
    if (type == NULL || type->hash_function == NULL || type->key_compare == NULL)
        return NULL;
    dict_t *dt = calloc(1, sizeof(dict_t));
    if (dt == NULL)
        return NULL;
    dt->type = *type;
    dt->size = next_power(init_size);
    dt->mask = dt->size - 1;
    dt->table = calloc(dt->size, sizeof(dict_entry *));
    if (dt->table == NULL) {
        free(dt);
        return NULL;
    }
    return dt;
}

int dict_expand(dict_t *dt, uint32_t size)
{
    uint32_t new_size = next_power(size);
    if (new_size <= dt->size)
        return 0;
    dict_entry **table = calloc(new_size, sizeof(dict_entry *));
    if (table == NULL)
        return -1;
    uint32_t mask = new_size - 1;
    for (uint32_t i = 0; i < dt->size; i++) {
        dict_entry *entry = dt->table[i];
        while (entry) {
            dict_entry *next = entry->next;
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
    return 0;
}

static dict_entry *find(dict_t *dt, const void *key, uint32_t hash)
{
    dict_entry *entry = dt->table[hash & dt->mask];
    while (entry) {
        if (entry->hash == hash && dt->type.key_compare(key, entry->key) == 0)
            return entry;
        entry = entry->next;
    }
    return NULL;
}

dict_entry *dict_find(dict_t *dt, const void *key)
{
    return find(dt, key, dt->type.hash_function(key));
}

/* the key of a new entry: the caller's, or a copy; NULL if the copy failed */
static void *own_key(dict_t *dt, void *key)
{
    if (dt->type.key_dup == NULL)
        return key;
    return dt->type.key_dup(key);
}

/* the same for a value */
static void *own_val(dict_t *dt, void *val)
{
    if (dt->type.val_dup == NULL)
        return val;
    return dt->type.val_dup(val);
}

/* a key that own_key gave, for an insert that did not happen */
static void drop_key(dict_t *dt, void *key)
{
    if (dt->type.key_dup == NULL)
        return;         /* the caller's */
    if (dt->type.key_destructor)
        dt->type.key_destructor(key);
}

/* insert a key known to be absent: the entry, or NULL if memory ran out
 * (key and val are still the caller's) */
static dict_entry *insert(dict_t *dt, void *key, void *val, uint32_t hash)
{
    if (dt->used >= dt->size && dt->size < (1u << 31)) {
        /* a failed growth leaves longer chains, not a failed insert */
        dict_expand(dt, dt->size * 2);
    }
    dict_entry *entry = malloc(sizeof(dict_entry));
    if (entry == NULL)
        return NULL;
    entry->key = own_key(dt, key);
    if (entry->key == NULL && dt->type.key_dup) {
        /* only a dup says no memory with NULL: without one, a key of 0 is (void *)0 */
        free(entry);
        return NULL;
    }
    entry->val = own_val(dt, val);
    if (entry->val == NULL && dt->type.val_dup) {
        drop_key(dt, entry->key);
        free(entry);
        return NULL;
    }
    entry->hash = hash;
    uint32_t index = hash & dt->mask;
    entry->next = dt->table[index];
    dt->table[index] = entry;
    dt->used++;
    return entry;
}

dict_entry *dict_add(dict_t *dt, void *key, void *val)
{
    uint32_t hash = dt->type.hash_function(key);
    if (find(dt, key, hash) != NULL)
        return NULL;
    return insert(dt, key, val, hash);
}

int dict_replace(dict_t *dt, void *key, void *val)
{
    uint32_t hash = dt->type.hash_function(key);
    dict_entry *entry = find(dt, key, hash);
    if (entry == NULL)
        return insert(dt, key, val, hash) ? 1 : -1;
    /* the new value first: val may be the old one, or point into it */
    void *fresh = own_val(dt, val);
    if (fresh == NULL && dt->type.val_dup)
        return -1;      /* the old value stays */
    void *old = entry->val;
    entry->val = fresh;
    if (dt->type.val_destructor)
        dt->type.val_destructor(old);
    return 0;
}

int dict_delete(dict_t *dt, const void *key)
{
    uint32_t hash = dt->type.hash_function(key);
    dict_entry **link = &dt->table[hash & dt->mask];
    while (*link) {
        dict_entry *entry = *link;
        if (entry->hash == hash && dt->type.key_compare(key, entry->key) == 0) {
            *link = entry->next;
            dt->used--;
            free_entry(dt, entry);
            return 1;
        }
        link = &entry->next;
    }
    return 0;
}

void dict_clear(dict_t *dt)
{
    for (uint32_t i = 0; i < dt->size && dt->used > 0; i++) {
        dict_entry *entry = dt->table[i];
        dt->table[i] = NULL;
        while (entry) {
            dict_entry *next = entry->next;
            dt->used--;
            free_entry(dt, entry);
            entry = next;
        }
    }
}

void dict_release(dict_t *dt)
{
    if (dt == NULL)
        return;
    dict_clear(dt);
    free(dt->table);
    free(dt);
}

void dict_iter_init(dict_iterator *iter, dict_t *dt)
{
    iter->dt = dt;
    iter->index = 0;
    iter->next_entry = NULL;
}

dict_entry *dict_next(dict_iterator *iter)
{
    dict_entry *entry = iter->next_entry;
    while (entry == NULL) {
        if (iter->index >= iter->dt->size)
            return NULL;
        entry = iter->dt->table[iter->index++];
    }
    /* noted now: the entry returned may be deleted before the next call */
    iter->next_entry = entry->next;
    return entry;
}
