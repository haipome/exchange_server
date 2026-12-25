/*
 * The configuration of the history writer.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "hw_config.h"
# include "ut_config.h"
# include "ut_misc.h"

/* a statement runs for each table at once, on a connection each */
# define MYSQL_POOL_SIZE    HISTORY_KIND_COUNT

hw_settings settings;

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
 *         "group": "historywriter",
 *         "topics": { "orders": "orders", "trades": "trades", "balances": "balances" },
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
    ERR_RET_LN(read_cfg_str(node, "group", &settings.kafka.group, false, "historywriter"));

    const json_val *topics = json_obj_get(node, "topics");
    if (topics != NULL && !json_is_obj(topics)) {
        fprintf(stderr, "config: kafka.topics: an object\n");
        return -1;
    }
    char **names = settings.kafka.topics;
    ERR_RET_LN(read_cfg_str(topics, "orders", &names[HISTORY_ORDER], false, "orders"));
    ERR_RET_LN(read_cfg_str(topics, "trades", &names[HISTORY_TRADE], false, "trades"));
    ERR_RET_LN(read_cfg_str(topics, "balances", &names[HISTORY_BALANCE], false, "balances"));

    const json_val *config = json_obj_get(node, "config");
    if (config != NULL && !json_is_obj(config)) {
        fprintf(stderr, "config: kafka.config: an object\n");
        return -1;
    }
    ERR_RET_LN(read_kafka_config(config));
    return 0;
}

/*
 *     "mysql": {
 *         "host": "127.0.0.1",        required; the primary
 *         "port": 3306,
 *         "user": "history",          required
 *         "password": "",
 *         "database": "history",      required
 *         "timeout": 30               seconds a statement may take
 *     }
 */
static int read_mysql(const json_val *root)
{
    const json_val *node = json_obj_get(root, "mysql");
    if (!json_is_obj(node)) {
        fprintf(stderr, "config: mysql: required, an object\n");
        return -1;
    }
    as_mysql_cfg *mysql = &settings.mysql;
    ERR_RET_LN(read_cfg_str(node, "host", (char **)&mysql->host, true, NULL));
    ERR_RET_LN(read_cfg_uint32(node, "port", &mysql->port, false, 3306));
    ERR_RET_LN(read_cfg_str(node, "user", (char **)&mysql->user, true, NULL));
    ERR_RET_LN(read_cfg_str(node, "password", (char **)&mysql->password, false, ""));
    ERR_RET_LN(read_cfg_str(node, "database", (char **)&mysql->database, true, NULL));
    ERR_RET_LN(read_cfg_real(node, "timeout", &mysql->timeout, false, 30));
    mysql->size = MYSQL_POOL_SIZE;
    return 0;
}

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(read_kafka(root));
    ERR_RET_LN(read_mysql(root));
    ERR_RET_LN(read_cfg_real(root, "flush_interval", &settings.flush_interval, false, 0.5));
    ERR_RET_LN(read_cfg_uint32(root, "batch_size", &settings.batch_size, false, 1 << 20));
    ERR_RET_LN(read_cfg_uint32(root, "batch_max", &settings.batch_max, false, 8 << 20));
    return 0;
}

static int check_settings(void)
{
    if (settings.mysql.timeout <= 0) {
        fprintf(stderr, "config: mysql.timeout: more than 0\n");
        return -1;
    }
    if (settings.flush_interval <= 0) {
        fprintf(stderr, "config: flush_interval: more than 0\n");
        return -1;
    }
    if (settings.batch_size == 0 || settings.batch_max < settings.batch_size) {
        fprintf(stderr, "config: batch_size: more than 0, and at most batch_max\n");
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
