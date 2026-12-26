/*
 * The configuration of the K-line writer.
 */

# include <stdio.h>

# include "kw_config.h"
# include "ut_config.h"
# include "ut_misc.h"

kw_settings settings;

static int read_kafka(const json_val *root)
{
    ERR_RET_LN(load_cfg_kafka_consumer(root, "kafka", &settings.kafka));
    /* without a group nothing would be remembered of what was read */
    if (settings.kafka.group == NULL || settings.kafka.group[0] == '\0') {
        fprintf(stderr, "config: kafka.group: required\n");
        return -1;
    }
    /* a group that has read nothing yet starts with the oldest message: with
     * the newest, the default, what came before it would be missing */
    ERR_RET_LN(kafka_config_default(&settings.kafka.config, "auto.offset.reset", "earliest"));
    return 0;
}

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(read_kafka(root));
    ERR_RET_LN(load_cfg_redis(root, "redis", &settings.redis));
    /* one write at a time */
    settings.redis.size = 1;
    ERR_RET_LN(load_cfg_rpc_svr(root, "ticker_notify", &settings.ticker_notify));
    ERR_RET_LN(read_cfg_real(root, "flush_interval", &settings.flush_interval, false, 1));
    ERR_RET_LN(read_cfg_uint32(root, "trades_max", &settings.trades_max, false, 1000));
    ERR_RET_LN(read_cfg_real(root, "ack_delay", &settings.ack_delay, false, 120));
    return 0;
}

static int check_settings(void)
{
    if (settings.redis.timeout < 0) {
        fprintf(stderr, "config: redis.timeout: less than 0\n");
        return -1;
    }
    if (settings.ticker_notify.thread_count != 0) {
        fprintf(stderr, "config: ticker_notify.thread_count: 0, the server runs on the main thread\n");
        return -1;
    }
    if (settings.flush_interval <= 0 || settings.flush_interval > 1) {
        fprintf(stderr, "config: flush_interval: more than 0, 1 at most\n");
        return -1;
    }
    if (settings.trades_max == 0) {
        fprintf(stderr, "config: trades_max: at least 1\n");
        return -1;
    }
    if (settings.ack_delay < 0) {
        fprintf(stderr, "config: ack_delay: less than 0\n");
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
