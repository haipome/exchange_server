/*
 * accesshttp: HTTP JSON-RPC to the rpc of the services.
 *
 *     accesshttp <config.json>
 *
 * For programs inside the network: it checks no one, and passes on
 * asset.update too, which makes money. Never open it to the internet.
 */

# include <signal.h>
# include <stdio.h>
# include <stdlib.h>

# include "ah_config.h"
# include "ah_server.h"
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
# if !defined(AH_SANITIZER)
    if (nw_log_catch_crashes(nw_log_default, NULL) < 0)
        return fail("the handlers of a crash can't be set");
# endif
    /* inside the network TCP's own check is enough */
    rpc_set_checksum(false);

    log_vip("accesshttp starting: %u threads, %u services", settings.svr.thread_count, settings.service_count);
    for (uint32_t i = 0; i < settings.service_count; i++) {
        const rpc_pool_cfg *service = &settings.services[i];
        log_info("config %s: %s at %s, %u connections each, %.1f s for a reply", argv[1], service->clt.name,
                nw_sock_human_addr(&service->clt.addrs[0]), service->size, service->timeout);
    }
    if (init_server() < 0)
        return fail("the server can't be started");
    nw_loop_signal(SIGTERM, on_signal, NULL);
    nw_loop_signal(SIGINT, on_signal, NULL);
    log_vip("accesshttp started");
    nw_loop_run();

    fini_server();
    log_vip("accesshttp stopped");
    nw_log_release(nw_log_default);
    return EXIT_SUCCESS;
}
