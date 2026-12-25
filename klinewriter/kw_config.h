/*
 * The configuration of the K-line writer, read once at the start.
 */

# ifndef _KW_CONFIG_H_
# define _KW_CONFIG_H_

# include "as_redis.h"
# include "nw_log.h"

typedef struct kafka_cfg {
    char        *brokers;
    char        *group;
    char        *topic;
    const char **config;            /* properties of librdkafka: name, value, ... NULL */
} kafka_cfg;

typedef struct kw_settings {
    nw_log_cfg   log;
    int          log_levels;        /* NW_LOG_FATAL | ...: nw_log keeps them apart, see ut_config.h */
    kafka_cfg    kafka;
    as_redis_cfg redis;
    double       flush_interval;    /* seconds from a write to Redis to the next */
    double       ack_delay;         /* seconds what is in Redis waits for its ack: what Redis may lose */
} kw_settings;

extern kw_settings settings;

/* -1 on failure, with the reason on stderr */
int init_config(const char *path);

# endif
