/*
 * The configuration of the K-line reader.
 */

# include <stdio.h>

# include "kr_config.h"
# include "ut_config.h"
# include "ut_misc.h"

kr_settings settings;

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(load_cfg_rpc_svr(root, "svr", &settings.svr));
    ERR_RET_LN(load_cfg_redis(root, "redis", &settings.redis));
    ERR_RET_LN(read_cfg_uint32(root, "trades_max", &settings.trades_max, false, 1000));
    ERR_RET_LN(read_cfg_real(root, "kline_cache", &settings.kline_cache, false, 1));
    ERR_RET_LN(read_cfg_real(root, "ticker_cache", &settings.ticker_cache, false, 1));
    return 0;
}

static int check_settings(void)
{
    /* 0 is no worker threads, which the pools of Redis are made on (kr_server.c) */
    if (settings.svr.thread_count == 0) {
        fprintf(stderr, "config: svr.thread_count: at least 1\n");
        return -1;
    }
    if (settings.trades_max == 0) {
        fprintf(stderr, "config: trades_max: at least 1\n");
        return -1;
    }
    if (settings.kline_cache < 0) {
        fprintf(stderr, "config: kline_cache: less than 0\n");
        return -1;
    }
    if (settings.ticker_cache < 0) {
        fprintf(stderr, "config: ticker_cache: less than 0\n");
        return -1;
    }
    if (settings.redis.timeout < 0) {
        fprintf(stderr, "config: redis.timeout: less than 0\n");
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
