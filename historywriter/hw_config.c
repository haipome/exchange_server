/*
 * The configuration of the history writer.
 */

# include <stdio.h>

# include "hw_config.h"
# include "ut_config.h"
# include "ut_misc.h"

/* a statement runs for each table at once, on a connection each */
# define MYSQL_POOL_SIZE    HISTORY_KIND_COUNT

hw_settings settings;

static int read_kafka(const json_val *root)
{
    ERR_RET_LN(load_cfg_kafka(root, "kafka", &settings.kafka));
    /* without a group nothing would be remembered of what was read */
    if (settings.kafka.group == NULL) {
        fprintf(stderr, "config: kafka.group: required\n");
        return -1;
    }
    /* a group that has read nothing yet starts with the oldest message: with
     * the newest, the default, what came before it would be missing */
    ERR_RET_LN(kafka_cfg_default(&settings.kafka, "auto.offset.reset", "earliest"));
    settings.topics[HISTORY_ORDER] = settings.kafka.topic_orders;
    settings.topics[HISTORY_TRADE] = settings.kafka.topic_trades;
    settings.topics[HISTORY_BALANCE] = settings.kafka.topic_balances;
    return 0;
}

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(read_kafka(root));
    ERR_RET_LN(load_cfg_mysql(root, "mysql", &settings.mysql));
    settings.mysql.size = MYSQL_POOL_SIZE;
    ERR_RET_LN(read_cfg_real(root, "flush_interval", &settings.flush_interval, false, 0.5));
    ERR_RET_LN(read_cfg_uint32(root, "batch_size", &settings.batch_size, false, 1 << 20));
    ERR_RET_LN(read_cfg_uint32(root, "batch_max", &settings.batch_max, false, 8 << 20));
    return 0;
}

static int check_settings(void)
{
    if (settings.mysql.timeout < 0) {
        fprintf(stderr, "config: mysql.timeout: less than 0\n");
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
