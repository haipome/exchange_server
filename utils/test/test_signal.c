/*
 * Test of ut_signal: a crash, on the main thread and on the thread of an
 * nw_exe, in a child process each. The child logs a line that stays in the
 * buffer, then crashes; it must end by the same signal, the line must be in
 * the log file, and the stack after it.
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <signal.h>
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
    crash(*(int *)data);
}

static void on_crash(int signum)
{
    static const char line[] = "on_crash called\n";
    ssize_t r = write(STDERR_FILENO, line, sizeof(line) - 1);
    (void)r;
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
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_task;
    nw_exe *exe = nw_exe_create(&cfg, &type, NULL);
    if (exe == NULL)
        _exit(103);
    nw_exe_add(exe, &how, sizeof(how));
    sleep(5);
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

static void run(int how, int on_exe, const char *name)
{
    char base[600];
    snprintf(base, sizeof(base), "%s/%s", dir, name);
    pid_t pid = fork();
    if (pid == 0)
        child(how, on_exe, base);
    int status;
    waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == how, "%s: ended by %d (status %x), %d expected",
            name, WIFSIGNALED(status) ? WTERMSIG(status) : -1, status, how);
    const char *text = read_log(name);
    CHECK(strstr(text, "the line before the crash") != NULL, "%s: the line in the buffer is not in the log", name);
    CHECK(strstr(text, "crash backtrace") != NULL, "%s: no stack in the log", name);
    printf("  %-14s ended by signal %d, log %zu bytes\n", name, WTERMSIG(status), strlen(text));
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
    if (fails == 0) {
        char cmd[300];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        if (system(cmd) != 0)
            fprintf(stderr, "%s is left\n", dir);
    }
    printf(fails ? "%d failures (%s)\n" : "signal tests ok\n", fails, dir);
    return fails != 0;
}
