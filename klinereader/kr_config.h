/*
 * The configuration of the K-line reader, read once at the start.
 */

# ifndef _KR_CONFIG_H_
# define _KR_CONFIG_H_

# include "as_redis.h"
# include "nw_log.h"
# include "rpc_svr.h"

typedef struct kr_settings {
    nw_log_cfg   log;
    int          log_levels;        /* NW_LOG_FATAL | ...: nw_log keeps them apart, see ut_config.h */
    rpc_svr_cfg  svr;
    as_redis_cfg redis;             /* of the pool of each thread */
    uint32_t     trades_max;        /* the last trades of a market that a query may ask for */
    double       kline_cache;       /* seconds that the result of a kline.query is kept, before Redis is asked again */
    double       ticker_cache;      /* seconds that the tickers are kept, before Redis is asked again */
} kr_settings;

extern kr_settings settings;

/* -1 on failure, with the reason on stderr */
int init_config(const char *path);

# endif
