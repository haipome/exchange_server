/*
 * The main configuration, see me_config.h.
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <libgen.h>
# include <limits.h>

# include "me_config.h"
# include "me_depth.h"
# include "ut_misc.h"

/* how many properties of librdkafka the engine adds to those of the file:
 * the limits of its queue, see read_kafka_config */
# define KAFKA_QUEUE_LIMITS  2

me_settings settings;

/* a path given in the configuration: as it is if absolute, else relative
 * to the directory of the configuration file */
static char *resolve(const char *dir, const char *path)
{
    if (path[0] == '/')
        return strdup(path);
    char *full = NULL;
    if (asprintf(&full, "%s/%s", dir, path) < 0)
        return NULL;
    return full;
}

int config_check_protect(const char *where, dec_t protect)
{
    dec_t one = DEC_INIT(1, 0);
    if (dec_sign(protect) <= 0 || dec_cmp(protect, one) >= 0) {
        fprintf(stderr, "%s: %s is not in (0, 1)\n", where, dec_str(protect, true));
        return -1;
    }
    return 0;
}

static int check_fee(const char *key, dec_t fee)
{
    dec_t one = DEC_INIT(1, 0);
    if (dec_sign(fee) < 0 || dec_cmp(fee, one) >= 0) {
        fprintf(stderr, "config: %s: %s is not in [0, 1)\n", key, dec_str(fee, true));
        return -1;
    }
    return 0;
}

/* the properties of librdkafka of the kafka section (node may be NULL): an
 * object of strings, to name, value, ... NULL, then the limits of the queue
 * the engine sets. -1 if one is not a string, or is a limit of the queue,
 * said on stderr */
static int read_kafka_config(const json_val *node)
{
    size_t count = 0;
    if (node != NULL)
        count = json_obj_size(node);
    /* those of the file, then the limits of the queue */
    const char **config = calloc(count * 2 + KAFKA_QUEUE_LIMITS * 2 + 1, sizeof(char *));
    if (config == NULL)
        return -1;
    for (size_t i = 0; i < count; i++) {
        const json_val *val = json_obj_val(node, i);
        if (!json_is_str(val)) {
            fprintf(stderr, "config: kafka.config.%s: a string\n", json_obj_key(node, i));
            free(config);
            return -1;
        }
        if (strncmp(json_obj_key(node, i), "queue.buffering.max.", 20) == 0) {
            fprintf(stderr, "config: kafka.config.%s: set by the engine, the output is bounded by message_queue\n",
                    json_obj_key(node, i));
            free(config);
            return -1;
        }
        config[i * 2] = strdup(json_obj_key(node, i));
        config[i * 2 + 1] = strdup(json_get_str(val));
        if (config[i * 2] == NULL || config[i * 2 + 1] == NULL) {
            free(config);
            return -1;
        }
    }
    /* the queue of librdkafka without limits: the producer never refuses a
     * message for room, as the entry refuses changes once the output takes
     * too much of message_queue, with what the producer holds (me_message.c).
     * The most bytes librdkafka takes, and no limit of count */
    config[count * 2] = "queue.buffering.max.kbytes";
    config[count * 2 + 1] = "2147483647";
    config[count * 2 + 2] = "queue.buffering.max.messages";
    config[count * 2 + 3] = "0";
    settings.kafka.config = config;
    return 0;
}

/*
 *     "kafka": {
 *         "enable": true,                              false: no Kafka, messages dropped (tests)
 *         "brokers": "10.0.0.1:9092,10.0.0.2:9092",     required if enabled
 *         "topics": { "orders": "orders", "trades": "trades", "balances": "balances" },
 *         "flush_timeout": 10,
 *         "config": { "compression.type": "lz4", ... }  more of librdkafka
 *     }
 */
static int read_kafka(const json_val *root)
{
    const json_val *node = json_obj_get(root, "kafka");
    if (!json_is_obj(node)) {
        fprintf(stderr, "config: kafka: required, an object\n");
        return -1;
    }
    ERR_RET_LN(read_cfg_bool(node, "enable", &settings.kafka.enable, false, true));
    ERR_RET_LN(read_cfg_str(node, "brokers", &settings.kafka.brokers, settings.kafka.enable, NULL));
    ERR_RET_LN(read_cfg_real(node, "flush_timeout", &settings.kafka.flush_timeout, false, 10));

    const json_val *topics = json_obj_get(node, "topics");
    if (topics != NULL && !json_is_obj(topics)) {
        fprintf(stderr, "config: kafka.topics: an object\n");
        return -1;
    }
    ERR_RET_LN(read_cfg_str(topics, "orders", &settings.kafka.topic_orders, false, "orders"));
    ERR_RET_LN(read_cfg_str(topics, "trades", &settings.kafka.topic_trades, false, "trades"));
    ERR_RET_LN(read_cfg_str(topics, "balances", &settings.kafka.topic_balances, false, "balances"));

    const json_val *config = json_obj_get(node, "config");
    if (config != NULL && !json_is_obj(config)) {
        fprintf(stderr, "config: kafka.config: an object\n");
        return -1;
    }
    ERR_RET_LN(read_kafka_config(config));
    return 0;
}

