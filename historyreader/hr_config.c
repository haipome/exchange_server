/*
 * The configuration of the history reader.
 */

# include <stdio.h>

# include "hr_config.h"
# include "ut_config.h"
# include "ut_misc.h"

hr_settings settings;

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(load_cfg_rpc_svr(root, "svr", &settings.svr));
    ERR_RET_LN(load_cfg_mysql(root, "mysql", &settings.mysql));
    return 0;
}

static int check_settings(void)
{
    /* 0 is no worker threads, which the pools of MySQL are made on (hr_server.c) */
    if (settings.svr.thread_count == 0) {
        fprintf(stderr, "config: svr.thread_count: at least 1\n");
        return -1;
    }
    if (settings.mysql.timeout < 0) {
        fprintf(stderr, "config: mysql.timeout: less than 0\n");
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
