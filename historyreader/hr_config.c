/*
 * The configuration of the history reader.
 */

# include <stdio.h>

# include "hr_config.h"
# include "ut_config.h"
# include "ut_misc.h"

hr_settings settings;

/*
 *     "mysql": {
 *         "host": "127.0.0.1",        required; a replica
 *         "port": 3306,
 *         "user": "history",          required
 *         "password": "",
 *         "database": "history",      required
 *         "pool_size": 4,             connections of each thread
 *         "max_waiting": 1000,        queries of a thread that may wait for one: more are refused
 *         "timeout": 3                seconds a query may take, the wait included
 *     }
 */
static int read_mysql(const json_val *root)
{
    const json_val *node = json_obj_get(root, "mysql");
    if (!json_is_obj(node)) {
        fprintf(stderr, "config: mysql: required, an object\n");
        return -1;
    }
    as_mysql_cfg *mysql = &settings.mysql;
    ERR_RET_LN(read_cfg_str(node, "host", (char **)&mysql->host, true, NULL));
    ERR_RET_LN(read_cfg_uint32(node, "port", &mysql->port, false, 3306));
    ERR_RET_LN(read_cfg_str(node, "user", (char **)&mysql->user, true, NULL));
    ERR_RET_LN(read_cfg_str(node, "password", (char **)&mysql->password, false, ""));
    ERR_RET_LN(read_cfg_str(node, "database", (char **)&mysql->database, true, NULL));
    ERR_RET_LN(read_cfg_uint32(node, "pool_size", &mysql->size, false, 4));
    ERR_RET_LN(read_cfg_uint32(node, "max_waiting", &mysql->max_waiting, false, 1000));
    ERR_RET_LN(read_cfg_real(node, "timeout", &mysql->timeout, false, 3));
    return 0;
}

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(load_cfg_rpc_svr(root, "svr", &settings.svr));
    ERR_RET_LN(read_mysql(root));
    return 0;
}

static int check_settings(void)
{
    /* 0 is no worker threads, which the pools of MySQL are made on (hr_server.c) */
    if (settings.svr.thread_count == 0) {
        fprintf(stderr, "config: svr.thread_count: at least 1\n");
        return -1;
    }
    if (settings.mysql.timeout <= 0) {
        fprintf(stderr, "config: mysql.timeout: more than 0\n");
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
