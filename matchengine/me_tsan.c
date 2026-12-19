/*
 * The threads and locks of librdkafka under ThreadSanitizer: a TSan build
 * only (make TSAN=1 defines ME_TSAN_THRD); other builds compile nothing
 * here.
 *
 * librdkafka uses the C11 threads of glibc: thrd_create, mtx_lock,
 * cnd_wait ... glibc's go straight to its own pthread functions, past those
 * TSan intercepts (gcc's libtsan has none for C11 threads). TSan then
 * knows nothing of these threads, which die at their first malloc, nor of
 * these locks, so that it takes what they guard for races. The functions
 * here, in the executable, come before glibc's for librdkafka too, and call
 * the pthread functions, which TSan sees. glibc keeps a C11 object as the
 * pthread one of the same memory (a mtx_t is a pthread_mutex_t, a cnd_t a
 * pthread_cond_t, a once_flag a pthread_once_t, a thrd_t a pthread_t), so
 * these do as glibc's do, and the C11 functions not here (thrd_current,
 * thrd_detach ...) still work on them.
 */

# ifdef ME_TSAN_THRD

# include <errno.h>
# include <pthread.h>
# include <stdint.h>
# include <stdlib.h>
# include <threads.h>

_Static_assert(sizeof(mtx_t) == sizeof(pthread_mutex_t), "mtx_t is a pthread_mutex_t");
_Static_assert(sizeof(cnd_t) == sizeof(pthread_cond_t), "cnd_t is a pthread_cond_t");
_Static_assert(sizeof(once_flag) == sizeof(pthread_once_t), "once_flag is a pthread_once_t");
_Static_assert(sizeof(thrd_t) == sizeof(pthread_t), "thrd_t is a pthread_t");

typedef struct thrd_start {
    thrd_start_t func;
    void *arg;
} thrd_start;

/* the result of a pthread function as C11 gives it, as glibc does */
static int c11_result(int err)
{
    switch (err) {
    case 0:
        return thrd_success;
    case ENOMEM:
        return thrd_nomem;
    case ETIMEDOUT:
        return thrd_timedout;
    case EBUSY:
        return thrd_busy;
    default:
        return thrd_error;
    }
}

/* threads */

static void *thrd_run(void *privdata)
{
    thrd_start start = *(thrd_start *)privdata;
    free(privdata);
    int result = start.func(start.arg);
    return (void *)(intptr_t)result;
}

int thrd_create(thrd_t *thread, thrd_start_t func, void *arg)
{
    thrd_start *start = malloc(sizeof(thrd_start));
    if (start == NULL)
        return thrd_nomem;
    start->func = func;
    start->arg = arg;
    int err = pthread_create((pthread_t *)thread, NULL, thrd_run, start);
    if (err != 0)
        free(start);
    return c11_result(err);
}

int thrd_join(thrd_t thread, int *result)
{
    void *value;
    int err = pthread_join((pthread_t)thread, &value);
    if (err == 0 && result != NULL)
        *result = (int)(intptr_t)value;
    return c11_result(err);
}

void call_once(once_flag *flag, void (*func)(void))
{
    pthread_once((pthread_once_t *)flag, func);
}

/* mutexes */

int mtx_init(mtx_t *mutex, int type)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    switch (type) {
    case mtx_plain:
    case mtx_timed:
        break;
    case mtx_plain | mtx_recursive:
    case mtx_timed | mtx_recursive:
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        break;
    default:
        pthread_mutexattr_destroy(&attr);
        return thrd_error;
    }
    int err = pthread_mutex_init((pthread_mutex_t *)mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    return c11_result(err);
}

int mtx_lock(mtx_t *mutex)
{
    return c11_result(pthread_mutex_lock((pthread_mutex_t *)mutex));
}

int mtx_trylock(mtx_t *mutex)
{
    return c11_result(pthread_mutex_trylock((pthread_mutex_t *)mutex));
}

int mtx_unlock(mtx_t *mutex)
{
    return c11_result(pthread_mutex_unlock((pthread_mutex_t *)mutex));
}

void mtx_destroy(mtx_t *mutex)
{
    pthread_mutex_destroy((pthread_mutex_t *)mutex);
}

/* condition variables */

int cnd_init(cnd_t *cond)
{
    return c11_result(pthread_cond_init((pthread_cond_t *)cond, NULL));
}

int cnd_signal(cnd_t *cond)
{
    return c11_result(pthread_cond_signal((pthread_cond_t *)cond));
}

int cnd_broadcast(cnd_t *cond)
{
    return c11_result(pthread_cond_broadcast((pthread_cond_t *)cond));
}

int cnd_wait(cnd_t *cond, mtx_t *mutex)
{
    return c11_result(pthread_cond_wait((pthread_cond_t *)cond, (pthread_mutex_t *)mutex));
}

/* until a time of CLOCK_REALTIME, as C11 has it */
int cnd_timedwait(cnd_t *cond, mtx_t *mutex, const struct timespec *until)
{
    return c11_result(pthread_cond_timedwait((pthread_cond_t *)cond, (pthread_mutex_t *)mutex, until));
}

void cnd_destroy(cnd_t *cond)
{
    pthread_cond_destroy((pthread_cond_t *)cond);
}

# endif
