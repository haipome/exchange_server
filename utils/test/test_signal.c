/*
 * Test of ut_signal: a crash, on the main thread and on the thread of an
 * nw_exe, in a child process each. The child logs a line that stays in the
 * buffer, then crashes; it must end by the same signal, the line must be in
 * the log file, and the stack after it.
 *
 * Two threads that crash: the first, in its handler (on_crash), wakes the
 * second, which aborts, and waits a little meanwhile. The second must wait
 * for the first: the process ends by the signal of the first, with its
 * stack written. And if the first is stuck in its handler, the second ends
 * the process all the same, by its own signal, after CRASH_WAIT_SECONDS.
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <signal.h>
# include <time.h>
# include <unistd.h>
# include <dirent.h>
# include <sys/wait.h>
# include <sys/stat.h>
# include <sys/resource.h>

# include "ut_signal.h"
# include "nw_log.h"
# include "nw_exe.h"

static int fails;
# define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL: " __VA_ARGS__); fprintf(stderr, "\n"); fails++; } } while (0)

static char dir[256];
static volatile int *nowhere;

/* two threads that crash: what the second waits on, and how long the first
 * stays in its handler after it woke the second (-1: for ever) */
# define WAIT_THEN_ABORT    0
static int wake_fds[2] = { -1, -1 };
static int stall_ms;

static void crash(int how)
{
    switch (how) {
    case SIGSEGV:
        *nowhere = 1;
        break;
    case SIGFPE: {
        /* both volatile: 1 / x is made a comparison by the compiler, with
         * no division to fault */
        volatile int a = 7, zero = 0;
        volatile int x = a / zero;
        (void)x;
        break;
    }
    case SIGABRT:
        abort();
    default:
        break;
    }
}

static void on_task(nw_exe *exe, void *data, size_t size)
{
    int how = *(int *)data;
    if (how == WAIT_THEN_ABORT) {
        char c;
        ssize_t r = read(wake_fds[0], &c, 1);
        (void)r;
        abort();
    }
    crash(how);
}

/* in the handler of the first crash: write, then, with two threads, wake
 * the second and give it time to crash too */
static void on_crash(int signum)
{
    static const char line[] = "on_crash called\n";
    ssize_t r = write(STDERR_FILENO, line, sizeof(line) - 1);
    (void)r;
    if (wake_fds[1] < 0)
        return;
    r = write(wake_fds[1], "x", 1);
    (void)r;
    if (stall_ms < 0) {
        for (;;)
            pause();
    }
    struct timespec left = { stall_ms / 1000, (stall_ms % 1000) * 1000000L };
    while (nanosleep(&left, &left) < 0)
        ;
}

static nw_exe *make_exe(void)
{
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_task;
    return nw_exe_create(&cfg, &type, NULL);
}

/* in a child: a log, the handlers, a line in the buffer, then the crash */
static void child(int how, int on_exe, const char *base)
{
    nw_log_cfg log_cfg;
    memset(&log_cfg, 0, sizeof(log_cfg));
    log_cfg.path = base;
    log_cfg.rotate = NW_LOG_ROTATE_BY_DAY;
    log_cfg.keep = 1;
    nw_log *log = nw_log_create(&log_cfg);
    if (log == NULL)
        _exit(100);
    nw_log_default = log;
    if (signal_crash_init(log, on_crash) < 0)
        _exit(101);
    log_error("the line before the crash");
    if (!on_exe) {
        crash(how);
        _exit(102);
    }
    if (wake_fds[0] >= 0) {
        /* the second first: it waits to be woken */
        nw_exe *second = make_exe();
        if (second == NULL)
            _exit(103);
        int wait_then_abort = WAIT_THEN_ABORT;
        nw_exe_add(second, &wait_then_abort, sizeof(wait_then_abort));
    }
    nw_exe *exe = make_exe();
    if (exe == NULL)
        _exit(103);
    nw_exe_add(exe, &how, sizeof(how));
    sleep(20);
    _exit(104);
}

static char *read_log(const char *prefix)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    static char buf[1 << 16];
    buf[0] = '\0';
    while (d && (e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, prefix, strlen(prefix)) != 0)
            continue;
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        FILE *f = fopen(path, "r");
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = '\0';
        fclose(f);
    }
    if (d)
        closedir(d);
    return buf;
}

/* the end and the log of a child: ended by signal end, and the stack in
 * the log or not */
static void run_ends(int how, int on_exe, const char *name, int end, int stack)
{
    char base[600];
    snprintf(base, sizeof(base), "%s/%s", dir, name);
    pid_t pid = fork();
    if (pid == 0)
        child(how, on_exe, base);
    int status;
    waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == end, "%s: ended by %d (status %x), %d expected",
            name, WIFSIGNALED(status) ? WTERMSIG(status) : -1, status, end);
    const char *text = read_log(name);
    CHECK(strstr(text, "the line before the crash") != NULL, "%s: the line in the buffer is not in the log", name);
    if (stack)
        CHECK(strstr(text, "crash backtrace") != NULL, "%s: no stack in the log", name);
    printf("  %-14s ended by signal %d, log %zu bytes\n", name, WTERMSIG(status), strlen(text));
}

static void run(int how, int on_exe, const char *name)
{
    run_ends(how, on_exe, name, how, 1);
}

/* a second thread crashes while the first is in its handler */
static void run_two(const char *name, int stall)
{
    if (pipe(wake_fds) < 0) {
        CHECK(0, "%s: no pipe", name);
        return;
    }
    stall_ms = stall;
    time_t start = time(NULL);
    if (stall >= 0) {
        /* the first writes and ends it, by its signal, with its stack */
        run_ends(SIGSEGV, 1, name, SIGSEGV, 1);
    } else {
        /* the first is stuck: the second ends it, by its own, in time */
        run_ends(SIGSEGV, 1, name, SIGABRT, 0);
        long took = (long)(time(NULL) - start);
        CHECK(took >= 4 && took <= 8, "%s: ended after %ld s, about 5 expected", name, took);
    }
    close(wake_fds[0]);
    close(wake_fds[1]);
    wake_fds[0] = wake_fds[1] = -1;
}

int main(void)
{
    snprintf(dir, sizeof(dir), "/tmp/test_signal_%d", getpid());
    mkdir(dir, 0755);
    /* no core files from the crashes of the test */
    struct rlimit no_core = { 0, 0 };
    setrlimit(RLIMIT_CORE, &no_core);
    run(SIGSEGV, 0, "main_segv");
    run(SIGFPE, 0, "main_fpe");
    run(SIGSEGV, 1, "exe_segv");
    run(SIGABRT, 1, "exe_abort");
    run_two("two_crash", 300);
    run_two("two_stuck", -1);
    if (fails == 0) {
        char cmd[300];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        if (system(cmd) != 0)
            fprintf(stderr, "%s is left\n", dir);
    }
    printf(fails ? "%d failures (%s)\n" : "signal tests ok\n", fails, dir);
    return fails != 0;
}
