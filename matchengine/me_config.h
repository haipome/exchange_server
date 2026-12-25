/*
 * The main configuration of matchengine, read once at the start.
 */

# ifndef _ME_CONFIG_H_
# define _ME_CONFIG_H_

# include <stdbool.h>
# include <stdint.h>

# include "ut_config.h"
# include "ut_dec.h"

/* the decimals of a fee rate: config.json and fee.json give at most so many */
# define FEE_PREC   8

/* the decimals of market_order_protect */
# define PROTECT_PREC   4

/* writer threads in all: one for each writer group and writer_num shared ones */
# define ME_WRITER_MAX  256

/* where the output goes: Kafka (me_message.c) */
typedef struct kafka_cfg {
    bool         enable;            /* false: no Kafka, the messages are dropped (for tests) */
    char        *brokers;           /* "host1:9092,host2:9092", required if enabled */
    char        *topic_orders;
    char        *topic_trades;
    char        *topic_balances;
    double       flush_timeout;     /* seconds the stop waits for what is not written yet */
    const char **config;            /* more properties of librdkafka: name, value, ... NULL */
} kafka_cfg;

typedef struct me_settings {
    nw_log_cfg      log;
    int             log_levels;     /* NW_LOG_FATAL | ...: nw_log keeps them apart, see ut_config.h */
    rpc_svr_cfg     svr;
    nw_cli_cfg      cli;
    rpc_svr_cfg     depth_notify;       /* tells of new depth snapshots, on the depth thread: no thread_count */

    int             writer_num;         /* shared writer threads: the markets of no writer group, and asset.update */
    int             reader_num;
    uint32_t        worker_queue;       /* bytes of the queue of each writer and reader thread */
    int             lock_spin_us;       /* a thread spins this long on a taken lock (market, balances, business ids), then sleeps */
    int             worker_spin_us;     /* a writer or reader looks at its empty queue this long, then sleeps */
    bool            rpc_checksum;       /* replies carry a crc32 (requests are checked when they carry one) */
    int             balance_notify_interval_ms; /* the balances that changed are told this often; 0: never */
    int             depth_interval_ms;  /* the depth of a market whose book changed is made again this often */
    int             depth_max_orders;   /* orders of a side a depth snapshot is made of, at most */

    /* the other files, relative to the directory of the main one */
    char           *assets_path;
    char           *markets_path;
    char           *fee_path;

    dec_t           default_taker_fee;
    dec_t           default_maker_fee;
    dec_t           market_order_protect;   /* the default of a market's: how far from the best price a market order goes, 0.05 for 5% */

    char           *data_dir;           /* binlog/ and snapshot/ below it */
    int             binlog_flush_interval_ms;  /* ms: replies wait for the binlog, half of it on average */
    uint64_t        binlog_max_lag;     /* records given and not written yet past which changes are refused (busy) */
    bool            binlog_fsync;
    uint64_t        binlog_file_size;   /* a new file from this size on */
    int             snapshot_interval;  /* seconds */
    int             snapshot_keep;      /* snapshots kept */
    int             update_keep_days;   /* business ids remembered */
    int             finished_keep_seconds;  /* how long a market keeps its finished orders */
    int             finished_keep_max;      /* the most it keeps; 0: none are kept */

    kafka_cfg       kafka;              /* the output: orders, trades, balances */
    uint32_t        message_queue;      /* bytes of the output not yet with Kafka; changes are refused (busy) past MESSAGE_QUEUE_REFUSE_PCT */
} me_settings;

extern me_settings settings;

/* read the main file and resolve the paths of the others. -1 on failure,
 * with the reason on stderr */
int init_config(const char *path);

/* a market_order_protect in (0, 1); -1 if not, said on stderr after where
 * ("config: market_order_protect") */
int config_check_protect(const char *where, dec_t protect);

# endif
