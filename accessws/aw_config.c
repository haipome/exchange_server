/*
 * The configuration of accessws.
 */

# include <stdio.h>

# include "aw_config.h"
# include "ut_config.h"
# include "ut_misc.h"

/* what order.depth of the engine gives at most */
# define DEPTH_LEVELS_MAX   1000

aw_settings settings;

/*
 *     "kafka": {
 *         "brokers": "10.0.0.1:9092,10.0.0.2:9092",     required
 *         "topic": "trades"
 *     }
 */
static int read_kafka(const json_val *root)
{
    const json_val *node = json_obj_get(root, "kafka");
    if (!json_is_obj(node)) {
        fprintf(stderr, "config: kafka: required, an object\n");
        return -1;
    }
    ERR_RET_LN(read_cfg_str(node, "brokers", &settings.kafka_brokers, true, NULL));
    ERR_RET_LN(read_cfg_str(node, "topic", &settings.kafka_topic, false, "trades"));
    return 0;
}

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(load_cfg_ws_svr(root, "svr", &settings.svr));
    ERR_RET_LN(load_cfg_rpc_pool(root, "matchengine", &settings.matchengine));
    ERR_RET_LN(load_cfg_rpc_clt(root, "depth_notify", &settings.depth_notify));
    ERR_RET_LN(load_cfg_rpc_pool(root, "klinereader", &settings.klinereader));
    ERR_RET_LN(read_kafka(root));
    ERR_RET_LN(read_cfg_uint32(root, "depth_levels", &settings.depth_levels, false, 50));
    ERR_RET_LN(read_cfg_real(root, "trades_interval", &settings.trades_interval, false, 0.1));
    ERR_RET_LN(read_cfg_real(root, "ticker_interval", &settings.ticker_interval, false, 1));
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
    if (settings.depth_levels < 1 || settings.depth_levels > DEPTH_LEVELS_MAX) {
        fprintf(stderr, "config: depth_levels: 1 to %d\n", DEPTH_LEVELS_MAX);
        return -1;
    }
    if (settings.trades_interval <= 0 || settings.ticker_interval <= 0) {
        fprintf(stderr, "config: trades_interval and ticker_interval: more than 0\n");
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
