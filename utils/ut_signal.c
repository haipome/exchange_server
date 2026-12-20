/*
 * Signals of the process, see ut_signal.h.
 */

# include <signal.h>
# include <string.h>
# include <time.h>
# include <unistd.h>

# include "ut_signal.h"

/* how long a thread that crashes after another waits for that one to write
 * and end the process, before it ends it itself */
# define CRASH_WAIT_SECONDS 5

static nw_log *crash_log;
static void (*crash_fn)(int signum);
static int crashed;

static const struct {
    int         signum;
    const char *name;
} crash_signals[] = {
    { SIGSEGV, "SIGSEGV" },
    { SIGBUS,  "SIGBUS"  },
    { SIGFPE,  "SIGFPE"  },
    { SIGILL,  "SIGILL"  },
    { SIGABRT, "SIGABRT" },
};

# define CRASH_SIGNALS (sizeof(crash_signals) / sizeof(crash_signals[0]))

/* "crash: SIGSEGV (11)\n" with write alone */
static void say(int signum)
{
    char line[64];
    size_t n = 0;
    const char *name = "signal";
    for (size_t i = 0; i < CRASH_SIGNALS; i++)
        if (crash_signals[i].signum == signum)
            name = crash_signals[i].name;
    static const char head[] = "crash: ";
    memcpy(line, head, sizeof(head) - 1);
    n += sizeof(head) - 1;
    size_t len = strlen(name);
    memcpy(line + n, name, len);
    n += len;
    line[n++] = ' ';
    line[n++] = '(';
    char digits[12];
    int d = 0;
    unsigned v = (unsigned)signum;
    do {
        digits[d++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (d)
        line[n++] = digits[--d];
    line[n++] = ')';
    line[n++] = '\n';
    ssize_t r = write(STDERR_FILENO, line, n);
    (void)r;
}

/* the process ends by signum, as it would have without the handler: its
 * default action back, raised again. It is blocked while its handler runs,
 * so it comes when the handler returns, before a fault could come again */
static void end_by(int signum)
{
    signal(signum, SIG_DFL);
    raise(signum);
}

/* not SA_RESETHAND: that gives the default action back to the whole
 * process at once, and a second thread that crashed meanwhile would end it
 * at once, before the first has written. The handler that crashes itself
 * does not come back here: the signal is blocked while it runs, and the
 * kernel ends the process for a fault that is blocked. All of them are
 * blocked while it runs (sa_mask), so another fault in it ends the process
 * at once too, rather than wait here as if another thread had crashed */
static void on_crash_signal(int signum)
{
    if (__atomic_exchange_n(&crashed, 1, __ATOMIC_SEQ_CST) != 0) {
        /* another thread crashed first: it writes, then ends the process */
        struct timespec left = { CRASH_WAIT_SECONDS, 0 };
        while (nanosleep(&left, &left) < 0)
            ;
        end_by(signum);
        return;
    }
    if (crash_fn)
        crash_fn(signum);
    nw_log_flush_all_signal();
    say(signum);
    nw_log_backtrace_signal(crash_log);
    end_by(signum);
}

int signal_crash_init(nw_log *log, void (*on_crash)(int signum))
{
    crash_log = log;
    crash_fn = on_crash;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_crash_signal;
    sa.sa_flags = 0;
    sigemptyset(&sa.sa_mask);
    for (size_t i = 0; i < CRASH_SIGNALS; i++)
        sigaddset(&sa.sa_mask, crash_signals[i].signum);
    for (size_t i = 0; i < CRASH_SIGNALS; i++) {
        if (sigaction(crash_signals[i].signum, &sa, NULL) < 0)
            return -1;
    }
    return 0;
}

void signal_ignore_pipe(void)
{
    signal(SIGPIPE, SIG_IGN);
}
