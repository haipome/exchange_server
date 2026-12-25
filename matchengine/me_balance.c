/*
 * The balances of the users, see me_balance.h.
 */

# include <stdlib.h>
# include <string.h>

# include "me_balance.h"
# include "me_binlog.h"
# include "me_change.h"
# include "nw_log.h"

/* a field of a balance, for move */
typedef enum balance_field {
    FIELD_NONE,             /* outside the balance */
    FIELD_AVAILABLE,
    FIELD_FROZEN,
} balance_field;

/* a balance as it is kept */
typedef struct balance_entry {
    balance_t balance;      /* first: a balance_t of the dict is one of these */
    uint32_t  noted;        /* see change_balance */
} balance_entry;

static dict_mt_t *dict_balance;     /* user_id -> dict_t of asset id -> balance_entry */

static uint32_t id_hash(const void *key)
{
    return dict_hash_u32((uint32_t)(uintptr_t)key);
}

static int id_compare(const void *a, const void *b)
{
    return a != b;
}

static void user_free(void *val)
{
    dict_release(val);
}

static dict_t *user_create(void)
{
    dict_types type = { id_hash, id_compare, NULL, NULL, NULL, free };
    return dict_create(&type, 8);
}

int init_balance(void)
{
    dict_types type = { id_hash, id_compare, NULL, NULL, NULL, user_free };
    dict_balance = dict_mt_create(&type, 1 << 16);
    return dict_balance ? 0 : -1;
}

int balance_lock_write(balance_user *user, uint32_t user_id)
{
    user->user_id = user_id;
    user->write = true;
    user->ndirty = 0;
    user->entry = dict_mt_get_wlock(dict_balance, (void *)(uintptr_t)user_id);
    if (user->entry)
        return 0;

    /* the first asset of this user: its table is made outside the lock */
    dict_t *assets = user_create();
    if (assets == NULL)
        return -1;
    bool exist;
    user->entry = dict_mt_add_wlock(dict_balance, (void *)(uintptr_t)user_id, assets, &exist);
    if (user->entry == NULL || exist)
        dict_release(assets);
    return user->entry ? 0 : -1;
}

int balance_lock_read(balance_user *u, uint32_t user_id)
{
    u->user_id = user_id;
    u->write = false;
    u->ndirty = 0;
    u->entry = dict_mt_get_rlock(dict_balance, (void *)(uintptr_t)user_id);
    return u->entry ? 0 : -1;
}

static void flush_dirty(balance_user *u);

void balance_unlock(balance_user *u)
{
    flush_dirty(u);
    if (u->write && dict_size((dict_t *)u->entry->val) == 0)
        dict_mt_delete_locked(dict_balance, u->entry);
    else
        dict_mt_restore(dict_balance, u->entry);
    u->entry = NULL;
}

static balance_t *find(balance_user *u, const asset_t *asset)
{
    dict_entry *e = dict_find(u->entry->val, (void *)(uintptr_t)asset->id);
    return e ? e->val : NULL;
}

static void zero(const asset_t *asset, balance_t *b)
{
    dec_make(&b->available, 0, asset->prec);
    dec_make(&b->frozen, 0, asset->prec);
}

static bool is_empty(const balance_t *b)
{
    return dec_is_zero(b->available) && dec_is_zero(b->frozen);
}

void balance_get(balance_user *u, const asset_t *asset, balance_t *b)
{
    balance_t *found = find(u, asset);
    if (found)
        *b = *found;
    else
        zero(asset, b);
}

void balance_foreach(balance_user *u, void (*fn)(const asset_t *asset, const balance_t *b, void *arg), void *arg)
{
    dict_iterator iter;
    dict_entry *e;
    dict_iter_init(&iter, u->entry->val);
    while ((e = dict_next(&iter)) != NULL) {
        const asset_t *asset = asset_get_id((uint32_t)(uintptr_t)e->key);
        if (asset)
            fn(asset, e->val, arg);
    }
}

/* the balance of an asset to change, made if missing */
static balance_t *touch(balance_user *u, const asset_t *asset)
{
    balance_t *balance = find(u, asset);
    if (balance)
        return balance;
    balance_entry *entry = malloc(sizeof(balance_entry));
    if (entry == NULL)
        return NULL;
    entry->noted = 0;
    balance = &entry->balance;
    zero(asset, balance);
    if (dict_add(u->entry->val, (void *)(uintptr_t)asset->id, balance) == NULL) {
        free(entry);
        return NULL;
    }
    return balance;
}

/* the changed balances: their record to the binlog, and away if they are
 * all zeros */
static void flush_dirty(balance_user *user)
{
    for (int i = 0; i < user->ndirty; i++) {
        const asset_t *asset = user->dirty[i];
        balance_t *b = find(user, asset);
        if (b == NULL)
            continue;
        binlog_balance(user->user_id, asset->id, b);
        if (is_empty(b))
            dict_delete(user->entry->val, (void *)(uintptr_t)asset->id);
    }
    user->ndirty = 0;
}

/* after a change: the asset is noted, to go to the binlog once (flush_dirty) */
static void mark_dirty(balance_user *u, const asset_t *asset)
{
    for (int i = 0; i < u->ndirty; i++) {
        if (u->dirty[i] == asset)
            return;
    }
    if (u->ndirty == BALANCE_DIRTY_MAX)
        flush_dirty(u);
    u->dirty[u->ndirty] = asset;
    u->ndirty++;
}

