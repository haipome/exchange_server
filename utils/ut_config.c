/*
 * Reading a JSON configuration file, see ut_config.h.
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdarg.h>
# include <limits.h>
# include <errno.h>
# include <libgen.h>
# include <sys/socket.h>

# include "ut_config.h"
# include "ut_misc.h"

/* see load_cfg_mysql in ut_config.h */
# if __has_include(<librdkafka/rdkafka.h>)
# include "as_kafka.h"
# define HAS_KAFKA
# endif
# if __has_include(<mysql.h>)
# include "as_mysql.h"
# define HAS_MYSQL
# endif
# if __has_include(<hiredis/hiredis.h>)
# include "as_redis.h"
# define HAS_REDIS
# endif

/* the section being read, "svr" say, for the messages: set by the
 * load_cfg_* functions while they read one */
static __thread const char *in_section;

/* why a key is wrong, on stderr: "config: svr.max_pkg_size: required" */
static int fail(const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (in_section)
        fprintf(stderr, "config: %s.%s\n", in_section, msg);
    else
        fprintf(stderr, "config: %s\n", msg);
    return -1;
}

/* the end of the reading of a section, with its result */
static int leave(int ret)
{
    in_section = NULL;
    return ret;
}

json_val *cfg_load_file(const char *path)
{
    json_err err;
    json_val *root = json_parse_file(path, 0, &err);
    if (root == NULL) {
        if (err.line > 0)
            fail("%s: line %zu, column %zu: %s", path, err.line, err.col, err.msg);
        else
            fail("%s: %s (%s)", path, err.msg, strerror(errno));
        return NULL;
    }
    if (!json_is_obj(root) && !json_is_arr(root)) {
        json_free(root);
        fail("%s: not an object or an array", path);
        return NULL;
    }
    return root;
}

/* the value of a key, or NULL if it is missing and may be: then *missing */
static const json_val *get(const json_val *node, const char *key, bool required, bool *missing, int *rc)
{
    const json_val *v = json_obj_get(node, key);
    *missing = false;
    *rc = 0;
    if (v == NULL) {
        if (required)
            *rc = fail("%s: required", key);
        else
            *missing = true;
    }
    return v;
}

int read_cfg_str(const json_val *node, const char *key, char **val, bool required, const char *def)
{
    bool missing;
    int rc;
    const json_val *v = get(node, key, required, &missing, &rc);
    if (rc < 0)
        return rc;
    const char *s;
    if (missing) {
        if (def == NULL) {
            *val = NULL;
            return 0;
        }
        s = def;
    } else {
        if (!json_is_str(v))
            return fail("%s: not a string", key);
        s = json_get_str(v);
    }
    char *copy = strdup(s);
    if (copy == NULL)
        return fail("%s: out of memory", key);
    *val = copy;
    return 0;
}

int read_cfg_bool(const json_val *node, const char *key, bool *val, bool required, bool def)
{
    bool missing;
    int rc;
    const json_val *v = get(node, key, required, &missing, &rc);
    if (rc < 0)
        return rc;
    if (missing) {
        *val = def;
        return 0;
    }
    if (!json_is_bool(v))
        return fail("%s: not true or false", key);
    *val = json_get_bool(v);
    return 0;
}

/* an integer in [min, max] */
static int read_int_range(const json_val *node, const char *key, int64_t *val, bool required,
        int64_t def, int64_t min, int64_t max)
{
    bool missing;
    int rc;
    const json_val *v = get(node, key, required, &missing, &rc);
    if (rc < 0)
        return rc;
    if (missing) {
        *val = def;
        return 0;
    }
    if (!json_is_int(v))
        return fail("%s: not an integer, or out of range", key);
    int64_t n = json_get_int(v);
    if (n < min || n > max)
        return fail("%s: %lld is out of range [%lld, %lld]", key, (long long)n, (long long)min, (long long)max);
    *val = n;
    return 0;
}

int read_cfg_int(const json_val *node, const char *key, int *val, bool required, int def)
{
    int64_t n;
    if (read_int_range(node, key, &n, required, def, INT_MIN, INT_MAX) < 0)
        return -1;
    *val = (int)n;
    return 0;
}

int read_cfg_int64(const json_val *node, const char *key, int64_t *val, bool required, int64_t def)
{
    return read_int_range(node, key, val, required, def, INT64_MIN, INT64_MAX);
}

