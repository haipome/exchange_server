/*
 * The main configuration, see me_config.h.
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <libgen.h>
# include <limits.h>

# include "me_config.h"

me_settings settings;

/* a path given in the configuration: as it is if absolute, else relative
 * to the directory of the configuration file */
static char *resolve(const char *dir, const char *path)
{
    if (path[0] == '/')
        return strdup(path);
    char *full = NULL;
    if (asprintf(&full, "%s/%s", dir, path) < 0)
        return NULL;
    return full;
}

static int check_fee(const char *key, dec_t fee)
{
    dec_t one = DEC_INIT(1, 0);
    if (dec_sign(fee) < 0 || dec_cmp(fee, one) >= 0) {
        fprintf(stderr, "config: %s: %s is not in [0, 1)\n", key, dec_str(fee));
        return -1;
    }
    return 0;
}

/* every setting of the file, and the names of the other files; -1 with
 * cfg_error at the first that is wrong */
static int read_settings(const json_val *root, char **assets, char **markets, char **fee, char **data_dir,
        char **message_dir)
{
    if (load_cfg_log(root, "log", &settings.log) < 0)
        return -1;
    if (load_cfg_rpc_svr(root, "svr", &settings.svr) < 0)
        return -1;
    if (load_cfg_cli(root, "cli", &settings.cli) < 0)
        return -1;
    if (read_cfg_int(root, "writer_num", &settings.writer_num, false, 4) < 0)
        return -1;
    if (read_cfg_int(root, "reader_num", &settings.reader_num, false, 2) < 0)
        return -1;
    if (read_cfg_uint32(root, "writer_queue", &settings.writer_queue, false, 4 << 20) < 0)
        return -1;
    if (read_cfg_int(root, "lock_spin_us", &settings.lock_spin_us, false, 20) < 0)
        return -1;
    if (read_cfg_int(root, "worker_spin_us", &settings.worker_spin_us, false, 0) < 0)
        return -1;
    if (read_cfg_bool(root, "rpc_checksum", &settings.rpc_checksum, false, false) < 0)
        return -1;
    if (read_cfg_int(root, "depth_refresh_ms", &settings.depth_refresh_ms, false, 5) < 0)
        return -1;
    if (read_cfg_int(root, "depth_max_orders", &settings.depth_max_orders, false, 10000) < 0)
        return -1;
    if (read_cfg_str(root, "assets", assets, false, "assets.json") < 0)
        return -1;
    if (read_cfg_str(root, "markets", markets, false, "markets.json") < 0)
        return -1;
    if (read_cfg_str(root, "fee", fee, false, "fee.json") < 0)
        return -1;
    if (read_cfg_dec(root, "default_taker_fee", &settings.default_taker_fee, true, NULL) < 0)
        return -1;
    if (read_cfg_dec(root, "default_maker_fee", &settings.default_maker_fee, true, NULL) < 0)
        return -1;
    if (read_cfg_str(root, "data_dir", data_dir, true, NULL) < 0)
        return -1;
    if (read_cfg_real(root, "binlog_flush_interval", &settings.binlog_flush_interval, false, 0.05) < 0)
        return -1;
    if (read_cfg_bool(root, "binlog_fsync", &settings.binlog_fsync, false, false) < 0)
        return -1;
    if (read_cfg_uint64(root, "binlog_file_size", &settings.binlog_file_size, false, 1ULL << 30) < 0)
        return -1;
    if (read_cfg_int(root, "snapshot_interval", &settings.snapshot_interval, false, 3600) < 0)
        return -1;
    if (read_cfg_int(root, "snapshot_keep", &settings.snapshot_keep, false, 3) < 0)
        return -1;
    if (read_cfg_int(root, "update_keep_days", &settings.update_keep_days, false, 7) < 0)
        return -1;
    if (read_cfg_str(root, "message_dir", message_dir, false, NULL) < 0)
        return -1;
    if (read_cfg_int(root, "message_keep_days", &settings.message_keep_days, false, 3) < 0)
        return -1;
    return 0;
}

int init_config(const char *path)
{
    json_val *root = cfg_load_file(path);
    if (root == NULL) {
        fprintf(stderr, "config: %s\n", cfg_error());
        return -1;
    }

    char *copy = strdup(path);
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", dirname(copy));
    free(copy);

    char *assets = NULL, *markets = NULL, *fee = NULL, *data_dir = NULL, *message_dir = NULL;
    int ret = -1;
    if (read_settings(root, &assets, &markets, &fee, &data_dir, &message_dir) < 0) {
        fprintf(stderr, "config: %s\n", cfg_error());
        goto out;
    }

    if (settings.writer_num < 1 || settings.writer_num > 256 || settings.reader_num < 1 || settings.reader_num > 256) {
        fprintf(stderr, "config: writer_num and reader_num are 1 to 256\n");
        goto out;
    }
    if (settings.lock_spin_us < 0 || settings.lock_spin_us > 10000 ||
            settings.worker_spin_us < 0 || settings.worker_spin_us > 1000000) {
        fprintf(stderr, "config: lock_spin_us is 0 to 10000, worker_spin_us 0 to 1000000\n");
        goto out;
    }
    if (settings.depth_refresh_ms < 0 || settings.depth_refresh_ms > 10000 ||
            settings.depth_max_orders < 100 || settings.depth_max_orders > 1000000) {
        fprintf(stderr, "config: depth_refresh_ms is 0 to 10000, depth_max_orders 100 to 1000000\n");
        goto out;
    }
    if (settings.svr.thread_count == 0) {
        fprintf(stderr, "config: svr.thread_count: at least 1, the IO threads\n");
        goto out;
    }
    if (settings.binlog_flush_interval <= 0 || settings.snapshot_interval < 10 || settings.snapshot_keep < 1 ||
            settings.update_keep_days < 1 || settings.message_keep_days < 1) {
        fprintf(stderr, "config: binlog_flush_interval, snapshot_interval (>= 10), snapshot_keep, "
                "update_keep_days and message_keep_days must be positive\n");
        goto out;
    }
    if (check_fee("default_taker_fee", settings.default_taker_fee) < 0)
        goto out;
    if (check_fee("default_maker_fee", settings.default_maker_fee) < 0)
        goto out;

    settings.assets_path = resolve(dir, assets);
    settings.markets_path = resolve(dir, markets);
    settings.fee_path = resolve(dir, fee);
    settings.data_dir = resolve(dir, data_dir);
    if (message_dir) {
        settings.message_dir = resolve(dir, message_dir);
    } else if (asprintf(&settings.message_dir, "%s/message", settings.data_dir) < 0) {
        settings.message_dir = NULL;
    }
    if (!settings.assets_path || !settings.markets_path || !settings.fee_path || !settings.data_dir || !settings.message_dir) {
        fprintf(stderr, "config: out of memory\n");
        goto out;
    }
    ret = 0;

out:
    free(assets);
    free(markets);
    free(fee);
    free(data_dir);
    free(message_dir);
    json_free(root);
    return ret;
}
