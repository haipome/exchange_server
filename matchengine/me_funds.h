/*
 * Operations on funds from outside the market: deposits and withdrawals
 * (an update of the balance), locking and unlocking. Each one has a
 * business and a business id, and the same one is done once only: the ids
 * are remembered for update_keep_days days.
 */

# ifndef _ME_FUNDS_H_
# define _ME_FUNDS_H_

# include <stdint.h>
# include <stddef.h>

# include "ut_define.h"
# include "ut_dec.h"
# include "me_asset.h"

# define FUNDS_UPDATE   0
# define FUNDS_LOCK     1
# define FUNDS_UNLOCK   2

/* what makes an operation the same one: compared as bytes, so made with
 * funds_key_make (zeros after the business name) */
typedef struct funds_key {
    uint32_t user_id;
    uint32_t asset_id;
    uint32_t type;          /* FUNDS_xxx */
    char     business[BUSINESS_NAME_MAX_LEN + 1];
    uint64_t business_id;
} funds_key;

void funds_key_make(funds_key *key, uint32_t user_id, uint32_t asset_id, uint32_t type,
        const char *business, uint64_t business_id);

int init_funds(void);

/*
 * In a writer thread. change > 0 is a deposit, < 0 a withdrawal (refused
 * if the available balance is not enough). detail is JSON text or NULL,
 * for the balance history. Return 0 or an ERR_xxx code.
 */
int funds_update(uint32_t user_id, const asset_t *asset, const char *business, uint64_t business_id,
        dec_t change, const char *detail);
/* type FUNDS_LOCK (available -> locked) or FUNDS_UNLOCK, amount > 0 */
int funds_lock(uint32_t type, uint32_t user_id, const asset_t *asset, const char *business,
        uint64_t business_id, dec_t amount);

/* forget the ids done before `before` (a timestamp). On the main thread */
void funds_expire(double before);

/* while the state is restored */
int funds_restore(const funds_key *key, double time);

/* every id remembered, for the snapshot */
void funds_walk(void (*fn)(const funds_key *key, double time, void *arg), void *arg);
size_t funds_count(void);

# endif