int read_cfg_uint32(const json_val *node, const char *key, uint32_t *val, bool required, uint32_t def)
{
    int64_t n;
    if (read_int_range(node, key, &n, required, def, 0, UINT32_MAX) < 0)
        return -1;
    *val = (uint32_t)n;
    return 0;
}

int read_cfg_uint64(const json_val *node, const char *key, uint64_t *val, bool required, uint64_t def)
{
    bool missing;
    int rc;
    const json_val *v = get(node, key, required, &missing, &rc);
    if (rc < 0)
        return rc;
    if (missing) {
        *val = def;
        return 0;
    }
    if (!json_is_uint(v))
        return fail("%s: not an integer of 0 or more", key);
    *val = json_get_uint(v);
    return 0;
}

int read_cfg_real(const json_val *node, const char *key, double *val, bool required, double def)
{
    bool missing;
    int rc;
    const json_val *v = get(node, key, required, &missing, &rc);
    if (rc < 0)
        return rc;
    if (missing) {
        *val = def;
        return 0;
    }
    if (!json_is_real(v) && !json_is_int(v) && !json_is_uint(v))
        return fail("%s: not a number", key);
    *val = json_get_real(v);
    return 0;
}

int read_cfg_dec(const json_val *node, const char *key, dec_t *val, int scale, bool required, const char *def)
{
    if (scale < 0 || scale > DEC_MAX_SCALE)
        return fail("%s: %d decimals is not in [0, %d]", key, scale, DEC_MAX_SCALE);
    bool missing;
    int rc;
    const json_val *v = get(node, key, required, &missing, &rc);
    if (rc < 0)
        return rc;
    dec_t d;
    if (missing) {
        if (def == NULL)
            return fail("%s: required", key);
        rc = dec_from_str(&d, def, scale, DEC_ROUND_DOWN);
        if (rc < 0)
            return fail("%s: default \"%s\": %s", key, def, dec_strerror(rc));
        if (rc == 1)
            return fail("%s: default \"%s\": more than %d decimals", key, def, scale);
    } else if (json_is_str(v)) {
        const char *s = json_get_str(v);
        rc = dec_from_strn(&d, s, json_get_len(v), scale, DEC_ROUND_DOWN);
        if (rc < 0)
            return fail("%s: \"%s\": %s", key, s, dec_strerror(rc));
        if (rc == 1)
            return fail("%s: \"%s\": more than %d decimals", key, s, scale);
    } else if (json_is_int(v)) {
        dec_t whole;
        dec_make(&whole, json_get_int(v), 0);
        rc = dec_rescale(&d, whole, scale, DEC_ROUND_DOWN);
        if (rc < 0)
            return fail("%s: %s with %d decimals: %s", key, dec_str(whole, false), scale, dec_strerror(rc));
    } else {
        return fail("%s: not a decimal: write it as a string, as \"0.001\"", key);
    }
    *val = d;
    return 0;
}

/*
 * The log.
 */

