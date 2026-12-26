/*
 * The configuration of accessws.
 */

# include <stdio.h>
# include <string.h>

# include "aw_config.h"
# include "ut_config.h"
# include "ut_misc.h"

/* what depth.query of the engine gives at most */
# define DEPTH_LEVELS_MAX   1000

aw_settings settings;

/*
 *     "depth_levels": [10, 20, 50]      the default
 */
static int read_depth_levels(const json_val *root)
{
    static const uint32_t defaults[] = { 10, 20, 50 };
    const json_val *list = json_obj_get(root, "depth_levels");
    if (list == NULL) {
        memcpy(settings.depth_levels, defaults, sizeof(defaults));
        settings.depth_levels_count = sizeof(defaults) / sizeof(defaults[0]);
        return 0;
    }
    size_t count = json_arr_size(list);
    if (!json_is_arr(list) || count < 1 || count > DEPTH_LEVELS_COUNT_MAX) {
        fprintf(stderr, "config: depth_levels: an array of 1 to %d numbers\n", DEPTH_LEVELS_COUNT_MAX);
        return -1;
    }
    uint64_t last = 0;
    for (size_t i = 0; i < count; i++) {
        uint64_t levels;
        if (json_arr_get_uint(list, i, &levels) < 0 || levels <= last || levels > DEPTH_LEVELS_MAX) {
            fprintf(stderr, "config: depth_levels: item %zu: a number of 1 to %d, above the one before\n", i,
                    DEPTH_LEVELS_MAX);
            return -1;
        }
        settings.depth_levels[i] = (uint32_t)levels;
        last = levels;
    }
    settings.depth_levels_count = (uint32_t)count;
    return 0;
}

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(load_cfg_ws_svr(root, "svr", &settings.svr));
    ERR_RET_LN(load_cfg_rpc_pool(root, "matchengine", &settings.matchengine));
    ERR_RET_LN(load_cfg_rpc_clt(root, "depth_notify", &settings.depth_notify));
    ERR_RET_LN(load_cfg_rpc_clt(root, "ticker_notify", &settings.ticker_notify));
    ERR_RET_LN(load_cfg_kafka_consumer(root, "kafka", &settings.kafka));
    ERR_RET_LN(read_cfg_str(root, "auth_url", &settings.auth_url, false, NULL));
    ERR_RET_LN(read_cfg_real(root, "auth_timeout", &settings.auth_timeout, false, 5));
    ERR_RET_LN(read_cfg_uint32(root, "auth_connections", &settings.auth_connections, false, 32));
    ERR_RET_LN(read_depth_levels(root));
    ERR_RET_LN(read_cfg_real(root, "depth_full_interval", &settings.depth_full_interval, false, 60));
    ERR_RET_LN(read_cfg_real(root, "trades_interval", &settings.trades_interval, false, 0.1));
    ERR_RET_LN(read_cfg_uint32(root, "max_subscriptions", &settings.max_subscriptions, false, 100));
    return 0;
}

static int check_settings(void)
{
    /* 0 is no worker threads, which have the subscriptions (aw_server.c) */
    if (settings.svr.thread_count == 0) {
        fprintf(stderr, "config: svr.thread_count: at least 1\n");
        return -1;
    }
    if (settings.depth_full_interval < 0) {
        fprintf(stderr, "config: depth_full_interval: less than 0\n");
        return -1;
    }
    if (settings.trades_interval <= 0) {
        fprintf(stderr, "config: trades_interval: more than 0\n");
        return -1;
    }
    /* every accessws needs all the messages: it shares them with no other */
    if (settings.kafka.group != NULL) {
        fprintf(stderr, "config: kafka.group: accessws has none\n");
        return -1;
    }
    if (settings.auth_connections == 0) {
        fprintf(stderr, "config: auth_connections: at least 1\n");
        return -1;
    }
    if (settings.auth_timeout <= 0) {
        fprintf(stderr, "config: auth_timeout: more than 0\n");
        return -1;
    }
    if (settings.max_subscriptions == 0) {
        fprintf(stderr, "config: max_subscriptions: at least 1\n");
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
