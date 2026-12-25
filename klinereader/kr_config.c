/*
 * The configuration of the K-line reader.
 */

# include <stdio.h>

# include "kr_config.h"
# include "ut_config.h"
# include "ut_misc.h"

kr_settings settings;

/*
 *     "redis": {
 *         "host": "127.0.0.1",        required; a replica
 *         "port": 6379,
 *         "password": "",             none by default
 *         "db": 0,
 *         "pool_size": 2,             connections of each thread
 *         "max_pending": 10000,       queries of a thread that may wait: more are refused
 *         "timeout": 2                seconds a query may take
 *     }
 */
static int read_redis(const json_val *root)
{
    const json_val *node = json_obj_get(root, "redis");
    if (!json_is_obj(node)) {
        fprintf(stderr, "config: redis: required, an object\n");
        return -1;
    }
    as_redis_cfg *redis = &settings.redis;
    ERR_RET_LN(read_cfg_str(node, "host", (char **)&redis->host, true, NULL));
    ERR_RET_LN(read_cfg_int(node, "port", &redis->port, false, 6379));
    ERR_RET_LN(read_cfg_str(node, "password", (char **)&redis->password, false, NULL));
    ERR_RET_LN(read_cfg_int(node, "db", &redis->db, false, 0));
    ERR_RET_LN(read_cfg_uint32(node, "pool_size", &redis->size, false, 2));
    ERR_RET_LN(read_cfg_uint32(node, "max_pending", &redis->max_pending, false, 10000));
    ERR_RET_LN(read_cfg_real(node, "timeout", &redis->timeout, false, 2));
    return 0;
}

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(load_cfg_rpc_svr(root, "svr", &settings.svr));
    ERR_RET_LN(read_redis(root));
    return 0;
}

static int check_settings(void)
{
    /* 0 is no worker threads, which the pools of Redis are made on (kr_server.c) */
    if (settings.svr.thread_count == 0) {
        fprintf(stderr, "config: svr.thread_count: at least 1\n");
        return -1;
    }
    if (settings.redis.timeout <= 0) {
        fprintf(stderr, "config: redis.timeout: more than 0\n");
        return -1;
    }
    return 0;
}

int init_config(const char *path)
{
    json_val *root = cfg_load_file(path);
    if (root == NULL)
        return -1;      /* said on stderr */
    int ret = read_settings(root);
    json_free(root);
    if (ret < 0)
        return -1;
    return check_settings();
}
