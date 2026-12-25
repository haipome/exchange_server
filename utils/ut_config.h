/*
 * Reading a JSON configuration file into the cfg structs of the servers,
 * clients and log of this project.
 */

# ifndef _UT_CONFIG_H_
# define _UT_CONFIG_H_

# include <stddef.h>
# include <stdint.h>
# include <stdbool.h>

# include "nw_svr.h"
# include "nw_clt.h"
# include "nw_cli.h"
# include "nw_http_svr.h"
# include "nw_ws_svr.h"
# include "ut_rpc_svr.h"
# include "ut_rpc_clt.h"
# include "ut_rpc_pool.h"
# include "ut_json.h"
# include "ut_dec.h"
# include "nw_log.h"

/*
 * Every function returns 0, or -1 once it has said on stderr which key is
 * wrong and why, for the one who starts the server, with the section it is
 * in: "config: svr.max_pkg_size: required". The caller only stops:
 *
 *     json_val *root = cfg_load_file("config.json");
 *     if (root == NULL)
 *         exit(EXIT_FAILURE);
 *     if (load_cfg_log(root, "log", &settings.log, &settings.log_levels) < 0)
 *         exit(EXIT_FAILURE);
 *
 * Strings, arrays of binds and addresses that the cfg structs point to are
 * allocated, and live as long as the process: a configuration is read once,
 * at the start.
 */

/* parse a configuration file: an object, or an array (of assets, say).
 * NULL on failure (said on stderr, with where). Free it with json_free() when
 * everything has been read from it */
json_val *cfg_load_file(const char *path);

/*
 * Single values of an object `node`. With required false, a missing key
 * gives the default; a key that is there with the wrong type or out of
 * range is an error either way.
 */
int read_cfg_str(const json_val *node, const char *key, char **val, bool required, const char *def);
int read_cfg_bool(const json_val *node, const char *key, bool *val, bool required, bool def);
int read_cfg_int(const json_val *node, const char *key, int *val, bool required, int def);
int read_cfg_int64(const json_val *node, const char *key, int64_t *val, bool required, int64_t def);
int read_cfg_uint32(const json_val *node, const char *key, uint32_t *val, bool required, uint32_t def);
int read_cfg_uint64(const json_val *node, const char *key, uint64_t *val, bool required, uint64_t def);
int read_cfg_real(const json_val *node, const char *key, double *val, bool required, double def);
/* a decimal, written as a string ("0.001") so that it is never a double on
 * the way, or as an integer; *val has `scale` decimals, and a value with
 * more is an error. def is a string as well, NULL for none */
int read_cfg_dec(const json_val *node, const char *key, dec_t *val, int scale, bool required, const char *def);

/*
 * The log, asnw's nw_log (nw_log.h): read into its nw_log_cfg, and the
 * levels apart, as nw_log keeps them for the whole process (nw_log_levels).
 *
 * The keys are the fields of nw_log_cfg, and "levels" for nw_log_levels:
 *
 *     "log": {
 *         "path": "/var/log/exchange/me",    file name without suffix, required
 *         "levels": "fatal, error, info",     default "fatal, error"
 *         "rotate": "day",                    size, minute, hour or day (default)
 *         "max_file_size": 1000000000,        bytes, default 1 G
 *         "max_file_count": 100,              default 100
 *         "keep": 7,                          minutes, hours or days of files, default 7
 *         "buffer_size": 0,                   bytes, 0 (default) for nw_log's 8 MB
 *         "thread_id": false                  the id of the thread after the time of a line
 *     }
 *
 * cfg->path is allocated: nw_log_create keeps a copy of its own.
 */
int load_cfg_log(const json_val *root, const char *key, nw_log_cfg *cfg, int *levels);
/* open the log, and make it the default one of the log_xxx macros, with
 * levels. Its directory is made if it is missing. -1 if the directory can't
 * be made or the log can't be opened, with the reason on stderr */
int init_log_cfg(nw_log_cfg *cfg, int levels);

