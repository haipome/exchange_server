#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include "ut_misc.h"
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static int f(int x) { ERR_RET(x); return 7; }
static int g(int x) { ERR_RET_LN(x); return 0; }
int main(void)
{
    CHECK(f(-3) == -3 && f(1) == 7 && g(-1) < 0 && g(0) == 0);
    double ts = current_timestamp();
    CHECK(ts > 1.7e9 && current_millisecond() / 1000 - (uint64_t)ts <= 1 && current_microsecond() / 1000000 - (uint64_t)ts <= 1);
    setenv("TZ", "Asia/Hong_Kong", 1); tzset();
    CHECK(strcmp(strftimestamp(0), "1970-01-01 08:00:00") == 0);
    time_t t = 1765500000;                         /* 2025-12-12 00:40:00 UTC, 08:40 HKT */
    CHECK(get_utc_day_start(t) == 1765497600);
    CHECK(get_day_start(t) == 1765497600 - 8 * 3600);
    CHECK(get_utc_day_start(-1) == -86400);
    CHECK(sys_thread_id() == getpid());

    /* a line at once, then one a second with what came between */
    log_limit limit = { 0 };
    CHECK(log_limit_add(&limit, 100) == 1);
    CHECK(log_limit_add(&limit, 100.5) == 0 && log_limit_add(&limit, 100.9) == 0);
    CHECK(log_limit_add(&limit, 101) == 3 && log_limit_add(&limit, 101.5) == 0);
    CHECK(log_limit_add(&limit, 200) == 2);

    char dir[256];
    snprintf(dir, sizeof dir, "/tmp/claude-0/s/742967948780/scratchpad/misc_%d/a/b/c/", getpid());
    CHECK(create_dir(dir) == 0);
    CHECK(create_dir(dir) == 0);
    struct stat st; CHECK(stat(dir, &st) == 0 && S_ISDIR(st.st_mode));
    char file[300]; snprintf(file, sizeof file, "%sx", dir); FILE *fp = fopen(file, "w"); fclose(fp);
    CHECK(create_dir(file) == -1 && errno == ENOTDIR);
    CHECK(create_dir("") == -1);

    char b[8];
    CHECK(strcmp(sstrncpy(b, "abcdefghij", sizeof b), "abcdefg") == 0);
    CHECK(strcmp(sstrncpy(b, "ab", sizeof b), "ab") == 0);
    char s[] = "BtcUsdt"; strtolower(s); CHECK(strcmp(s, "btcusdt") == 0); strtoupper(s); CHECK(strcmp(s, "BTCUSDT") == 0);

    unsigned char bin[4] = { 0x00, 0xab, 0x7f, 0xff }, back[4];
    char hex[9];
    CHECK(bin2hex(bin, 4, hex, sizeof hex) == 8 && strcmp(hex, "00ab7fff") == 0);
    CHECK(bin2hex(bin, 4, hex, 8) == -1);
    CHECK(hex2bin("00AB7fFF", 8, back, 4) == 4 && memcmp(bin, back, 4) == 0);
    CHECK(hex2bin("0g", 2, back, 4) == -1 && hex2bin("abc", 3, back, 4) == -1 && hex2bin("0011223344", 10, back, 4) == -1);
    char *dump = hexdump("hello, world. 0123456789", 24);
    CHECK(dump && strncmp(dump, "00000000  68 65 6c 6c 6f", 24) == 0 && strstr(dump, "|") == NULL && strstr(dump, "00000010  ") != NULL);
    printf("%s", dump); free(dump);
    dump = hexdump("", 0); CHECK(dump && dump[0] == 0); free(dump);

    unsigned char r[64] = { 0 }, z[64] = { 0 };
    CHECK(urandom(r, sizeof r) == 0 && memcmp(r, z, sizeof r) != 0);
    printf(fails ? "%d failures\n" : "misc tests ok\n", fails);
    return fails != 0;
}
