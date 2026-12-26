/*
 * The configuration of the K-line writer, read once at the start.
 */

# ifndef _KW_CONFIG_H_
# define _KW_CONFIG_H_

# include "as_kafka.h"
# include "as_redis.h"
# include "nw_log.h"
# include "ut_rpc_svr.h"

typedef struct kw_settings {
    nw_log_cfg   log;
    int          log_levels;        /* NW_LOG_FATAL | ...: nw_log keeps them apart, see ut_config.h */
    as_kafka_consumer_cfg kafka;
    as_redis_cfg redis;
    rpc_svr_cfg  ticker_notify;     /* the port that the tickers are pushed on */
    double       flush_interval;    /* seconds from one time that the tickers are pushed, and Redis is written, to the next */
    uint32_t     trades_max;        /* the last trades of a market that Redis keeps */
    double       ack_delay;         /* seconds what is in Redis waits for its ack: what Redis may lose */
} kw_settings;

extern kw_settings settings;

/* -1 on failure, with the reason on stderr */
int init_config(const char *path);

# endif
