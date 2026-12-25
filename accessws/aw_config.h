/*
 * The configuration of accessws, read once at the start.
 */

# ifndef _AW_CONFIG_H_
# define _AW_CONFIG_H_

# include <stdint.h>

# include "nw_log.h"
# include "nw_ws_svr.h"
# include "ut_rpc_pool.h"

/* the numbers of levels of a depth that a client may choose from, at most */
# define DEPTH_LEVELS_COUNT_MAX     8

typedef struct aw_settings {
    nw_log_cfg    log;
    int           log_levels;           /* NW_LOG_FATAL | ...: nw_log keeps them apart, see ut_config.h */
    nw_ws_svr_cfg svr;
    rpc_pool_cfg  matchengine;          /* the depth, and the list of the markets */
    rpc_clt_cfg   depth_notify;         /* the port of the engine that says which depth is new */
    rpc_pool_cfg  klinereader;          /* the tickers */
    char         *kafka_brokers;
    char         *topic_orders;
    char         *topic_trades;
    char         *auth_url;             /* of the web site, to check a token; NULL: nobody can log in */
    double        auth_timeout;
    uint32_t      auth_connections;     /* to the web site, of each worker thread */
    uint32_t      depth_levels[DEPTH_LEVELS_COUNT_MAX];     /* of each side, from few to many */
    uint32_t      depth_levels_count;
    double        trades_interval;      /* seconds that trades and orders are gathered for one message */
    double        ticker_interval;      /* seconds from a look at the tickers to the next */
    uint32_t      max_subscriptions;    /* of a connection */
} aw_settings;

extern aw_settings settings;

/* -1 on failure, with the reason on stderr */
int init_config(const char *path);

# endif
