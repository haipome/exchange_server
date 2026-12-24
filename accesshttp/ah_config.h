/*
 * The configuration of accesshttp, read once at the start.
 */

# ifndef _AH_CONFIG_H_
# define _AH_CONFIG_H_

# include <stdint.h>

# include "nw_http_svr.h"
# include "nw_log.h"
# include "ut_rpc_clt.h"

/* a service behind accesshttp */
typedef struct service_cfg {
    rpc_clt_cfg     clt;            /* clt.name is the name of the service */
    uint32_t        pool_size;      /* connections to it, of each thread */
    double          timeout;        /* seconds a reply of it is waited for */
} service_cfg;

typedef struct ah_settings {
    nw_log_cfg      log;
    int             log_levels;     /* NW_LOG_FATAL | ...: nw_log keeps them apart, see ut_config.h */
    nw_http_svr_cfg svr;
    service_cfg    *services;
    uint32_t        service_count;
} ah_settings;

extern ah_settings settings;

/* -1 on failure, with the reason on stderr */
int init_config(const char *path);

# endif
