/*
 * Signals of the process, see ut_signal.h.
 */

# include <signal.h>
# include <string.h>
# include <unistd.h>

# include "ut_signal.h"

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

static void on_crash_signal(int signum)
{
    /* a second thread that crashes meanwhile, or the handler that crashes
     * itself: only the first one writes */
    if (__atomic_exchange_n(&crashed, 1, __ATOMIC_SEQ_CST) == 0) {
        if (crash_fn)
            crash_fn(signum);
        nw_log_flush_all_signal();
        say(signum);
        nw_log_backtrace_signal(crash_log);
    }
    /* SA_RESETHAND has given the signal its default action back: raised
     * again, it ends the process once the handler returns */
    signal(signum, SIG_DFL);
    raise(signum);
}

int signal_crash_init(nw_log *log, void (*on_crash)(int signum))
{
    crash_log = log;
    crash_fn = on_crash;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_crash_signal;
    sa.sa_flags = SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    for (size_t i = 0; i < CRASH_SIGNALS; i++)
        if (sigaction(crash_signals[i].signum, &sa, NULL) < 0)
            return -1;
    return 0;
}

void signal_ignore_pipe(void)
{
    signal(SIGPIPE, SIG_IGN);
}
