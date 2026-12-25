/*
 * The configuration of the history reader, read once at the start.
 */

# ifndef _HR_CONFIG_H_
# define _HR_CONFIG_H_

# include "as_mysql.h"
# include "nw_log.h"
# include "ut_rpc_svr.h"

typedef struct hr_settings {
    nw_log_cfg   log;
    int          log_levels;        /* NW_LOG_FATAL | ...: nw_log keeps them apart, see ut_config.h */
    rpc_svr_cfg  svr;
    as_mysql_cfg mysql;             /* of the pool of each thread */
} hr_settings;

extern hr_settings settings;

/* -1 on failure, with the reason on stderr */
int init_config(const char *path);

# endif