int load_cfg_log(const json_val *root, const char *key, nw_log_cfg *cfg, int *levels)
{
    const json_val *node = json_obj_get(root, key);
    if (!json_is_obj(node))
        return fail("%s: required, an object", key);
    in_section = key;

    char *path = NULL, *level_names = NULL, *rotate = NULL;
    int max_file_size, max_file_count, keep, buffer_size;
    bool thread_id;
    ERR_GOTO(read_cfg_str(node, "path", &path, true, NULL), bad);
    ERR_GOTO(read_cfg_str(node, "levels", &level_names, false, "fatal, error"), bad);
    ERR_GOTO(read_cfg_str(node, "rotate", &rotate, false, "day"), bad);
    ERR_GOTO(read_cfg_int(node, "max_file_size", &max_file_size, false, 1000 * 1000 * 1000), bad);
    ERR_GOTO(read_cfg_int(node, "max_file_count", &max_file_count, false, 100), bad);
    ERR_GOTO(read_cfg_int(node, "keep", &keep, false, 7), bad);
    ERR_GOTO(read_cfg_int(node, "buffer_size", &buffer_size, false, 0), bad);
    ERR_GOTO(read_cfg_bool(node, "thread_id", &thread_id, false, false), bad);

    memset(cfg, 0, sizeof(*cfg));
    if (strcasecmp(rotate, "size") == 0)
        cfg->rotate = NW_LOG_ROTATE_BY_SIZE;
    else if (strcasecmp(rotate, "minute") == 0)
        cfg->rotate = NW_LOG_ROTATE_BY_MINUTE;
    else if (strcasecmp(rotate, "hour") == 0)
        cfg->rotate = NW_LOG_ROTATE_BY_HOUR;
    else if (strcasecmp(rotate, "day") == 0)
        cfg->rotate = NW_LOG_ROTATE_BY_DAY;
    else {
        fail("rotate: \"%s\" is none of size, minute, hour, day", rotate);
        goto bad;
    }
    if (max_file_size < 0 || max_file_count < 0 || keep < 0) {
        fail("max_file_size, max_file_count and keep: 0 or more");
        goto bad;
    }
    if (buffer_size != 0 && buffer_size < 64 * 1024) {
        fail("buffer_size: 0 (the default) or at least 64 KB");
        goto bad;
    }
    cfg->path = path;
    cfg->max_file_size = (size_t)max_file_size;
    cfg->max_file_count = max_file_count;
    cfg->keep = keep;
    cfg->buffer_size = (size_t)buffer_size;
    cfg->thread_id = thread_id;
    *levels = nw_log_parse_levels(level_names);
    free(level_names);
    free(rotate);
    return leave(0);

bad:
    free(path);
    free(level_names);
    free(rotate);
    return leave(-1);
}

/* the directory that a file is in, made if it is missing */
static int create_dir_of(const char *path)
{
    char *copy = strdup(path);      /* dirname changes it */
    if (copy == NULL)
        return -1;
    int ret = create_dir(dirname(copy));
    int why = errno;
    free(copy);
    errno = why;
    return ret;
}

int init_log_cfg(nw_log_cfg *cfg, int levels)
{
    if (create_dir_of(cfg->path) < 0)
        return fail("log: can't create the directory of %s: %s", cfg->path, strerror(errno));
    nw_log *log = nw_log_create(cfg);
    if (log == NULL)
        return fail("log: can't open %s: %s", cfg->path, strerror(errno));
    nw_log_default = log;
    __atomic_store_n(&nw_log_levels, levels, __ATOMIC_RELAXED);
    return 0;
}

/*
 * Addresses.
 */

/* a string, or an array of strings: each one to fn */
static int for_each_addr(const json_val *node, const char *key, uint32_t *count,
        int (*fn)(void *arr, uint32_t i, const char *s, const char *key, void *ctx),
        void **arr, size_t elem_size, void *ctx)
{
    const json_val *v = json_obj_get(node, key);
    size_t n;
    if (json_is_str(v))
        n = 1;
    else if (json_is_arr(v) && json_arr_size(v) > 0)
        n = json_arr_size(v);
    else
        return fail("%s: required, an address or an array of them", key);
    if (n > UINT32_MAX)
        return fail("%s: too many", key);

    void *a = calloc(n, elem_size);
    if (a == NULL)
        return fail("%s: out of memory", key);
    for (size_t i = 0; i < n; i++) {
        const json_val *item = json_is_str(v) ? v : json_arr_get(v, i);
        if (!json_is_str(item)) {
            free(a);
            return fail("%s: item %zu is not a string", key, i);
        }
        if (fn(a, (uint32_t)i, json_get_str(item), key, ctx) < 0) {
            free(a);
            return -1;
        }
    }
    *arr = a;
    *count = (uint32_t)n;
    return 0;
}

static int parse_bind(void *arr, uint32_t i, const char *s, const char *key, void *ctx)
{
    (void)ctx;
    nw_svr_bind *b = &((nw_svr_bind *)arr)[i];
    int rc = nw_sock_addr_parse(s, &b->addr, &b->sock_type);
    if (rc < 0)
        return fail("%s: \"%s\" is not an address (%d)", key, s, rc);
    return 0;
}

int read_cfg_binds(const json_val *node, const char *key, uint32_t *count, nw_svr_bind **binds)
{
    return for_each_addr(node, key, count, parse_bind, (void **)binds, sizeof(nw_svr_bind), NULL);
}