/* every setting of the file, and the names of the other files; < 0 at the
 * first that is wrong (minus its line), said on stderr */
static int read_settings(const json_val *root, char **assets, char **markets, char **fee, char **data_dir)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(load_cfg_rpc_svr(root, "svr", &settings.svr));
    ERR_RET_LN(load_cfg_cli(root, "cli", &settings.cli));
    ERR_RET_LN(load_cfg_rpc_svr(root, "depth_notify", &settings.depth_notify));
    ERR_RET_LN(read_cfg_int(root, "writer_num", &settings.writer_num, false, 4));
    ERR_RET_LN(read_cfg_int(root, "reader_num", &settings.reader_num, false, 2));
    ERR_RET_LN(read_cfg_uint32(root, "worker_queue", &settings.worker_queue, false, 4 << 20));
    ERR_RET_LN(read_cfg_int(root, "lock_spin_us", &settings.lock_spin_us, false, 20));
    ERR_RET_LN(read_cfg_int(root, "worker_spin_us", &settings.worker_spin_us, false, 0));
    ERR_RET_LN(read_cfg_bool(root, "rpc_checksum", &settings.rpc_checksum, false, false));
    ERR_RET_LN(read_cfg_int(root, "balance_notify_interval_ms", &settings.balance_notify_interval_ms, false, 1000));
    ERR_RET_LN(read_cfg_int(root, "depth_interval_ms", &settings.depth_interval_ms, false, 200));
    ERR_RET_LN(read_cfg_int(root, "depth_max_orders", &settings.depth_max_orders, false, 1000));
    ERR_RET_LN(read_cfg_str(root, "assets", assets, false, "assets.json"));
    ERR_RET_LN(read_cfg_str(root, "markets", markets, false, "markets.json"));
    ERR_RET_LN(read_cfg_str(root, "fee", fee, false, "fee.json"));
    ERR_RET_LN(read_cfg_dec(root, "default_taker_fee", &settings.default_taker_fee, FEE_PREC, true, NULL));
    ERR_RET_LN(read_cfg_dec(root, "default_maker_fee", &settings.default_maker_fee, FEE_PREC, true, NULL));
    ERR_RET_LN(read_cfg_dec(root, "market_order_protect", &settings.market_order_protect, PROTECT_PREC, false, "0.05"));
    ERR_RET_LN(read_cfg_str(root, "data_dir", data_dir, true, NULL));
    ERR_RET_LN(read_cfg_int(root, "binlog_flush_interval_ms", &settings.binlog_flush_interval_ms, false, 1));
    ERR_RET_LN(read_cfg_uint64(root, "binlog_max_lag", &settings.binlog_max_lag, false, 1000000));
    ERR_RET_LN(read_cfg_bool(root, "binlog_fsync", &settings.binlog_fsync, false, false));
    ERR_RET_LN(read_cfg_uint64(root, "binlog_file_size", &settings.binlog_file_size, false, 1ULL << 30));
    ERR_RET_LN(read_cfg_int(root, "snapshot_interval", &settings.snapshot_interval, false, 3600));
    ERR_RET_LN(read_cfg_int(root, "snapshot_keep", &settings.snapshot_keep, false, 3));
    ERR_RET_LN(read_cfg_int(root, "update_keep_days", &settings.update_keep_days, false, 7));
    ERR_RET_LN(read_cfg_int(root, "finished_keep_seconds", &settings.finished_keep_seconds, false, 10));
    ERR_RET_LN(read_cfg_int(root, "finished_keep_max", &settings.finished_keep_max, false, 10000));
    ERR_RET_LN(read_kafka(root));
    ERR_RET_LN(read_cfg_uint32(root, "message_queue", &settings.message_queue, false, 64 << 20));
    return 0;
}