/*
 * Servers and clients. Addresses are written as nw_sock_addr_parse() reads
 * them ("tcp@0.0.0.0:7316", "seqpacket@/run/me.sock"), one as a string or
 * several as an array. Sizes in bytes, times in seconds; a key not given
 * keeps the default of the module (0).
 *
 *     "svr": {
 *         "bind": ["tcp@0.0.0.0:7316", "seqpacket@/run/me.sock"],
 *         "max_pkg_size": 1048576,                                  required
 *         "buf_limit": 1000, "read_mem": 0, "write_mem": 0,
 *         "reuse_port": false, "proxy_protocol": false,
 *         "idle_timeout": 0,                                        nw_svr only
 *         "heartbeat_timeout": 3, "thread_count": 4, "queue_limit": 0   rpc only
 *     }
 *
 *     "http": {
 *         "bind": "tcp@0.0.0.0:8080",                               required
 *         "max_request_size": 65536,
 *         "buf_limit": 0, "read_mem": 0, "write_mem": 0,
 *         "reuse_port": false, "proxy_protocol": false,
 *         "keep_alive_timeout": 60, "request_timeout": 10,
 *         "thread_count": 0, "queue_limit": 0
 *     }
 *
 *     "ws": {
 *         "bind": "tcp@0.0.0.0:8081",                               required
 *         "max_message_size": 65536,
 *         "buf_limit": 0, "read_mem": 0, "write_mem": 0,
 *         "reuse_port": false, "proxy_protocol": false,
 *         "idle_timeout": 60, "ping_interval": 0,
 *         "protocol": "...", "origin": "example.com",               none by default
 *         "thread_count": 0, "queue_limit": 0,
 *         "deflate": false, "deflate_level": 6, "deflate_min_size": 0
 *     }
 *
 *     "clt": {
 *         "name": "matchengine",                                    rpc only
 *         "addr": ["tcp@10.0.0.1:7316", "tcp@me.local:7316"],
 *         "max_pkg_size": 1048576,                                  required
 *         "buf_limit": 1000, "read_mem": 0, "write_mem": 0,
 *         "reconnect_timeout": 1, "heartbeat_timeout": 3,           rpc only
 *         "pool_size": 1, "max_pending": 100000, "timeout": 5       rpc pool only
 *     }
 *
 * Every address of a client has to be of the same type.
 */
int load_cfg_svr(const json_val *root, const char *key, nw_svr_cfg *cfg);
int load_cfg_clt(const json_val *root, const char *key, nw_clt_cfg *cfg);
int load_cfg_rpc_svr(const json_val *root, const char *key, rpc_svr_cfg *cfg);
int load_cfg_http_svr(const json_val *root, const char *key, nw_http_svr_cfg *cfg);
int load_cfg_ws_svr(const json_val *root, const char *key, nw_ws_svr_cfg *cfg);
int load_cfg_rpc_clt(const json_val *root, const char *key, rpc_clt_cfg *cfg);
/* the callbacks of cfg are left as they are */
int load_cfg_rpc_pool(const json_val *root, const char *key, rpc_pool_cfg *cfg);

/*
 *     "cli": { "bind": "tcp@127.0.0.1:7317", "max_line_size": 0 }
 */
int load_cfg_cli(const json_val *root, const char *key, nw_cli_cfg *cfg);

/*
 * Kafka, for a producer or a consumer of the topics of the engine.
 *
 *     "kafka": {
 *         "brokers": "10.0.0.1:9092,10.0.0.2:9092",                 required
 *         "group": "historywriter",                                 consumers only
 *         "topics": { "orders": "orders", "trades": "trades", "balances": "balances" },
 *         "config": { "compression.type": "lz4", ... }              more of librdkafka
 *     }
 *
 * The topics are as shown if they are not given.
 */
typedef struct kafka_cfg {
    char        *brokers;
    char        *group;             /* NULL if there is none */
    char        *topic_orders;
    char        *topic_trades;
    char        *topic_balances;
    const char **config;            /* properties of librdkafka: name, value, ... NULL */
} kafka_cfg;

int load_cfg_kafka(const json_val *root, const char *key, kafka_cfg *cfg);
/* a property of the program's own, if the file does not have it. -1 without
 * memory */
int kafka_cfg_default(kafka_cfg *cfg, const char *name, const char *value);

/*
 * MySQL and Redis, for as_mysql_create and as_redis_create. The callbacks of
 * cfg are left as they are.
 *
 *     "mysql": {
 *         "host": "10.0.0.1",                                       required
 *         "port": 3306,
 *         "user": "history", "password": "",                        user required
 *         "database": "history",                                    required
 *         "pool_size": 4, "max_waiting": 10000,
 *         "timeout": 10
 *     }
 *
 *     "redis": {
 *         "host": "10.0.0.1",                                       required
 *         "port": 6379,
 *         "user": "...", "password": "...",                         none by default
 *         "db": 0,
 *         "pool_size": 2, "max_pending": 100000,
 *         "timeout": 5
 *     }
 *
 * They are there only if the headers of their client libraries were when utils
 * was built: a program that uses neither needs none of them.
 */
struct as_mysql_cfg;
struct as_redis_cfg;
int load_cfg_mysql(const json_val *root, const char *key, struct as_mysql_cfg *cfg);
int load_cfg_redis(const json_val *root, const char *key, struct as_redis_cfg *cfg);

/* the binds of a server: "bind" in node, a string or an array of them */
int read_cfg_binds(const json_val *node, const char *key, uint32_t *count, nw_svr_bind **binds);
/* the addresses of a client, all of one socket type */
int read_cfg_addrs(const json_val *node, const char *key, uint32_t *count, nw_addr **addrs, int *sock_type);

# endif
