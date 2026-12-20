/*
 * matchengine: the start, the timers and the stop.
 *
 *     matchengine <config.json>
 *
 * Run by systemd: it restarts it, SIGTERM stops it in order (the binlog of
 * every request done is written before it exits).
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <inttypes.h>
# include <signal.h>
# include <libgen.h>
# include <unistd.h>
# include <sys/wait.h>

# include "me_config.h"
# include "ut_rwlock.h"
# include "ut_rpc.h"
# include "me_asset.h"
# include "me_balance.h"
# include "me_binlog.h"
# include "me_cli.h"
# include "me_depth.h"
# include "me_fee.h"
# include "me_funds.h"
# include "me_market.h"
# include "me_message.h"
# include "me_order.h"
# include "me_server.h"
# include "me_snapshot.h"
# include "me_writer.h"
# include "me_reader.h"
# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_log.h"
# include "ut_misc.h"

static nw_timer tick_timer;            /* every binlog_flush_interval_ms: on_tick */
static nw_timer expire_timer;

/* refuse changes while the binlog or the output is behind, see me_server.h.
 * Every tick (on_tick), idle or not. The output: step 3 of the four at the top
 * of me_message.c */
static void check_load(void)
{
    uint64_t given = __atomic_load_n(&binlog_index, __ATOMIC_SEQ_CST);
    uint64_t lag = given - binlog_written();
    size_t used = message_queue_used();
    size_t limit = (size_t)settings.message_queue / 100 * MESSAGE_QUEUE_REFUSE_PCT;
    char why[128];
    bool refuse = false;
    if (lag > settings.binlog_max_lag) {
        snprintf(why, sizeof(why), "the binlog is %"PRIu64" records behind", lag);
        refuse = true;
    } else if (used > limit) {
        snprintf(why, sizeof(why), "the queue of the output is %zu bytes full", used);
        refuse = true;
    } else {
        why[0] = '\0';
    }
    server_refuse_changes(refuse, why);
}

/* the tick of the main thread, every binlog_flush_interval_ms: first the
 * load (check_load), then a round of the binlog if a record waits for it */
static void on_tick(nw_timer *t, void *privdata)
{
    check_load();
    /* every number given is written: no record to hand over, and no reply
     * waits (one waits for a number given), so no thread is woken up. The
     * next record given makes the two differ, and the next tick flushes */
    if (__atomic_load_n(&binlog_index, __ATOMIC_SEQ_CST) == binlog_written())
        return;
    writer_flush_round(false);
}

static void on_expire(nw_timer *t, void *privdata)
{
    funds_expire(nw_loop_now() - settings.update_keep_days * 86400.0);
}

static void on_signal(int signum, void *privdata)
{
    log_info("signal %d: stopping", signum);
    nw_loop_break();
}

/* a start that can't go on: said in the log, which is written out */
static int fail(const char *what)
{
    log_fatal("%s", what);
    nw_log_flush();
    return EXIT_FAILURE;
}

static int init_log(void)
{
    char *copy = strdup(settings.log.path);
    int ret = create_dir(dirname(copy));
    free(copy);
    if (ret < 0) {
        fprintf(stderr, "log: can't create its directory\n");
        return -1;
    }
    if (init_log_cfg(&settings.log, settings.log_levels) < 0)
        return -1;      /* said on stderr */
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <config.json>\n", argv[0]);
        return EXIT_FAILURE;
    }
    /* no log yet: these two say why on stderr */
    if (init_config(argv[1]) < 0)
        return EXIT_FAILURE;
    if (init_log() < 0)
        return EXIT_FAILURE;
    /* a write to a stderr that is a pipe whose reader is gone fails
     * (EPIPE), it does not end the process: the line of the crash handler
     * included, which would end it there, before the stack is written.
     * asnw and librdkafka send with MSG_NOSIGNAL on their sockets */
    signal(SIGPIPE, SIG_IGN);
    /* a crash writes out the logs and its stack before the process ends.
     * Not under a sanitizer: the handler would take the place of its own,
     * and its report of the fault would be lost. A crash on a thread of
     * librdkafka, which blocks the signals of a fault, is not caught */
# if !defined(ME_SANITIZER)
    if (nw_log_catch_crashes(nw_log_default, NULL) < 0)
        return fail("the handlers of a crash can't be set");
# endif
    rwlock_set_spin((uint32_t)settings.lock_spin_us * 1000);
    /* before any thread sends: inside the network of the exchange TCP's own
     * check is enough, the crc32 of every packet costs both sides */
    rpc_set_checksum(settings.rpc_checksum);
    log_vip("matchengine starting");
    log_info("config %s: data %s, %d shared writers, %d readers, %u IO threads, binlog every %d ms%s, "
            "at most %"PRIu64" records behind, a snapshot every %d s", argv[1], settings.data_dir, settings.writer_num,
            settings.reader_num, settings.svr.thread_count, settings.binlog_flush_interval_ms,
            settings.binlog_fsync ? " with fdatasync" : "", settings.binlog_max_lag, settings.snapshot_interval);

    if (init_asset(settings.assets_path) < 0)
        return fail("assets: see stderr");
    if (init_market(settings.markets_path) < 0)
        return fail("markets: see stderr");
    if (init_fee(settings.fee_path) < 0)
        return fail("fees: see stderr");
    if (init_balance() < 0)
        return fail("balances: out of memory");
    if (init_order() < 0)
        return fail("orders: out of memory");
    if (init_funds() < 0)
        return fail("business ids: out of memory");
    nw_loop_init();

    if (restore_state() < 0)
        return fail("the state can't be restored");
    if (init_message() < 0)
        return fail("the output can't be started");
    if (init_binlog() < 0)
        return fail("the binlog can't be started");
    if (init_writer() < 0)
        return fail("the writers can't be started");
    if (init_reader() < 0)
        return fail("the readers can't be started");
    if (init_snapshot() < 0)
        return fail("the snapshots can't be started");
    if (init_depth() < 0)
        return fail("the depth can't be started");
    if (init_server() < 0)
        return fail("rpc can't listen");
    if (init_cli() < 0)
        return fail("cli can't listen");

    nw_timer_set(&tick_timer, settings.binlog_flush_interval_ms / 1000.0, true, on_tick, NULL);
    nw_timer_start(&tick_timer);
    nw_timer_set(&expire_timer, 3600, true, on_expire, NULL);
    nw_timer_start(&expire_timer);
    nw_loop_signal(SIGTERM, on_signal, NULL);
    nw_loop_signal(SIGINT, on_signal, NULL);
    on_expire(NULL, NULL);

    log_vip("matchengine started: %zu assets, %zu markets, %d writers, %d readers",
            asset_count(), market_count(), writer_count(), settings.reader_num);
    nw_loop_run();

    /* the stop: no new request; what is queued is done; the last binlog
     * round written; then the output and the server */
    log_info("stop: no more requests are taken");
    stop_server();              /* every request taken is in a queue: the final round comes after */
    fini_cli();
    fini_depth();
    log_info("stop: the final round of the binlog");
    writer_flush_round(true);
    fini_reader();
    fini_writer();
    log_info("stop: the writers are done, %"PRIu64" records given", __atomic_load_n(&binlog_index, __ATOMIC_SEQ_CST));
    fini_binlog();
    fini_message();
    fini_server();
    log_info("stop: waiting for a snapshot being written, if any");
    while (waitpid(-1, NULL, 0) > 0)
        ;                       /* a snapshot being written */
    log_vip("matchengine stopped");
    nw_log_release(nw_log_default);
    return EXIT_SUCCESS;
}
