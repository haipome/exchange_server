/*
 * The K-line reader: the bars, the ticker and the last trades of a market,
 * from Redis, over rpc.
 *
 *     klinereader <config.json>
 *
 * See doc/kline_design.md. It has no state: any number of them may run.
 */

# include <signal.h>
# include <stdio.h>
# include <stdlib.h>

# include "kr_config.h"
# include "kr_server.h"
# include "nw_log.h"
# include "nw_loop.h"
# include "ut_config.h"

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

int main(int argc, char *argv[])
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <config.json>\n", argv[0]);
        return EXIT_FAILURE;
    }
    /* no log yet: these two say why on stderr */
    if (init_config(argv[1]) < 0)
        return EXIT_FAILURE;
    if (init_log_cfg(&settings.log, settings.log_levels) < 0)
        return EXIT_FAILURE;
    /* a write to a stderr whose reader is gone fails, it does not end the
     * process: the line of the crash handler included */
    signal(SIGPIPE, SIG_IGN);
    /* a crash writes out the log and its stack before the process ends. Not
     * under a sanitizer, whose own report would be lost */
# if !defined(KR_SANITIZER)
    if (nw_log_catch_crashes(nw_log_default, NULL) < 0)
        return fail("the handlers of a crash can't be set");
# endif
    /* inside the network TCP's own check is enough */
    rpc_set_checksum(false);

    log_vip("klinereader starting: %u threads, Redis %s:%d, %u connections each", settings.svr.thread_count,
            settings.redis.host, settings.redis.port, settings.redis.size);
    log_info("config %s: a query takes %.1f s at most, %u trades at most, bars %.1f s old at most, tickers %.1f s",
            argv[1], settings.redis.timeout, settings.trades_max, settings.kline_cache, settings.ticker_cache);
    if (init_server() < 0)
        return fail("the server can't be started");
    nw_loop_signal(SIGTERM, on_signal, NULL);
    nw_loop_signal(SIGINT, on_signal, NULL);
    log_vip("klinereader started");
    nw_loop_run();

    fini_server();
    log_vip("klinereader stopped");
    nw_log_release(nw_log_default);
    return EXIT_SUCCESS;
}
