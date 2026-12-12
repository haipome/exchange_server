/*
 * Read write lock for locks held a few microseconds: a thread that finds
 * it taken spins a while, looking without writing, and only then sleeps on
 * a futex. pthread_rwlock sleeps at once, and the sleep and the wake cost
 * more than the wait.
 *
 * Writers come first: once a writer waits, new readers wait too, and an
 * unlock wakes a sleeping writer before the readers. Readers can starve
 * while writers keep coming, which suits locks that writers hold most of
 * the time and readers seldom want.
 *
 * Not recursive: a thread that holds the lock must not take it again.
 */

# ifndef _UT_RWLOCK_H_
# define _UT_RWLOCK_H_

# include <stdint.h>
# include <stdbool.h>

/* the fields are private */
typedef struct rwlock_t {
    uint32_t state;         /* RWLOCK_WRITER, or the count of readers */
    uint32_t writers;       /* writers waiting or holding: readers keep out */
    uint32_t wseq, rseq;    /* futex words of the sleeping writers, readers */
    uint32_t wsleep, rsleep;/* how many sleep there */
} rwlock_t;

# define RWLOCK_INITIALIZER { 0, 0, 0, 0, 0, 0 }

void rwlock_init(rwlock_t *lock);

void rwlock_rdlock(rwlock_t *lock);
void rwlock_wrlock(rwlock_t *lock);
bool rwlock_tryrdlock(rwlock_t *lock);
bool rwlock_trywrlock(rwlock_t *lock);

/* after either lock */
void rwlock_unlock(rwlock_t *lock);

/* how long a thread spins before it sleeps, for every lock: 20 us at
 * first, 0 to sleep at once */
void rwlock_set_spin(uint32_t ns);

/* the times a lock was not free at once, and of them the times the thread
 * slept, since the start: for the status */
void rwlock_stats(uint64_t *waits, uint64_t *sleeps);

# endif
