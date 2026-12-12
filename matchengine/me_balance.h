/*
 * The balances of the users: for every user and every asset it holds,
 * available, frozen and locked.
 */

# ifndef _ME_BALANCE_H_
# define _ME_BALANCE_H_

# include <stdint.h>
# include <stdbool.h>

# include "ut_dec.h"
# include "ut_dict.h"
# include "ut_dict_mt.h"
# include "me_asset.h"

typedef struct balance_t {
    dec_t available;
    dec_t frozen;
    dec_t lock;
} balance_t;

/*
 * The balances of a user are behind one lock, taken for a moment: to
 * freeze, to settle one side of a deal, to read. A thread holds the lock of
 * one user at a time (doc/matchengine_design.md, 6), and takes no other
 * lock while it does.
 *
 *     balance_user u;
 *     if (balance_lock_write(&u, user_id) == 0) {
 *         ret = balance_freeze(&u, asset, amount);
 *         balance_unlock(&u);
 *     }
 */
# define BALANCE_DIRTY_MAX 8

typedef struct balance_user {
    uint32_t       user_id;
    bool           write;
    dict_mt_entry *entry;       /* entry->val: dict_t of asset id -> balance_t */
    /* the assets changed under this lock: each goes to the binlog once, with
     * its last value, when the lock is let go */
    int            ndirty;
    const asset_t *dirty[BALANCE_DIRTY_MAX];
} balance_user;

int init_balance(void);

/* the user, write locked; created if it has nothing yet. -1 if memory ran
 * out */
int balance_lock_write(balance_user *u, uint32_t user_id);
/* the user, read locked. -1 if it has no balance at all */
int balance_lock_read(balance_user *u, uint32_t user_id);
/* let the user go; one with nothing left is removed */
void balance_unlock(balance_user *u);

/* the balance of an asset, zeros if the user has none */
void balance_get(balance_user *u, const asset_t *asset, balance_t *b);
/* every asset the user has: fn for each */
void balance_foreach(balance_user *u, void (*fn)(const asset_t *asset, const balance_t *b, void *arg), void *arg);

/*
 * Changes, with the write lock. amount > 0, with no more decimals than the
 * asset has. Each returns 0, or:
 *   -1  not enough (available, frozen or locked): nothing changed
 *   -2  bad amount, or a result too big for an int64: a bug, logged
 * The balances changed go to the binlog when the lock is let go, under it:
 * one record for each, however many changes it had.
 */
int balance_add(balance_user *u, const asset_t *asset, dec_t amount);           /* available += */
int balance_sub(balance_user *u, const asset_t *asset, dec_t amount);           /* available -= */
int balance_freeze(balance_user *u, const asset_t *asset, dec_t amount);        /* available -> frozen */
int balance_unfreeze(balance_user *u, const asset_t *asset, dec_t amount);      /* frozen -> available */
int balance_sub_frozen(balance_user *u, const asset_t *asset, dec_t amount);    /* frozen -= : paying from it */
int balance_lock(balance_user *u, const asset_t *asset, dec_t amount);          /* available -> lock */
int balance_unlock_asset(balance_user *u, const asset_t *asset, dec_t amount);  /* lock -> available */

/* set the whole balance of an asset, without binlog: for loading a
 * snapshot and replaying the binlog */
int balance_set(balance_user *u, const asset_t *asset, const balance_t *b);

/* the total of a balance: available + frozen + lock */
dec_t balance_total(const balance_t *b);

/* walk every user, for the snapshot: on a process where nothing else runs */
void balance_walk(void (*fn)(uint32_t user_id, const asset_t *asset, const balance_t *b, void *arg), void *arg);
size_t balance_user_count(void);

# endif