/* amount as a positive value of the scale of the asset */
static int to_prec(const asset_t *asset, dec_t amount, dec_t *out)
{
    bool fits = true;
    if (dec_sign(amount) <= 0)
        fits = false;
    if (amount.scale > asset->prec)
        fits = false;
    if (fits && dec_rescale(out, amount, asset->prec, DEC_ROUND_DOWN) < 0)
        fits = false;
    if (!fits) {
        log_fatal("bug: amount %s of %s (prec %d)", dec_str(amount, false), asset->name, asset->prec);
        return -2;
    }
    return 0;
}

/* the field of a balance, or NULL for FIELD_NONE */
static dec_t *field_of(balance_t *b, balance_field field)
{
    switch (field) {
    case FIELD_AVAILABLE:
        return &b->available;
    case FIELD_FROZEN:
        return &b->frozen;
    case FIELD_NONE:
        return NULL;
    }
    return NULL;
}

/*
 * Move amount from one field to another; FIELD_NONE is outside the
 * balance: from it, the amount comes in; to it, the amount goes out.
 * -1 if from has not enough.
 */
static int move(balance_user *user, const asset_t *asset, dec_t amount, balance_field from, balance_field to)
{
    if (!user->write) {
        log_fatal("bug: a change of the balance of user %u without the write lock", user->user_id);
        return -2;
    }
    dec_t scaled;
    if (to_prec(asset, amount, &scaled) < 0)
        return -2;
    balance_t *balance = touch(user, asset);
    if (balance == NULL) {
        log_fatal("out of memory");
        return -2;
    }
    dec_t *src = field_of(balance, from);
    dec_t *dst = field_of(balance, to);

    /* the new values first, so that nothing changes if one can't be had */
    dec_t src_new = { 0, 0 };
    dec_t dst_new = { 0, 0 };
    if (src != NULL) {
        if (dec_cmp(*src, scaled) < 0) {
            /* not enough; a balance touch() just made is away again */
            if (is_empty(balance))
                dict_delete(user->entry->val, (void *)(uintptr_t)asset->id);
            return -1;
        }
        if (dec_sub(&src_new, *src, scaled) < 0)
            goto overflow;
    }
    if (dst != NULL) {
        if (dec_add(&dst_new, *dst, scaled) < 0)
            goto overflow;
    }

    if (src != NULL)
        *src = src_new;
    if (dst != NULL)
        *dst = dst_new;
    mark_dirty(user, asset);
    /* the system user has the fee of every trade: nobody looks at it */
    if (user->user_id != 0)
        change_balance(&((balance_entry *)balance)->noted, user->user_id, asset->id);
    return 0;

overflow:
    log_fatal("bug: overflow, user %u, %s %s", user->user_id, asset->name, dec_str(scaled, false));
    return -2;
}

int balance_add(balance_user *u, const asset_t *asset, dec_t amount)
{
    return move(u, asset, amount, FIELD_NONE, FIELD_AVAILABLE);
}

int balance_sub(balance_user *u, const asset_t *asset, dec_t amount)
{
    return move(u, asset, amount, FIELD_AVAILABLE, FIELD_NONE);
}

int balance_freeze(balance_user *u, const asset_t *asset, dec_t amount)
{
    return move(u, asset, amount, FIELD_AVAILABLE, FIELD_FROZEN);
}

int balance_unfreeze(balance_user *u, const asset_t *asset, dec_t amount)
{
    return move(u, asset, amount, FIELD_FROZEN, FIELD_AVAILABLE);
}

int balance_sub_frozen(balance_user *u, const asset_t *asset, dec_t amount)
{
    return move(u, asset, amount, FIELD_FROZEN, FIELD_NONE);
}

int balance_set(balance_user *user, const asset_t *asset, const balance_t *src)
{
    /* both or neither */
    dec_t available;
    if (dec_rescale(&available, src->available, asset->prec, DEC_ROUND_DOWN) < 0)
        return -1;
    dec_t frozen;
    if (dec_rescale(&frozen, src->frozen, asset->prec, DEC_ROUND_DOWN) < 0)
        return -1;
    balance_t *b = touch(user, asset);
    if (b == NULL)
        return -1;
    b->available = available;
    b->frozen = frozen;
    if (is_empty(b))
        dict_delete(user->entry->val, (void *)(uintptr_t)asset->id);
    return 0;
}

dec_t balance_total(const balance_t *b)
{
    dec_t t = b->available;
    dec_add(&t, t, b->frozen);
    return t;
}

int balance_walk(void (*fn)(uint32_t user_id, const asset_t *asset, const balance_t *b, void *arg), void *arg)
{
    dict_mt_iterator iter;
    dict_mt_entry *e;
    if (dict_mt_iter_init(&iter, dict_balance, false) < 0)
        return -1;
    while ((e = dict_mt_iter_next(&iter)) != NULL) {
        uint32_t user_id = (uint32_t)(uintptr_t)e->key;
        dict_iterator it;
        dict_entry *a;
        dict_iter_init(&it, e->val);
        while ((a = dict_next(&it)) != NULL) {
            const asset_t *asset = asset_get_id((uint32_t)(uintptr_t)a->key);
            if (asset)
                fn(user_id, asset, a->val, arg);
        }
    }
    dict_mt_iter_release(&iter);
    return 0;
}

size_t balance_user_count(void)
{
    return dict_mt_size(dict_balance);
}
