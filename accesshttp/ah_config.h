/*
 * The configuration of accesshttp, read once at the start.
 */

# ifndef _AH_CONFIG_H_
# define _AH_CONFIG_H_

# include <stdint.h>

# include "nw_http_svr.h"
# include "nw_log.h"
# include "ut_rpc_pool.h"

typedef struct ah_settings {
    nw_log_cfg      log;
    int             log_levels;     /* NW_LOG_FATAL | ...: nw_log keeps them apart, see ut_config.h */
    nw_http_svr_cfg svr;
    rpc_pool_cfg   *services;       /* clt.name is the name of the service. A thread has a pool to each */
    uint32_t        service_count;
} ah_settings;

extern ah_settings settings;

/* -1 on failure, with the reason on stderr */
int init_config(const char *path);

# endif
