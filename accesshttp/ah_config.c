/*
 * The configuration of accesshttp.
 */

# include <stdio.h>
# include <stdlib.h>

# include "ah_config.h"
# include "ut_config.h"
# include "ut_misc.h"

/* threads of the server, connections of a thread to a service: more is a
 * mistake */
# define THREAD_COUNT_MAX   256
# define POOL_SIZE_MAX      64

ah_settings settings;

/*
 *     "svr": {
 *         "bind": "tcp@127.0.0.1:8080",     one, or an array of them, required
 *         "thread_count": 4,                worker threads, default 4
 *         "max_request_size": 65536,        bytes, head and body together
 *         "request_timeout": 10,            seconds a client may take to send a request
 *         "keep_alive_timeout": 60          seconds an idle connection is kept
 *     }
 */
static int read_svr(const json_val *root)
{
    const json_val *node = json_obj_get(root, "svr");
    if (!json_is_obj(node)) {
        fprintf(stderr, "config: svr: required, an object\n");
        return -1;
    }
    nw_http_svr_cfg *svr = &settings.svr;
    ERR_RET_LN(read_cfg_binds(node, "bind", &svr->bind_count, &svr->binds));
    ERR_RET_LN(read_cfg_uint32(node, "thread_count", &svr->thread_count, false, 4));
    ERR_RET_LN(read_cfg_uint32(node, "max_request_size", &svr->max_request_size, false, 65536));
    ERR_RET_LN(read_cfg_real(node, "request_timeout", &svr->request_timeout, false, 10));
    ERR_RET_LN(read_cfg_real(node, "keep_alive_timeout", &svr->keep_alive_timeout, false, 60));
    return 0;
}

static int read_service(const json_val *services, const char *name, service_cfg *service)
{
    const json_val *node = json_obj_get(services, name);
    ERR_RET_LN(load_cfg_rpc_clt(services, name, &service->clt));
    ERR_RET_LN(read_cfg_uint32(node, "pool_size", &service->pool_size, false, 1));
    ERR_RET_LN(read_cfg_real(node, "timeout", &service->timeout, false, 5));
    if (service->pool_size < 1 || service->pool_size > POOL_SIZE_MAX) {
        fprintf(stderr, "config: services: %s.pool_size: 1 to %d\n", name, POOL_SIZE_MAX);
        return -1;
    }
    if (service->timeout <= 0) {
        fprintf(stderr, "config: services: %s.timeout: more than 0\n", name);
        return -1;
    }
    return 0;
}

/*
 * The services, by the names the table of methods has (ah_server.c):
 *
 *     "services": {
 *         "matchengine": {
 *             "addr": "tcp@127.0.0.1:7316",     one, or an array of equal ones, required
 *             "max_pkg_size": 4194304,          bytes of the biggest reply, required
 *             "pool_size": 1,                   connections of each thread, default 1
 *             "timeout": 5                      seconds to wait for a reply, default 5
 *         }
 *     }
 *
 * and the other keys of a rpc client, see ut_config.h.
 */
static int read_services(const json_val *root)
{
    const json_val *node = json_obj_get(root, "services");
    if (!json_is_obj(node) || json_obj_size(node) == 0) {
        fprintf(stderr, "config: services: required, an object of them\n");
        return -1;
    }
    size_t count = json_obj_size(node);
    settings.services = calloc(count, sizeof(service_cfg));
    if (settings.services == NULL)
        return -1;
    settings.service_count = (uint32_t)count;
    for (size_t i = 0; i < count; i++)
        ERR_RET_LN(read_service(node, json_obj_key(node, i), &settings.services[i]));
    return 0;
}

static int read_settings(const json_val *root)
{
    ERR_RET_LN(load_cfg_log(root, "log", &settings.log, &settings.log_levels));
    ERR_RET_LN(read_svr(root));
    ERR_RET_LN(read_services(root));
    return 0;
}

static int check_settings(void)
{
    if (settings.svr.thread_count < 1 || settings.svr.thread_count > THREAD_COUNT_MAX) {
        fprintf(stderr, "config: svr.thread_count: 1 to %d\n", THREAD_COUNT_MAX);
        return -1;
    }
    if (settings.svr.request_timeout <= 0 || settings.svr.keep_alive_timeout <= 0) {
        fprintf(stderr, "config: svr.request_timeout and svr.keep_alive_timeout: more than 0\n");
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
