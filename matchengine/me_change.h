/*
 * Which balances have changed lately, for those who show them to their users:
 * every balance_notify_interval_ms the depth thread takes the list and tells
 * it on the notify port (me_depth.c). Only who and which asset: the values
 * are for asset.query.
 */

# ifndef _ME_CHANGE_H_
# define _ME_CHANGE_H_

# include <stddef.h>
# include <stdint.h>

typedef struct balance_change {
    uint32_t    user_id;
    uint32_t    asset_id;
} balance_change;

/* the round that is under way: 0, as a new balance has it, while nobody wants
 * to know. A balance that was noted in this round is not noted again */
extern uint32_t change_round;

void change_note(uint32_t user_id, uint32_t asset_id);

/* any thread that changes a balance, with the lock of the user: noted holds
 * the round in which the balance was noted last, and is kept with it */
static inline void change_balance(uint32_t *noted, uint32_t user_id, uint32_t asset_id)
{
    uint32_t round = __atomic_load_n(&change_round, __ATOMIC_RELAXED);
    if (*noted == round)
        return;
    *noted = round;
    change_note(user_id, asset_id);
}

/* one thread: begin a round, the first or the next. fn gets what was noted in
 * the one before, in one or more parts; a balance may be there twice */
void change_take(void (*fn)(const balance_change *changes, size_t count));

# endif
