/*
 * Small functions that servers keep needing: time, process, files,
 * strings. New general purpose helpers go here.
 */

# ifndef _UT_MISC_H_
# define _UT_MISC_H_

# include <stddef.h>
# include <stdint.h>
# include <stdbool.h>
# include <time.h>
# include <sys/types.h>

/*
 * Error handling, for functions that return < 0 on failure.
 */

/* return the value of x if it is < 0 */
# undef ERR_RET
# define ERR_RET(x) do {                \
    int __ret = (x);                    \
    if (__ret < 0)                      \
        return __ret;                   \
} while (0)

/* return -__LINE__ if x is < 0: the line tells which step failed */
# undef ERR_RET_LN
# define ERR_RET_LN(x) do {             \
    if ((x) < 0)                        \
        return -__LINE__;               \
} while (0)

# undef ERR_GOTO
# define ERR_GOTO(x, label) do {        \
    if ((x) < 0)                        \
        goto label;                     \
} while (0)

/*
 * Time.
 */

/* wall clock: seconds since the epoch with a fraction, milliseconds,
 * microseconds. They jump when the clock is set: to measure how long
 * something takes, use a monotonic clock (nw_loop_monotonic) */
double   current_timestamp(void);
uint64_t current_millisecond(void);
uint64_t current_microsecond(void);

/* "2026-12-12 10:52:03" in local time, in a buffer of the calling thread
 * that the next call overwrites */
const char *strftimestamp(time_t t);

/* the start of the day of t, in local time and in UTC */
time_t get_day_start(time_t t);
time_t get_utc_day_start(time_t t);

/*
 * Threads. Restarting, a single instance and the limits of core files and
 * open files are left to systemd (Restart=, LimitCORE=, LimitNOFILE=).
 */

/* the id of the calling thread as the kernel knows it (top -H, gdb) */
pid_t sys_thread_id(void);

/*
 * The log.
 */

/* for a line that each of many requests would write, when a service is
 * overloaded or away: one a second, with how many there were */
typedef struct log_limit {
    double   last;                  /* when a line was written last, 0 for never */
    uint32_t count;                 /* since then */
} log_limit;

/* one more. now: nw_loop_monotonic(). Returns the count for the line if one is
 * due, else 0 */
uint32_t log_limit_add(log_limit *limit, double now);

/*
 * Files.
 */

/* create a directory and its parents, as mkdir -p. An existing directory
 * is fine. Returns 0, or -1 (errno set) */
int create_dir(const char *path);

/*
 * Strings and bytes.
 */

/* copy at most n - 1 bytes and always end with a NUL (unless n is 0) */
char *sstrncpy(char *dest, const char *src, size_t n);

void strtolower(char *s);
void strtoupper(char *s);

/* bytes to lowercase hex. out needs 2 * len + 1 bytes; returns the length
 * written (2 * len), or -1 if out is too small */
int bin2hex(const void *data, size_t len, char *out, size_t out_size);
/* hex to bytes, upper or lower case. returns the number of bytes, or -1 if
 * the text is not hex, has an odd length, or does not fit */
int hex2bin(const char *hex, size_t hex_len, void *out, size_t out_size);
/* offsets, hex and ASCII, 16 bytes a line, for logs. A string from malloc
 * the caller frees, NULL if memory runs out */
char *hexdump(const void *data, size_t len);

/* fill buf with random bytes from the kernel. Returns 0, or -1 */
int urandom(void *buf, size_t size);

# endif
