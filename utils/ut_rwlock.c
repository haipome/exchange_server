/*
 * Read write lock: spin, then a futex. See ut_rwlock.h.
 *
 * state is the lock itself: 0 free, RWLOCK_WRITER held by a writer, else
 * the count of the readers in. It is taken only by compare and swap, which
 * is what decides who gets the lock; it is let go by a store (a writer) or
 * a decrement (a reader).
 *
 * A thread that goes to sleep reads the futex word, counts itself among
 * the sleepers, looks at the lock once more and sleeps only if it is still
 * not free, and only while the futex word is the one it read. An unlock
 * lets the lock go, then looks at the count of sleepers and, if there are
 * any, changes their futex word and wakes them. All of these are
 * sequentially consistent: either the unlock sees the sleeper counted, or
 * the sleeper sees the lock free; no wake is lost.
 */

# define _GNU_SOURCE

# include <time.h>
# include <limits.h>
# include <unistd.h>
# include <linux/futex.h>
# include <sys/syscall.h>

# include "ut_rwlock.h"

# define RWLOCK_WRITER  0x80000000u

static uint32_t spin_ns = 20000;
static uint64_t stat_waits, stat_sleeps;

# define LOAD(p)        __atomic_load_n(p, __ATOMIC_SEQ_CST)
# define STORE(p, v)    __atomic_store_n(p, v, __ATOMIC_SEQ_CST)
# define ADD(p, v)      __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST)
# define SUB(p, v)      __atomic_sub_fetch(p, v, __ATOMIC_SEQ_CST)
# define CAS(p, old, v) __atomic_compare_exchange_n(p, &(old), v, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)

static inline void cpu_relax(void)
{
# if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
# elif defined(__aarch64__)
    __asm__ __volatile__("yield");
# endif
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void futex_wait(uint32_t *word, uint32_t val)
{
    syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, val, NULL, NULL, 0);
}

static void futex_wake(uint32_t *word, int n)
{
    syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0);
}

void rwlock_init(rwlock_t *lock)
{
    *lock = (rwlock_t)RWLOCK_INITIALIZER;
}

void rwlock_set_spin(uint32_t ns)
{
    __atomic_store_n(&spin_ns, ns, __ATOMIC_RELAXED);
}

void rwlock_stats(uint64_t *waits, uint64_t *sleeps)
{
    *waits = __atomic_load_n(&stat_waits, __ATOMIC_RELAXED);
    *sleeps = __atomic_load_n(&stat_sleeps, __ATOMIC_RELAXED);
}

/*
 * Spinning: true while there is time left. The clock is read once in 16
 * turns; the first call starts it.
 */

typedef struct spinner {
    uint64_t end;
    uint32_t turns;
} spinner;

static bool spin(spinner *s)
{
    if (s->turns++ == 0) {
        uint32_t ns = __atomic_load_n(&spin_ns, __ATOMIC_RELAXED);
        if (ns == 0)
            return false;
        s->end = now_ns() + ns;
    } else if ((s->turns & 15) == 0 && now_ns() >= s->end) {
        return false;
    }
    cpu_relax();
    return true;
}

/*
 * Readers.
 */

static inline bool read_open(rwlock_t *lock, uint32_t s)
{
    return (s & RWLOCK_WRITER) == 0 && LOAD(&lock->writers) == 0;
}

bool rwlock_tryrdlock(rwlock_t *lock)
{
    uint32_t s = LOAD(&lock->state);
    while (read_open(lock, s))
        if (CAS(&lock->state, s, s + 1))
            return true;
    return false;
}

void rwlock_rdlock(rwlock_t *lock)
{
    if (rwlock_tryrdlock(lock))
        return;
    __atomic_add_fetch(&stat_waits, 1, __ATOMIC_RELAXED);
    spinner sp = { 0, 0 };
    for (;;) {
        uint32_t s = LOAD(&lock->state);
        if (read_open(lock, s)) {
            if (CAS(&lock->state, s, s + 1))
                return;
            continue;
        }
        if (spin(&sp))
            continue;

        uint32_t seq = LOAD(&lock->rseq);
        ADD(&lock->rsleep, 1);
        if (!read_open(lock, LOAD(&lock->state))) {
            __atomic_add_fetch(&stat_sleeps, 1, __ATOMIC_RELAXED);
            futex_wait(&lock->rseq, seq);
        }
        SUB(&lock->rsleep, 1);
        sp = (spinner){ 0, 0 };
    }
}

/*
 * Writers.
 */

/* a writer is counted among the writers while it holds the lock too: the
 * unlock takes it off */
bool rwlock_trywrlock(rwlock_t *lock)
{
    uint32_t s = 0;
    if (!CAS(&lock->state, s, RWLOCK_WRITER))
        return false;
    ADD(&lock->writers, 1);
    return true;
}

void rwlock_wrlock(rwlock_t *lock)
{
    if (rwlock_trywrlock(lock))
        return;
    __atomic_add_fetch(&stat_waits, 1, __ATOMIC_RELAXED);
    ADD(&lock->writers, 1);
    spinner sp = { 0, 0 };
    for (;;) {
        uint32_t s = LOAD(&lock->state);
        if (s == 0) {
            if (CAS(&lock->state, s, RWLOCK_WRITER))
                return;
            continue;
        }
        if (spin(&sp))
            continue;

        uint32_t seq = LOAD(&lock->wseq);
        ADD(&lock->wsleep, 1);
        if (LOAD(&lock->state) != 0) {
            __atomic_add_fetch(&stat_sleeps, 1, __ATOMIC_RELAXED);
            futex_wait(&lock->wseq, seq);
        }
        SUB(&lock->wsleep, 1);
        sp = (spinner){ 0, 0 };
    }
}

/*
 * Unlock. A writer is the only holder while the state is RWLOCK_WRITER,
 * so the state tells which kind of unlock this is.
 */

static void wake_writer(rwlock_t *lock)
{
    ADD(&lock->wseq, 1);
    futex_wake(&lock->wseq, 1);
}

void rwlock_unlock(rwlock_t *lock)
{
    if (LOAD(&lock->state) == RWLOCK_WRITER) {
        SUB(&lock->writers, 1);
        STORE(&lock->state, 0);
        if (LOAD(&lock->wsleep)) {
            wake_writer(lock);
        } else if (LOAD(&lock->rsleep)) {
            ADD(&lock->rseq, 1);
            futex_wake(&lock->rseq, INT_MAX);
        }
        return;
    }
    /* readers wait for writers only: the last reader out wakes one */
    if (SUB(&lock->state, 1) == 0 && LOAD(&lock->wsleep))
        wake_writer(lock);
}
