/*
 * Operations on funds from outside the market, see me_funds.h.
 */

# include <stdlib.h>
# include <string.h>

# include "me_funds.h"
# include "me_balance.h"
# include "me_binlog.h"
# include "me_message.h"
# include "ut_dict_mt.h"
# include "ut_misc.h"
# include "ut_log.h"

static dict_mt_t *dict_funds;       /* funds_key -> double, the time it was done */

static uint32_t key_hash(const void *key)
{
    return dict_hash_bytes(key, sizeof(funds_key));
}

static int key_compare(const void *a, const void *b)
{
    return memcmp(a, b, sizeof(funds_key));
}

static void *key_dup(const void *key)
{
    funds_key *k = malloc(sizeof(funds_key));
    if (k)
        memcpy(k, key, sizeof(funds_key));
    return k;
}

static void *time_dup(const void *val)
{
    double *t = malloc(sizeof(double));
    if (t)
        *t = *(const double *)val;
    return t;
}

void funds_key_make(funds_key *key, uint32_t user_id, uint32_t asset_id, uint32_t type,
        const char *business, uint64_t business_id)
{
    memset(key, 0, sizeof(*key));
    key->user_id = user_id;
    key->asset_id = asset_id;
    key->type = type;
    sstrncpy(key->business, business, sizeof(key->business));
    key->business_id = business_id;
}

int init_funds(void)
{
    dict_types type = { key_hash, key_compare, key_dup, time_dup, free, free };
    dict_funds = dict_mt_create(&type, 1 << 16);
    return dict_funds ? 0 : -1;
}

/*
 * The entry of a business id, new and write locked: NULL with *exist if it
 * was done already. The entry lock is taken before the one of the balance
 * (doc/matchengine_design.md, 6), and keeps a second request with the same
 * id waiting until the first is done.
 */
static dict_mt_entry *take_key(const funds_key *key, double now, bool *exist)
{
    dict_mt_entry *e = dict_mt_add_wlock(dict_funds, (void *)key, &now, exist);
    if (e && *exist) {
        dict_mt_restore(dict_funds, e);
        return NULL;
    }
    return e;
}

int funds_update(uint32_t user_id, const asset_t *asset, const char *business, uint64_t business_id,
        dec_t change, const char *detail)
{
    funds_key key;
    funds_key_make(&key, user_id, asset->id, FUNDS_UPDATE, business, business_id);
    double now = current_timestamp();
    bool exist = false;
    dict_mt_entry *e = take_key(&key, now, &exist);
    if (e == NULL)
        return exist ? ERR_REPEAT_UPDATE : ERR_INTERNAL;

    balance_user u;
    if (balance_lock_write(&u, user_id) < 0) {
        dict_mt_delete_locked(dict_funds, e);
        return ERR_INTERNAL;
    }
    int ret;
    if (dec_sign(change) > 0) {
        ret = balance_add(&u, asset, change);
    } else {
        dec_t out = { -change.coef, change.scale };    /* checked at the entry: far from INT64_MIN */
        ret = balance_sub(&u, asset, out);
    }
    balance_t after;
    balance_get(&u, asset, &after);
    if (ret == 0)
        binlog_funds(&key, now);
    balance_unlock(&u);

    if (ret < 0) {
        /* not done: the id may come again */
        dict_mt_delete_locked(dict_funds, e);
        return ret == -1 ? ERR_BALANCE_NOT_ENOUGH : ERR_INTERNAL;
    }
    dict_mt_restore(dict_funds, e);
    message_balance(now, user_id, asset, business, change, after.available, detail);
    return 0;
}

int funds_lock(uint32_t type, uint32_t user_id, const asset_t *asset, const char *business,
        uint64_t business_id, dec_t amount)
{
    funds_key key;
    funds_key_make(&key, user_id, asset->id, type, business, business_id);
    double now = current_timestamp();
    bool exist = false;
    dict_mt_entry *e = take_key(&key, now, &exist);
    if (e == NULL)
        return exist ? ERR_REPEAT_UPDATE : ERR_INTERNAL;

    balance_user u;
    if (balance_lock_write(&u, user_id) < 0) {
        dict_mt_delete_locked(dict_funds, e);
        return ERR_INTERNAL;
    }
    int ret;
    switch (type) {
    case FUNDS_LOCK:
        ret = balance_lock(&u, asset, amount);
        break;
    case FUNDS_UNLOCK:
        ret = balance_unlock_asset(&u, asset, amount);
        break;
    default:
        ret = -2;   /* not a type: an internal error */
        break;
    }
    if (ret == 0)
        binlog_funds(&key, now);
    balance_unlock(&u);

    if (ret < 0) {
        dict_mt_delete_locked(dict_funds, e);
        return ret == -1 ? ERR_BALANCE_NOT_ENOUGH : ERR_INTERNAL;
    }
    /* no history: the total does not change */
    dict_mt_restore(dict_funds, e);
    return 0;
}

void funds_expire(double before)
{
    dict_mt_iterator iter;
    dict_mt_entry *e;
    if (dict_mt_iter_init(&iter, dict_funds, false) < 0)
        return;
    size_t n = 0;
    while ((e = dict_mt_iter_next(&iter)) != NULL) {
        if (*(double *)e->val < before) {
            dict_mt_delete(dict_funds, e->key);
            n++;
        }
    }
    dict_mt_iter_release(&iter);
    if (n)
        log_info("%zu business ids expired", n);
}

int funds_restore(const funds_key *key, double time)
{
    bool exist;
    dict_mt_entry *e = dict_mt_add_wlock(dict_funds, (void *)key, &time, &exist);
    if (e == NULL)
        return -1;
    *(double *)e->val = time;
    dict_mt_restore(dict_funds, e);
    return 0;
}

void funds_walk(void (*fn)(const funds_key *key, double time, void *arg), void *arg)
{
    dict_mt_iterator iter;
    dict_mt_entry *e;
    if (dict_mt_iter_init(&iter, dict_funds, false) < 0)
        return;
    while ((e = dict_mt_iter_next(&iter)) != NULL)
        fn(e->key, *(double *)e->val, arg);
    dict_mt_iter_release(&iter);
}

size_t funds_count(void)
{
    return dict_mt_size(dict_funds);
}
