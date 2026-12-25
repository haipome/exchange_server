/*
 * Which balances have changed lately, see me_change.h.
 *
 * Each thread that changes balances has a list of its own, behind a lock that
 * only the taker ever wants too, once in an interval.
 *
 * A round begins before the lists are taken. A thread that still sees the
 * round before does not note a balance again that it has noted in it, and that
 * is right: the change is made under the lock of the user, and who is told of
 * the balance reads it later, under the same lock.
 *
 * The threads, and the part of this file each one runs:
 *
 *   the writers    note the changes
 *   the depth one  takes them
 */

# include <pthread.h>
# include <stdlib.h>
# include <string.h>

# include "me_change.h"
# include "nw_log.h"

typedef struct change_list {
    pthread_spinlock_t  lock;
    balance_change     *changes;
    size_t              count;
    size_t              room;
    struct change_list *next;       /* set before the list is in the chain, then only read */
} change_list;

/* begun by the taker, read by the writers: atomic */
uint32_t change_round;

/* all the lists: a new one is put in front, none is ever taken out: atomic */
static change_list *lists;

static __thread change_list *own_list;

/*
 * The writers.
 */

static change_list *make_list(void)
{
    change_list *list = calloc(1, sizeof(change_list));
    if (list == NULL)
        return NULL;
    pthread_spin_init(&list->lock, PTHREAD_PROCESS_PRIVATE);
    list->next = __atomic_load_n(&lists, __ATOMIC_ACQUIRE);
    while (!__atomic_compare_exchange_n(&lists, &list->next, list, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        ;
    return list;
}

static int grow(change_list *list)
{
    size_t room = list->room * 2;
    if (room == 0)
        room = 1024;
    balance_change *changes = realloc(list->changes, room * sizeof(balance_change));
    if (changes == NULL)
        return -1;
    list->changes = changes;
    list->room = room;
    return 0;
}

void change_note(uint32_t user_id, uint32_t asset_id)
{
    if (own_list == NULL)
        own_list = make_list();
    if (own_list == NULL) {
        log_error("out of memory: a changed balance is not told of");
        return;
    }
    pthread_spin_lock(&own_list->lock);
    if (own_list->count == own_list->room && grow(own_list) < 0) {
        pthread_spin_unlock(&own_list->lock);
        log_error("out of memory: a changed balance is not told of");
        return;
    }
    own_list->changes[own_list->count].user_id = user_id;
    own_list->changes[own_list->count].asset_id = asset_id;
    own_list->count++;
    pthread_spin_unlock(&own_list->lock);
}

/*
 * The depth thread.
 */

/* the changes of a list, for the spare one: what is held under the lock is
 * only the exchange of the two */
static void take_list(change_list *list, change_list *spare)
{
    pthread_spin_lock(&list->lock);
    balance_change *changes = list->changes;
    size_t count = list->count;
    size_t room = list->room;
    list->changes = spare->changes;
    list->room = spare->room;
    list->count = 0;
    pthread_spin_unlock(&list->lock);
    spare->changes = changes;
    spare->count = count;
    spare->room = room;
}

void change_take(void (*fn)(const balance_change *changes, size_t count))
{
    static change_list spare;
    uint32_t round = __atomic_load_n(&change_round, __ATOMIC_RELAXED) + 1;
    if (round == 0)
        round = 1;
    __atomic_store_n(&change_round, round, __ATOMIC_SEQ_CST);
    for (change_list *list = __atomic_load_n(&lists, __ATOMIC_ACQUIRE); list != NULL; list = list->next) {
        take_list(list, &spare);
        if (spare.count > 0)
            fn(spare.changes, spare.count);
    }
}