int init_config(const char *path)
{
    json_val *root = cfg_load_file(path);
    if (root == NULL)
        return -1;      /* said on stderr */

    char *copy = strdup(path);
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", dirname(copy));
    free(copy);

    char *assets = NULL, *markets = NULL, *fee = NULL, *data_dir = NULL;
    int ret = -1;
    if (read_settings(root, &assets, &markets, &fee, &data_dir) < 0)
        goto out;

    if (settings.writer_num < 1 || settings.writer_num > ME_WRITER_MAX || settings.reader_num < 1 ||
            settings.reader_num > 256) {
        fprintf(stderr, "config: writer_num is 1 to %d, reader_num 1 to 256\n", ME_WRITER_MAX);
        goto out;
    }
    if (settings.lock_spin_us < 0 || settings.lock_spin_us > 10000 ||
            settings.worker_spin_us < 0 || settings.worker_spin_us > 1000000) {
        fprintf(stderr, "config: lock_spin_us is 0 to 10000, worker_spin_us 0 to 1000000\n");
        goto out;
    }
    if (settings.balance_notify_interval_ms != 0 &&
            (settings.balance_notify_interval_ms < 10 || settings.balance_notify_interval_ms > 60000)) {
        fprintf(stderr, "config: balance_notify_interval_ms is 10 to 60000, or 0 for never\n");
        return -1;
    }
    if (settings.depth_interval_ms < 20 || settings.depth_interval_ms > 10000 ||
            settings.depth_interval_ms % DEPTH_TICK_MS != 0) {
        fprintf(stderr, "config: depth_interval_ms is 20 to 10000, a multiple of %d\n", DEPTH_TICK_MS);
        goto out;
    }
    if (settings.depth_max_orders < 100 || settings.depth_max_orders > 1000000) {
        fprintf(stderr, "config: depth_max_orders is 100 to 1000000\n");
        goto out;
    }
    if (settings.depth_notify.thread_count != 0) {
        fprintf(stderr, "config: depth_notify.thread_count: 0, the server runs on the depth thread\n");
        goto out;
    }
    if (settings.depth_notify.buf_limit == 0) {
        fprintf(stderr, "config: depth_notify.buf_limit: at least 1, a connection that falls behind is closed\n");
        goto out;
    }
    if (settings.svr.thread_count == 0) {
        fprintf(stderr, "config: svr.thread_count: at least 1, the IO threads\n");
        goto out;
    }
    if (settings.binlog_flush_interval_ms < 1 || settings.binlog_flush_interval_ms > 1000) {
        fprintf(stderr, "config: binlog_flush_interval_ms is 1 to 1000 (ms)\n");
        goto out;
    }
    if (settings.binlog_max_lag < 100) {
        fprintf(stderr, "config: binlog_max_lag is at least 100 (records)\n");
        goto out;
    }
    if (settings.message_queue < (64 << 10) || settings.message_queue > (1u << 30)) {
        fprintf(stderr, "config: message_queue is 64 KB to 1 GB\n");
        goto out;
    }
    if (settings.snapshot_interval < 10 || settings.snapshot_keep < 1 || settings.update_keep_days < 1) {
        fprintf(stderr, "config: snapshot_interval (>= 10), snapshot_keep and update_keep_days must be positive\n");
        goto out;
    }
    if (settings.kafka.flush_timeout < 0 || settings.kafka.flush_timeout > 3600) {
        fprintf(stderr, "config: kafka.flush_timeout is 0 to 3600 seconds\n");
        goto out;
    }
    if (settings.finished_keep_seconds < 1 || settings.finished_keep_seconds > 3600) {
        fprintf(stderr, "config: finished_keep_seconds is 1 to 3600\n");
        goto out;
    }
    if (settings.finished_keep_max < 0 || settings.finished_keep_max > 10000000) {
        fprintf(stderr, "config: finished_keep_max is 0 to 10000000\n");
        goto out;
    }
    if (config_check_protect("config: market_order_protect", settings.market_order_protect) < 0)
        goto out;
    if (check_fee("default_taker_fee", settings.default_taker_fee) < 0)
        goto out;
    if (check_fee("default_maker_fee", settings.default_maker_fee) < 0)
        goto out;

    settings.assets_path = resolve(dir, assets);
    settings.markets_path = resolve(dir, markets);
    settings.fee_path = resolve(dir, fee);
    settings.data_dir = resolve(dir, data_dir);
    if (!settings.assets_path || !settings.markets_path || !settings.fee_path || !settings.data_dir) {
        fprintf(stderr, "config: out of memory\n");
        goto out;
    }
    ret = 0;

out:
    free(assets);
    free(markets);
    free(fee);
    free(data_dir);
    json_free(root);
    return ret;
}