/* ctx: the socket type, that of the first address */
static int parse_addr(void *arr, uint32_t i, const char *s, const char *key, void *ctx)
{
    nw_addr *a = &((nw_addr *)arr)[i];
    int *addr_type = ctx;
    int type;
    int rc = nw_sock_addr_parse(s, a, &type);
    if (rc < 0)
        return fail("%s: \"%s\" is not an address (%d)", key, s, rc);
    if (i == 0)
        *addr_type = type;
    else if (type != *addr_type)
        return fail("%s: \"%s\" is not of the type of the first address", key, s);
    return 0;
}

int read_cfg_addrs(const json_val *node, const char *key, uint32_t *count, nw_addr **addrs, int *sock_type)
{
    int type = 0;
    if (for_each_addr(node, key, count, parse_addr, (void **)addrs, sizeof(nw_addr), &type) < 0)
        return -1;
    *sock_type = type;
    return 0;
}

/*
 * Servers and clients.
 */

static const json_val *section(const json_val *root, const char *key)
{
    const json_val *node = json_obj_get(root, key);
    if (!json_is_obj(node)) {
        fail("%s: required, an object", key);
        return NULL;
    }
    return node;
}

int load_cfg_svr(const json_val *root, const char *key, nw_svr_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    ERR_GOTO(read_cfg_binds(node, "bind", &cfg->bind_count, &cfg->binds), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_pkg_size", &cfg->max_pkg_size, true, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "buf_limit", &cfg->buf_limit, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "read_mem", &cfg->read_mem, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "write_mem", &cfg->write_mem, false, 0), bad);
    ERR_GOTO(read_cfg_real(node, "idle_timeout", &cfg->idle_timeout, false, 0), bad);
    ERR_GOTO(read_cfg_bool(node, "reuse_port", &cfg->reuse_port, false, false), bad);
    ERR_GOTO(read_cfg_bool(node, "proxy_protocol", &cfg->proxy_protocol, false, false), bad);
    return leave(0);

bad:
    return leave(-1);
}

int load_cfg_clt(const json_val *root, const char *key, nw_clt_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    ERR_GOTO(read_cfg_addrs(node, "addr", &cfg->addr_count, &cfg->addrs, &cfg->sock_type), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_pkg_size", &cfg->max_pkg_size, true, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "buf_limit", &cfg->buf_limit, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "read_mem", &cfg->read_mem, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "write_mem", &cfg->write_mem, false, 0), bad);
    ERR_GOTO(read_cfg_real(node, "reconnect_timeout", &cfg->reconnect_timeout, false, 0), bad);
    return leave(0);

bad:
    return leave(-1);
}

int load_cfg_rpc_svr(const json_val *root, const char *key, rpc_svr_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    uint64_t queue_limit = 0;
    ERR_GOTO(read_cfg_binds(node, "bind", &cfg->bind_count, &cfg->binds), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_pkg_size", &cfg->max_pkg_size, true, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "buf_limit", &cfg->buf_limit, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "read_mem", &cfg->read_mem, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "write_mem", &cfg->write_mem, false, 0), bad);
    ERR_GOTO(read_cfg_bool(node, "reuse_port", &cfg->reuse_port, false, false), bad);
    ERR_GOTO(read_cfg_bool(node, "proxy_protocol", &cfg->proxy_protocol, false, false), bad);
    ERR_GOTO(read_cfg_real(node, "heartbeat_timeout", &cfg->heartbeat_timeout, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "thread_count", &cfg->thread_count, false, 0), bad);
    ERR_GOTO(read_cfg_uint64(node, "queue_limit", &queue_limit, false, 0), bad);
    cfg->queue_limit = (size_t)queue_limit;
    return leave(0);

bad:
    return leave(-1);
}

int load_cfg_http_svr(const json_val *root, const char *key, nw_http_svr_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    uint64_t queue_limit = 0;
    ERR_GOTO(read_cfg_binds(node, "bind", &cfg->bind_count, &cfg->binds), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_request_size", &cfg->max_request_size, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "buf_limit", &cfg->buf_limit, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "read_mem", &cfg->read_mem, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "write_mem", &cfg->write_mem, false, 0), bad);
    ERR_GOTO(read_cfg_bool(node, "reuse_port", &cfg->reuse_port, false, false), bad);
    ERR_GOTO(read_cfg_bool(node, "proxy_protocol", &cfg->proxy_protocol, false, false), bad);
    ERR_GOTO(read_cfg_real(node, "keep_alive_timeout", &cfg->keep_alive_timeout, false, 0), bad);
    ERR_GOTO(read_cfg_real(node, "request_timeout", &cfg->request_timeout, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "thread_count", &cfg->thread_count, false, 0), bad);
    ERR_GOTO(read_cfg_uint64(node, "queue_limit", &queue_limit, false, 0), bad);
    cfg->queue_limit = (size_t)queue_limit;
    return leave(0);

bad:
    return leave(-1);
}

int load_cfg_ws_svr(const json_val *root, const char *key, nw_ws_svr_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    uint64_t queue_limit = 0;
    ERR_GOTO(read_cfg_binds(node, "bind", &cfg->bind_count, &cfg->binds), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_message_size", &cfg->max_message_size, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "buf_limit", &cfg->buf_limit, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "read_mem", &cfg->read_mem, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "write_mem", &cfg->write_mem, false, 0), bad);
    ERR_GOTO(read_cfg_bool(node, "reuse_port", &cfg->reuse_port, false, false), bad);
    ERR_GOTO(read_cfg_bool(node, "proxy_protocol", &cfg->proxy_protocol, false, false), bad);
    ERR_GOTO(read_cfg_real(node, "idle_timeout", &cfg->idle_timeout, false, 0), bad);
    ERR_GOTO(read_cfg_real(node, "ping_interval", &cfg->ping_interval, false, 0), bad);
    ERR_GOTO(read_cfg_str(node, "protocol", (char **)&cfg->protocol, false, NULL), bad);
    ERR_GOTO(read_cfg_str(node, "origin", (char **)&cfg->origin, false, NULL), bad);
    ERR_GOTO(read_cfg_uint32(node, "thread_count", &cfg->thread_count, false, 0), bad);
    ERR_GOTO(read_cfg_uint64(node, "queue_limit", &queue_limit, false, 0), bad);
    ERR_GOTO(read_cfg_bool(node, "deflate", &cfg->deflate, false, false), bad);
    ERR_GOTO(read_cfg_int(node, "deflate_level", &cfg->deflate_level, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "deflate_min_size", &cfg->deflate_min_size, false, 0), bad);
    cfg->queue_limit = (size_t)queue_limit;
    return leave(0);

bad:
    return leave(-1);
}

int load_cfg_rpc_clt(const json_val *root, const char *key, rpc_clt_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    ERR_GOTO(read_cfg_str(node, "name", (char **)&cfg->name, false, key), bad);
    ERR_GOTO(read_cfg_addrs(node, "addr", &cfg->addr_count, &cfg->addrs, &cfg->sock_type), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_pkg_size", &cfg->max_pkg_size, true, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "buf_limit", &cfg->buf_limit, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "read_mem", &cfg->read_mem, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "write_mem", &cfg->write_mem, false, 0), bad);
    ERR_GOTO(read_cfg_real(node, "reconnect_timeout", &cfg->reconnect_timeout, false, 0), bad);
    ERR_GOTO(read_cfg_real(node, "heartbeat_timeout", &cfg->heartbeat_timeout, false, 0), bad);
    return leave(0);

bad:
    return leave(-1);
}

int load_cfg_rpc_pool(const json_val *root, const char *key, rpc_pool_cfg *cfg)
{
    /* the keys of the clients are in the same section */
    if (load_cfg_rpc_clt(root, key, &cfg->clt) < 0)
        return -1;
    const json_val *node = section(root, key);
    in_section = key;
    ERR_GOTO(read_cfg_uint32(node, "pool_size", &cfg->size, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_pending", &cfg->max_pending, false, 0), bad);
    ERR_GOTO(read_cfg_real(node, "timeout", &cfg->timeout, false, 0), bad);
    return leave(0);

bad:
    return leave(-1);
}

int load_cfg_cli(const json_val *root, const char *key, nw_cli_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    ERR_GOTO(read_cfg_binds(node, "bind", &cfg->bind_count, &cfg->binds), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_line_size", &cfg->max_line_size, false, 0), bad);
    return leave(0);

bad:
    return leave(-1);
}

/*
 * Kafka, MySQL, Redis.
 */

/* the properties of librdkafka: name, value, name, value ... NULL. One more at
 * the end */
static int add_property(const char *const **config, const char *name, const char *value)
{
    size_t count = 0;
    while ((*config)[count] != NULL)
        count++;
    const char **list = realloc((void *)*config, (count + 3) * sizeof(char *));
    if (list == NULL)
        return -1;
    *config = list;
    char *own_name = strdup(name);
    char *own_value = strdup(value);
    if (own_name == NULL || own_value == NULL) {
        free(own_name);
        free(own_value);
        return -1;
    }
    list[count] = own_name;
    list[count + 1] = own_value;
    list[count + 2] = NULL;
    return 0;
}

int kafka_config_default(const char *const **config, const char *name, const char *value)
{
    for (size_t i = 0; (*config)[i] != NULL; i += 2) {
        if (strcmp((*config)[i], name) == 0)
            return 0;
    }
    return add_property(config, name, value);
}

# ifdef HAS_KAFKA

static int read_kafka_config(const json_val *node, const char *const **config)
{
    *config = calloc(1, sizeof(char *));
    if (*config == NULL)
        return -1;
    const json_val *properties = json_obj_get(node, "config");
    if (properties == NULL)
        return 0;
    if (!json_is_obj(properties))
        return fail("config: an object");
    for (size_t i = 0; i < json_obj_size(properties); i++) {
        const char *name = json_obj_key(properties, i);
        const char *value = json_get_str(json_obj_val(properties, i));
        if (value == NULL)
            return fail("config.%s: a string", name);
        if (add_property(config, name, value) < 0)
            return -1;
    }
    return 0;
}

int load_cfg_kafka_producer(const json_val *root, const char *key, struct as_kafka_producer_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    ERR_GOTO(read_cfg_str(node, "brokers", (char **)&cfg->brokers, true, NULL), bad);
    ERR_GOTO(read_cfg_real(node, "flush_timeout", &cfg->flush_timeout, false, 0), bad);
    ERR_GOTO(read_kafka_config(node, &cfg->config), bad);
    return leave(0);

bad:
    return leave(-1);
}

int load_cfg_kafka_consumer(const json_val *root, const char *key, struct as_kafka_consumer_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    ERR_GOTO(read_cfg_str(node, "brokers", (char **)&cfg->brokers, true, NULL), bad);
    ERR_GOTO(read_cfg_str(node, "group", (char **)&cfg->group, false, NULL), bad);
    ERR_GOTO(read_kafka_config(node, &cfg->config), bad);
    return leave(0);

bad:
    return leave(-1);
}

# endif

# ifdef HAS_MYSQL

int load_cfg_mysql(const json_val *root, const char *key, struct as_mysql_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    ERR_GOTO(read_cfg_str(node, "host", (char **)&cfg->host, true, NULL), bad);
    ERR_GOTO(read_cfg_uint32(node, "port", &cfg->port, false, 3306), bad);
    ERR_GOTO(read_cfg_str(node, "user", (char **)&cfg->user, true, NULL), bad);
    ERR_GOTO(read_cfg_str(node, "password", (char **)&cfg->password, false, ""), bad);
    ERR_GOTO(read_cfg_str(node, "database", (char **)&cfg->database, true, NULL), bad);
    ERR_GOTO(read_cfg_uint32(node, "pool_size", &cfg->size, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_waiting", &cfg->max_waiting, false, 0), bad);
    ERR_GOTO(read_cfg_real(node, "timeout", &cfg->timeout, false, 0), bad);
    return leave(0);

bad:
    return leave(-1);
}

# endif

# ifdef HAS_REDIS

int load_cfg_redis(const json_val *root, const char *key, struct as_redis_cfg *cfg)
{
    const json_val *node = section(root, key);
    if (node == NULL)
        return -1;
    in_section = key;
    ERR_GOTO(read_cfg_str(node, "host", (char **)&cfg->host, true, NULL), bad);
    ERR_GOTO(read_cfg_int(node, "port", &cfg->port, false, 6379), bad);
    ERR_GOTO(read_cfg_str(node, "user", (char **)&cfg->user, false, NULL), bad);
    ERR_GOTO(read_cfg_str(node, "password", (char **)&cfg->password, false, NULL), bad);
    ERR_GOTO(read_cfg_int(node, "db", &cfg->db, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "pool_size", &cfg->size, false, 0), bad);
    ERR_GOTO(read_cfg_uint32(node, "max_pending", &cfg->max_pending, false, 0), bad);
    ERR_GOTO(read_cfg_real(node, "timeout", &cfg->timeout, false, 0), bad);
    return leave(0);

bad:
    return leave(-1);
}

# endif
