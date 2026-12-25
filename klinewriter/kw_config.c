/*
 * The configuration of the K-line writer.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "kw_config.h"
# include "ut_config.h"
# include "ut_misc.h"

kw_settings settings;

/* the properties of librdkafka: ours, then those of the file (node may be
 * NULL), which go over ours */
static int read_kafka_config(const json_val *node)
{
    size_t count = 0;
    if (node != NULL)
        count = json_obj_size(node);
    const char **config = calloc(2 + count * 2 + 1, sizeof(char *));
    if (config == NULL)
        return -1;
    settings.kafka.config = config;
    /* a group that has read nothing yet starts with the oldest message: with
     * the newest, the default, what came before it would be missing */
    config[0] = "auto.offset.reset";
    config[1] = "earliest";
    for (size_t i = 0; i < count; i++) {
        const char *value = json_get_str(json_obj_val(node, i));
        if (value == NULL) {
            fprintf(stderr, "config: kafka.config.%s: a string\n", json_obj_key(node, i));
            return -1;
        }
        config[2 + i * 2] = strdup(json_obj_key(node, i));
        config[2 + i * 2 + 1] = strdup(value);
        if (config[2 + i * 2] == NULL || config[2 + i * 2 + 1] == NULL)
            return -1;
    }
    return 0;
}

/*
 *     "kafka": {
 *         "brokers": "10.0.0.1:9092,10.0.0.2:9092",     required
 *         "group": "klinewriter",
 *         "topic": "trades",
 *         "config": { "session.timeout.ms": "10000", ... }  more of librdkafka
 *     }
 */
static int read_kafka(const json_val *root)
{
    const json_val *node = json_obj_get(root, "kafka");
    if (!json_is_obj(node)) {
        fprintf(stderr, "config: kafka: required, an object\n");
        return -1;
    }
    ERR_RET_LN(read_cfg_str(node, "brokers", &settings.kafka.brokers, true, NULL));
    ERR_RET_LN(read_cfg_str(node, "group", &settings.kafka.group, false, "klinewriter"));
    ERR_RET_LN(read_cfg_str(node, "topic", &settings.kafka.topic, false, "trades"));

    const json_val *config = json_obj_get(node, "config");
    if (config != NULL && !json_is_obj(config)) {
        fprintf(stderr, "config: kafka.config: an object\n");
        return -1;
    }
    ERR_RET_LN(read_kafka_config(config));
    return 0;
}

/*
 *     "redis": {
 *         "host": "127.0.0.1",        required; the primary
 *         "port": 6379,
 *         "password": "",             none by default
 *         "db": 0,
 *         "timeout": 5                seconds a write may take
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
    ERR_RET_LN(read_cfg_real(node, "timeout", &redis->timeout, false, 5));
    /* one write at a time */
    redis->size = 1;
    return 0;
}

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(read_kafka(root));
    ERR_RET_LN(read_redis(root));
    ERR_RET_LN(read_cfg_real(root, "flush_interval", &settings.flush_interval, false, 1));
    ERR_RET_LN(read_cfg_real(root, "ack_delay", &settings.ack_delay, false, 120));
    return 0;
}

static int check_settings(void)
{
    if (settings.redis.timeout <= 0) {
        fprintf(stderr, "config: redis.timeout: more than 0\n");
        return -1;
    }
    if (settings.flush_interval <= 0) {
        fprintf(stderr, "config: flush_interval: more than 0\n");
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
