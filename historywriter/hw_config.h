/*
 * The configuration of the history writer, read once at the start.
 */

# ifndef _HW_CONFIG_H_
# define _HW_CONFIG_H_

# include <stdint.h>

# include "as_mysql.h"
# include "nw_log.h"

/* what the engine writes, a topic of Kafka each, and what it is here, a
 * table each: an index into the arrays of them */
typedef enum history_kind {
    HISTORY_ORDER,
    HISTORY_TRADE,
    HISTORY_BALANCE,
    HISTORY_KIND_COUNT,
} history_kind;

typedef struct kafka_cfg {
    char        *brokers;
    char        *group;
    char        *topics[HISTORY_KIND_COUNT];
    const char **config;            /* properties of librdkafka: name, value, ... NULL */
} kafka_cfg;

typedef struct hw_settings {
    nw_log_cfg   log;
    int          log_levels;        /* NW_LOG_FATAL | ...: nw_log keeps them apart, see ut_config.h */
    kafka_cfg    kafka;
    as_mysql_cfg mysql;
    double       flush_interval;    /* seconds a row waits for others at most, before it is sent */
    uint32_t     batch_size;        /* bytes of a statement that is sent at once */
    uint32_t     batch_max;         /* bytes of a statement that fills, at which Kafka is not read on */
} hw_settings;

extern hw_settings settings;

/* -1 on failure, with the reason on stderr */
int init_config(const char *path);

# endif
