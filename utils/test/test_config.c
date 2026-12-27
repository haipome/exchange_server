#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include "ut_config.h"
#include "ut_misc.h"
#if __has_include(<librdkafka/rdkafka.h>)
#include "as_kafka.h"
#define HAS_KAFKA
#endif
#if __has_include(<mysql.h>)
#include "as_mysql.h"
#define HAS_MYSQL
#endif
#if __has_include(<hiredis/hiredis.h>)
#include "as_redis.h"
#define HAS_REDIS
#endif
static int fails;
static FILE *out;       /* the stderr of the test: the one of the process takes what ut_config says */
#define CHECK(c) do { if (!(c)) { fprintf(out, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static char dir[64];
static int err_fd;
static off_t err_seen;

/* the last line ut_config said on stderr, without "config: " */
static const char *last_error(void)
{
    static char last[1024];
    char buf[8192];
    off_t end = lseek(err_fd, 0, SEEK_END);
    if (end > err_seen) {
        size_t n = (size_t)(end - err_seen) < sizeof(buf) - 1 ? (size_t)(end - err_seen) : sizeof(buf) - 1;
        ssize_t got = pread(err_fd, buf, n, err_seen);
        err_seen = end;
        buf[got > 0 ? got : 0] = '\0';
        char *nl = strrchr(buf, '\n');
        if (nl && nl[1] == '\0')
            *nl = '\0';
        char *line = strrchr(buf, '\n');
        line = line ? line + 1 : buf;
        if (strncmp(line, "config: ", 8) == 0)
            line += 8;
        snprintf(last, sizeof(last), "%.*s", (int)sizeof(last) - 1, line);
    }
    return last;
}
#ifdef HAS_KAFKA
static void free_config(const char *const *config)
{
    for (size_t i = 0; config && config[i]; i++)
        free((char *)config[i]);
    free((void *)config);
}
#endif
static json_val *parse(const char *text)
{
    char path[256];
    snprintf(path, sizeof path, "%s/cfg_%d.json", dir, getpid());
    FILE *fp = fopen(path, "w"); fputs(text, fp); fclose(fp);
    return cfg_load_file(path);
}
int main(void)
{
    snprintf(dir, sizeof dir, "/tmp/test_config_XXXXXX");
    if (mkdtemp(dir) == NULL)
        return 1;
    out = fdopen(dup(STDERR_FILENO), "w");
    setvbuf(out, NULL, _IONBF, 0);
    char errpath[128];
    snprintf(errpath, sizeof errpath, "%s/stderr", dir);
    err_fd = open(errpath, O_RDWR | O_CREAT | O_TRUNC, 0644);
    dup2(err_fd, STDERR_FILENO);
    char log_dir[128];      /* not there yet */
    snprintf(log_dir, sizeof log_dir, "%s/cfglog_%d", dir, getpid());
    char logpath[256];
    snprintf(logpath, sizeof logpath, "%s/me", log_dir);
    char text[2048];
    snprintf(text, sizeof text,
        "{\n"
        "  \"log\": { \"path\": \"%s\", \"levels\": \"fatal, error, info\", \"rotate\": \"HOUR\", \"keep\": 3 },\n"
        "  \"svr\": { \"bind\": [\"tcp@0.0.0.0:7316\", \"seqpacket@/tmp/me.sock\"], \"max_pkg_size\": 1048576,\n"
        "           \"heartbeat_timeout\": 3.5, \"thread_count\": 4, \"queue_limit\": 1000000, \"reuse_port\": true },\n"
        "  \"plain\": { \"bind\": \"udp@127.0.0.1:9000\", \"max_pkg_size\": 65536, \"idle_timeout\": 60 },\n"
        "  \"me\": { \"addr\": [\"tcp@10.0.0.1:7316\", \"tcp@me.local:7316\"], \"max_pkg_size\": 1048576, \"heartbeat_timeout\": 3 },\n"
        "  \"http\": { \"bind\": \"tcp@127.0.0.1:8080\", \"max_request_size\": 5000, \"keep_alive_timeout\": 30, \"request_timeout\": 2.5,\n"
        "           \"proxy_protocol\": true, \"thread_count\": 2, \"queue_limit\": 700, \"buf_limit\": 9 },\n"
        "  \"ws\": { \"bind\": \"tcp@127.0.0.1:8081\", \"max_message_size\": 4096, \"idle_timeout\": 90, \"ping_interval\": 20,\n"
        "         \"origin\": \"example.com\", \"thread_count\": 3, \"deflate\": true, \"deflate_level\": 1, \"deflate_min_size\": 256 },\n"
        "  \"pool\": { \"addr\": \"tcp@10.0.0.1:7316\", \"max_pkg_size\": 1000, \"pool_size\": 4, \"max_pending\": 500, \"timeout\": 2.5 },\n"
        "  \"cli\": { \"bind\": \"tcp@127.0.0.1:7317\" },\n"
        "  \"fee\": \"0.001\", \"count\": 5, \"big\": 18446744073709551615, \"neg\": -1, \"ratio\": 0.5, \"on\": true\n"
        "}\n", logpath);
    json_val *root = parse(text);
    CHECK(root != NULL);

    nw_log_cfg log; memset(&log, 0, sizeof log);
    int levels = 0;
    CHECK(load_cfg_log(root, "log", &log, &levels) == 0);
    CHECK(strcmp(log.path, logpath) == 0 && log.rotate == NW_LOG_ROTATE_BY_HOUR && log.keep == 3 && log.max_file_count == 100);
    CHECK(log.max_file_size == 1000 * 1000 * 1000 && log.buffer_size == 0 && !log.thread_id);
    CHECK(levels == (NW_LOG_FATAL | NW_LOG_ERROR | NW_LOG_INFO));

    rpc_svr_cfg rs; memset(&rs, 0, sizeof rs);
    CHECK(load_cfg_rpc_svr(root, "svr", &rs) == 0);
    CHECK(rs.bind_count == 2 && rs.binds[0].sock_type == SOCK_STREAM && rs.binds[1].sock_type == SOCK_SEQPACKET);
    CHECK(rs.max_pkg_size == 1048576 && rs.heartbeat_timeout == 3.5 && rs.thread_count == 4 && rs.queue_limit == 1000000 && rs.reuse_port);

    nw_svr_cfg ps; memset(&ps, 0, sizeof ps);
    CHECK(load_cfg_svr(root, "plain", &ps) == 0 && ps.bind_count == 1 && ps.binds[0].sock_type == SOCK_DGRAM && ps.idle_timeout == 60);

    nw_http_svr_cfg hs; memset(&hs, 0, sizeof hs);
    CHECK(load_cfg_http_svr(root, "http", &hs) == 0);
    CHECK(hs.bind_count == 1 && hs.binds[0].sock_type == SOCK_STREAM && hs.max_request_size == 5000 && hs.buf_limit == 9);
    CHECK(hs.keep_alive_timeout == 30 && hs.request_timeout == 2.5 && hs.proxy_protocol && !hs.reuse_port);
    CHECK(hs.thread_count == 2 && hs.queue_limit == 700);
    free(hs.binds);
    memset(&hs, 0, sizeof hs);
    CHECK(load_cfg_http_svr(root, "cli", &hs) == 0 && hs.max_request_size == 0 && hs.thread_count == 0 && hs.request_timeout == 0);
    free(hs.binds);
    hs.binds = NULL;
    CHECK(load_cfg_http_svr(root, "me", &hs) < 0 && strstr(last_error(), "me.bind") == last_error()); printf("  %s\n", last_error());

    nw_ws_svr_cfg ws; memset(&ws, 0, sizeof ws);
    CHECK(load_cfg_ws_svr(root, "ws", &ws) == 0);
    CHECK(ws.bind_count == 1 && ws.max_message_size == 4096 && ws.idle_timeout == 90 && ws.ping_interval == 20);
    CHECK(ws.protocol == NULL && strcmp(ws.origin, "example.com") == 0 && ws.thread_count == 3 && ws.queue_limit == 0);
    CHECK(ws.deflate && ws.deflate_level == 1 && ws.deflate_min_size == 256);
    free(ws.binds); free((char *)ws.origin);

    rpc_pool_cfg pc; memset(&pc, 0, sizeof pc);
    CHECK(load_cfg_rpc_pool(root, "pool", &pc) == 0);
    CHECK(strcmp(pc.clt.name, "pool") == 0 && pc.clt.addr_count == 1 && pc.clt.max_pkg_size == 1000);
    CHECK(pc.size == 4 && pc.max_pending == 500 && pc.timeout == 2.5);
    free((char *)pc.clt.name); free(pc.clt.addrs);
    memset(&pc, 0, sizeof pc);
    CHECK(load_cfg_rpc_pool(root, "me", &pc) == 0 && pc.size == 0 && pc.max_pending == 0 && pc.timeout == 0);
    free((char *)pc.clt.name); free(pc.clt.addrs);
    CHECK(load_cfg_rpc_pool(root, "absent", &pc) < 0 && strcmp(last_error(), "absent: required, an object") == 0);
    json_val *bad_pool = parse("{ \"p\": { \"addr\": \"tcp@10.0.0.1:1\", \"max_pkg_size\": 1000, \"timeout\": \"5\" } }");
    memset(&pc, 0, sizeof pc);
    CHECK(load_cfg_rpc_pool(bad_pool, "p", &pc) < 0 && strstr(last_error(), "p.timeout") == last_error()); printf("  %s\n", last_error());
    free((char *)pc.clt.name); free(pc.clt.addrs);      /* read before the failure */
    json_free(bad_pool);

    json_val *svc = parse("{ \"k\": { \"brokers\": \"a:1,b:2\", \"group\": \"g\", \"flush_timeout\": 7,"
        " \"config\": { \"linger.ms\": \"5\", \"x\": \"y\" } }, \"k1\": { \"brokers\": \"c\" }, \"k2\": { \"group\": \"g\" },"
        " \"k3\": { \"brokers\": \"c\", \"config\": { \"linger.ms\": 5 } },"
        " \"m\": { \"host\": \"h\", \"user\": \"u\", \"database\": \"d\", \"pool_size\": 3, \"timeout\": 1.5 },"
        " \"m1\": { \"host\": \"h\", \"database\": \"d\" },"
        " \"r\": { \"host\": \"h\", \"port\": 7000, \"password\": \"p\", \"db\": 2, \"max_pending\": 9 }, \"r1\": {} }");
#ifdef HAS_KAFKA
    as_kafka_consumer_cfg k; memset(&k, 0, sizeof k);
    CHECK(load_cfg_kafka_consumer(svc, "k", &k) == 0 && strcmp(k.brokers, "a:1,b:2") == 0 && strcmp(k.group, "g") == 0);
    CHECK(kafka_config_default(&k.config, "linger.ms", "9") == 0 && kafka_config_default(&k.config, "z", "1") == 0);
    CHECK(strcmp(k.config[0], "linger.ms") == 0 && strcmp(k.config[1], "5") == 0 && strcmp(k.config[3], "y") == 0);
    CHECK(strcmp(k.config[4], "z") == 0 && strcmp(k.config[5], "1") == 0 && k.config[6] == NULL);
    free_config(k.config); free((char *)k.brokers); free((char *)k.group);
    memset(&k, 0, sizeof k);
    CHECK(load_cfg_kafka_consumer(svc, "k1", &k) == 0 && k.group == NULL && k.config[0] == NULL);
    free_config(k.config); free((char *)k.brokers);
    memset(&k, 0, sizeof k);
    CHECK(load_cfg_kafka_consumer(svc, "k2", &k) < 0 && strcmp(last_error(), "k2.brokers: required") == 0);
    as_kafka_producer_cfg kp; memset(&kp, 0, sizeof kp);
    CHECK(load_cfg_kafka_producer(svc, "k", &kp) == 0 && strcmp(kp.brokers, "a:1,b:2") == 0 && kp.flush_timeout == 7 && kp.config[4] == NULL);
    free_config(kp.config); free((char *)kp.brokers);
    memset(&kp, 0, sizeof kp);
    CHECK(load_cfg_kafka_producer(svc, "k3", &kp) < 0 && strcmp(last_error(), "k3.config.linger.ms: a string") == 0);
    free_config(kp.config); free((char *)kp.brokers);
#endif
#ifdef HAS_MYSQL
    as_mysql_cfg my; memset(&my, 0, sizeof my);
    CHECK(load_cfg_mysql(svc, "m", &my) == 0 && strcmp(my.host, "h") == 0 && my.port == 3306 && strcmp(my.user, "u") == 0);
    CHECK(strcmp(my.password, "") == 0 && strcmp(my.database, "d") == 0 && my.size == 3 && my.max_waiting == 0 && my.timeout == 1.5);
    free((char *)my.host); free((char *)my.user); free((char *)my.password); free((char *)my.database);
    memset(&my, 0, sizeof my);
    CHECK(load_cfg_mysql(svc, "m1", &my) < 0 && strcmp(last_error(), "m1.user: required") == 0); free((char *)my.host);
#endif
#ifdef HAS_REDIS
    as_redis_cfg rd; memset(&rd, 0, sizeof rd);
    CHECK(load_cfg_redis(svc, "r", &rd) == 0 && strcmp(rd.host, "h") == 0 && rd.port == 7000 && strcmp(rd.password, "p") == 0);
    CHECK(rd.user == NULL && rd.db == 2 && rd.size == 0 && rd.max_pending == 9 && rd.timeout == 0);
    free((char *)rd.host); free((char *)rd.password);
    CHECK(load_cfg_redis(svc, "r1", &rd) < 0 && strcmp(last_error(), "r1.host: required") == 0);
#endif
    json_free(svc);

    rpc_clt_cfg rc; memset(&rc, 0, sizeof rc);
    CHECK(load_cfg_rpc_clt(root, "me", &rc) == 0);
    CHECK(strcmp(rc.name, "me") == 0 && rc.addr_count == 2 && rc.sock_type == SOCK_STREAM && rc.heartbeat_timeout == 3);

    nw_cli_cfg cc; memset(&cc, 0, sizeof cc);
    CHECK(load_cfg_cli(root, "cli", &cc) == 0 && cc.bind_count == 1);

    /* what the cfg structs point to is the caller's */
    free(rs.binds);
    free(ps.binds);
    free((char *)rc.name);
    free(rc.addrs);
    free(cc.binds);

    dec_t fee; int count; uint64_t big; int64_t neg; double ratio; bool on; uint32_t u32; char *s;
    CHECK(read_cfg_dec(root, "fee", &fee, 3, true, NULL) == 0 && fee.coef == 1 && fee.scale == 3);
    CHECK(read_cfg_dec(root, "fee", &fee, 6, true, NULL) == 0 && fee.coef == 1000 && fee.scale == 6);
    CHECK(read_cfg_dec(root, "fee", &fee, 2, true, NULL) < 0 && strstr(last_error(), "more than 2 decimals") != NULL);
    CHECK(read_cfg_dec(root, "fee", &fee, 19, true, NULL) < 0 && strstr(last_error(), "decimals is not in") != NULL);
    CHECK(read_cfg_dec(root, "count", &fee, 2, true, NULL) == 0 && fee.coef == 500 && fee.scale == 2);
    CHECK(read_cfg_dec(root, "missing", &fee, 2, false, "0.25") == 0 && fee.coef == 25 && fee.scale == 2);
    CHECK(read_cfg_dec(root, "missing", &fee, 1, false, "0.25") < 0 && strstr(last_error(), "default") != NULL);
    CHECK(read_cfg_dec(root, "ratio", &fee, 3, true, NULL) < 0 && strstr(last_error(), "string") != NULL);
    CHECK(read_cfg_int(root, "count", &count, true, 0) == 0 && count == 5);
    CHECK(read_cfg_uint64(root, "big", &big, true, 0) == 0 && big == UINT64_MAX);
    CHECK(read_cfg_int64(root, "neg", &neg, true, 0) == 0 && neg == -1);
    CHECK(read_cfg_uint32(root, "neg", &u32, true, 0) < 0 && strstr(last_error(), "out of range") != NULL);
    CHECK(read_cfg_int(root, "big", &count, true, 0) < 0);
    CHECK(read_cfg_real(root, "count", &ratio, true, 0) == 0 && ratio == 5);
    CHECK(read_cfg_bool(root, "on", &on, true, false) == 0 && on);
    CHECK(read_cfg_bool(root, "count", &on, true, false) < 0);
    CHECK(read_cfg_str(root, "nope", &s, true, NULL) < 0 && strcmp(last_error(), "nope: required") == 0);
    CHECK(read_cfg_str(root, "nope", &s, false, "x") == 0 && strcmp(s, "x") == 0); free(s);

    /* errors name the key */
    json_val *bad = parse("{ \"svr\": { \"bind\": \"tcp@1.2.3.4\", \"max_pkg_size\": 10 },"
                          "  \"c\": { \"addr\": [\"tcp@1.1.1.1:1\", \"udp@1.1.1.1:2\"], \"max_pkg_size\": 10 },"
                          "  \"s2\": { \"bind\": \"tcp@1.2.3.4:5\" }, \"log\": { \"path\": \"x\", \"rotate\": \"week\" } }");
    CHECK(bad != NULL);
    rpc_svr_cfg b1; memset(&b1, 0, sizeof b1);
    CHECK(load_cfg_rpc_svr(bad, "svr", &b1) < 0); printf("  %s\n", last_error());
    CHECK(strncmp(last_error(), "svr.bind: \"tcp@1.2.3.4\"", 23) == 0);
    nw_clt_cfg b2; memset(&b2, 0, sizeof b2);
    CHECK(load_cfg_clt(bad, "c", &b2) < 0 && strstr(last_error(), "type") != NULL); printf("  %s\n", last_error());
    nw_svr_cfg b3; memset(&b3, 0, sizeof b3);
    CHECK(load_cfg_svr(bad, "s2", &b3) < 0 && strcmp(last_error(), "s2.max_pkg_size: required") == 0); printf("  %s\n", last_error());
    free(b3.binds);         /* read before the failure */
    b3.binds = NULL;
    nw_log_cfg b4; memset(&b4, 0, sizeof b4);
    int b4_levels = 0;
    CHECK(load_cfg_log(bad, "log", &b4, &b4_levels) < 0 && strstr(last_error(), "log.rotate") == last_error()); printf("  %s\n", last_error());
    CHECK(load_cfg_svr(bad, "absent", &b3) < 0); printf("  %s\n", last_error());
    CHECK(parse("{ \"a\": 1,, }") == NULL); printf("  %s\n", last_error());
    CHECK(cfg_load_file("/nonexistent/x.json") == NULL); printf("  %s\n", last_error());

    /* the log opens, its directory made: one that can't be is an error */
    nw_log_cfg b5; memset(&b5, 0, sizeof b5);
    b5.path = "/dev/null/sub/x";
    CHECK(init_log_cfg(&b5, levels) < 0 && strstr(last_error(), "log: can't create the directory of /dev/null/sub/x") == last_error()); printf("  %s\n", last_error());
    CHECK(access(log_dir, F_OK) != 0);
    CHECK(init_log_cfg(&log, levels) == 0);
    CHECK(access(log_dir, F_OK) == 0);
    log_info("config read: fee %s", dec_str(fee, false));
    nw_log_flush();
    nw_log_release(nw_log_default);
    free((char *)log.path);     /* nw_log_create keeps a copy */

    json_free(bad);
    json_free(root);
    if (fails == 0) {
        char cmd[128];
        snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
        if (system(cmd) != 0)
            fprintf(out, "%s is left\n", dir);
    }
    printf(fails ? "%d failures\n" : "config tests ok\n", fails);
    return fails != 0;
}
