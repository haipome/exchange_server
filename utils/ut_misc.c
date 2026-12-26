/*
 * Small functions that servers keep needing, see ut_misc.h.
 */

# define _GNU_SOURCE
# include <errno.h>
# include <limits.h>
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <ctype.h>
# include <unistd.h>
# include <sys/stat.h>
# include <sys/time.h>
# include <sys/syscall.h>
# include <sys/random.h>

# include "ut_misc.h"

double current_timestamp(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

uint64_t current_millisecond(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

uint64_t current_microsecond(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

const char *strftimestamp(time_t t)
{
    static __thread char str[32];
    struct tm tm;
    if (localtime_r(&t, &tm) == NULL)
        return "";
    strftime(str, sizeof(str), "%Y-%m-%d %H:%M:%S", &tm);
    return str;
}

time_t get_day_start(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;           /* let mktime tell, for days that change it */
    return mktime(&tm);
}

time_t get_utc_day_start(time_t t)
{
    return t - (((t % 86400) + 86400) % 86400);
}

pid_t sys_thread_id(void)
{
    return (pid_t)syscall(SYS_gettid);
}

uint32_t log_limit_add(log_limit *limit, double now)
{
    limit->count++;
    if (limit->last != 0 && now - limit->last < 1)
        return 0;
    uint32_t count = limit->count;
    limit->last = now;
    limit->count = 0;
    return count;
}

int create_dir(const char *path)
{
    char buf[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(buf)) {
        errno = len ? ENAMETOOLONG : ENOENT;
        return -1;
    }
    memcpy(buf, path, len + 1);

    /* each parent in turn, then the directory itself */
    for (char *p = buf + 1; ; p++) {
        if (*p == '/' || *p == '\0') {
            char c = *p;
            *p = '\0';
            if (mkdir(buf, 0755) != 0 && errno != EEXIST)
                return -1;
            *p = c;
            if (c == '\0')
                break;
        }
    }
    /* what exists has to be a directory */
    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    return 0;
}

char *sstrncpy(char *dest, const char *src, size_t n)
{
    if (n == 0)
        return dest;
    size_t len = strnlen(src, n - 1);
    memcpy(dest, src, len);
    dest[len] = '\0';
    return dest;
}

void strtolower(char *s)
{
    for (; *s; s++)
        *s = (char)tolower((unsigned char)*s);
}

void strtoupper(char *s)
{
    for (; *s; s++)
        *s = (char)toupper((unsigned char)*s);
}

static const char hex_digits[] = "0123456789abcdef";

int bin2hex(const void *data, size_t len, char *out, size_t out_size)
{
    if (len > (SIZE_MAX - 1) / 2 || out_size < len * 2 + 1)
        return -1;
    const unsigned char *p = data;
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex_digits[p[i] >> 4];
        out[i * 2 + 1] = hex_digits[p[i] & 0x0f];
    }
    out[len * 2] = '\0';
    return (int)(len * 2);
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

int hex2bin(const char *hex, size_t hex_len, void *out, size_t out_size)
{
    if (hex_len % 2 != 0 || hex_len / 2 > out_size)
        return -1;
    unsigned char *p = out;
    for (size_t i = 0; i < hex_len; i += 2) {
        int hi = hex_value(hex[i]), lo = hex_value(hex[i + 1]);
        if (hi < 0 || lo < 0)
            return -1;
        p[i / 2] = (unsigned char)(hi << 4 | lo);
    }
    return (int)(hex_len / 2);
}

char *hexdump(const void *data, size_t len)
{
    /* a line: "00000000  " offset, 16 x "xx ", " ", 16 chars, "\n": 76 */
    size_t lines = (len + 15) / 16;
    char *out = malloc(lines * 80 + 1);
    if (out == NULL)
        return NULL;
    const unsigned char *p = data;
    char *w = out;
    for (size_t off = 0; off < len; off += 16) {
        w += sprintf(w, "%08zx  ", off);
        for (size_t i = 0; i < 16; i++) {
            if (off + i < len) {
                *w++ = hex_digits[p[off + i] >> 4];
                *w++ = hex_digits[p[off + i] & 0x0f];
                *w++ = ' ';
            } else {
                memcpy(w, "   ", 3);
                w += 3;
            }
        }
        *w++ = ' ';
        for (size_t i = 0; i < 16 && off + i < len; i++) {
            unsigned char c = p[off + i];
            *w++ = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
        }
        *w++ = '\n';
    }
    *w = '\0';
    return out;
}

int urandom(void *buf, size_t size)
{
    unsigned char *p = buf;
    while (size > 0) {
        ssize_t n = getrandom(p, size, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        size -= (size_t)n;
    }
    return 0;
}
