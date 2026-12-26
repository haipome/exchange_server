/*
 * accessws: to clients, over WebSocket, as it comes: the depth, the trades and
 * the tickers of the markets, and to a user its own balances, orders and
 * trades.
 *
 *     accessws <config.json>
 *
 * See doc/websocket_design.md. The main thread gets the data: the depth from
 * the matching engine (aw_depth.c), the trades and orders from Kafka
 * (aw_event.c), the tickers from the K-line writer (aw_ticker.c), and hands
 * each message to the worker threads, which have the connections
 * (aw_server.c), know whose they are (aw_auth.c), and get the balances
 * (aw_private.c). What can be subscribed to follows from the markets of the engine (aw_topic.c): the start
 * waits for them.
 */

# include <curl/curl.h>
# include <signal.h>
# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "aw_config.h"
# include "aw_depth.h"
# include "aw_event.h"
# include "aw_private.h"
# include "aw_server.h"
# include "aw_ticker.h"
# include "aw_topic.h"
# include "nw_loop.h"
# include "nw_timer.h"
# include "ut_config.h"
# include "ut_define.h"

/* seconds from a question for the markets that got no answer to the next */
# define RETRY_INTERVAL     1.0

static rpc_pool *engine_pool;
static nw_timer  retry_timer;
static char     *market_list;       /* the markets as text; NULL until they are known, and all has begun */
static int       exit_code = EXIT_SUCCESS;

static void on_signal(int signum, void *privdata)
{
    log_info("signal %d: stopping", signum);
    nw_loop_break();
}

/*
 * The start, once the markets are known.
 */

static void ask_markets(void);
static void on_retry(nw_timer *timer, void *privdata);

/* the markets are asked for again in RETRY_INTERVAL. The timer is set each
 * time: one that has fired would go on with what is left, which is nothing */
static void start_retry(void)
{
    if (nw_timer_active(&retry_timer))
        return;
    nw_timer_set(&retry_timer, RETRY_INTERVAL, false, on_retry, NULL);
    nw_timer_start(&retry_timer);
}

static int start_all(const json_val *markets)
{
    if (init_topic(markets) < 0) {
        log_fatal("the markets of the engine can't be read");
        return -1;
    }
    if (init_server() < 0) {
        log_fatal("the server can't be started");
        return -1;
    }
    if (init_depth(engine_pool, ask_markets) < 0) {
        log_fatal("the depth can't be started");
        return -1;
    }
    if (init_event() < 0) {
        log_fatal("the consumer of Kafka can't be made");
        return -1;
    }
    if (init_ticker() < 0) {
        log_fatal("the tickers can't be started");
        return -1;
    }
    log_vip("accessws started: %u markets, %u topics", topic_market_count(), topic_count());
    return 0;
}

/* text: the reply of market.list, the same as before if nothing is new */
static void on_market_text(const char *text, size_t size)
{
    if (market_list != NULL) {
        if (strncmp(market_list, text, size) != 0 || market_list[size] != '\0')
            log_error("the markets of the engine are not those of the start: restart accessws to have them");
        return;
    }
    json_val *root = json_parse(text, size, 0, NULL);
    market_list = strndup(text, size);
    if (market_list == NULL || start_all(json_obj_get(root, "result")) < 0) {
        exit_code = EXIT_FAILURE;
        nw_loop_break();
    }
    json_free(root);
}

static void on_markets(rpc_pool_reply *reply, void *privdata)
{
    if (reply->status == RPC_POOL_SHUTDOWN)
        return;
    if (reply->status != RPC_POOL_OK || reply->pkg->result != 0) {
        if (reply->status == RPC_POOL_OK)
            log_error("the markets can't be had: error %u", reply->pkg->result);
        else
            log_error("the markets can't be had: %s", reply->message);
        start_retry();
        return;
    }
    on_market_text(reply->pkg->body, reply->pkg->body_size);
}

static void ask_markets(void)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = CMD_MARKET_LIST;
    pkg.body = "[]";
    pkg.body_size = 2;
    if (rpc_pool_call(engine_pool, 0, &pkg, on_markets, NULL) < 0)
        start_retry();
}

static void on_retry(nw_timer *timer, void *privdata)
{
    ask_markets();
}

/*
 * The connections to the engine.
 */

static void on_engine_connect(rpc_pool *pool, nw_ses *ses)
{
    log_info("%s: connected to %s", pool->name, nw_sock_human_addr(&ses->peer_addr));
    if (market_list == NULL && !nw_timer_active(&retry_timer))
        ask_markets();
}

static void on_engine_close(rpc_pool *pool, nw_ses *ses)
{
    log_error("%s: connection to %s lost", pool->name, nw_sock_human_addr(&ses->peer_addr));
}

static void on_engine_error(rpc_pool *pool, const char *message)
{
    log_error("%s: %s", pool->name, message);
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
# if !defined(AW_SANITIZER)
    if (nw_log_catch_crashes(nw_log_default, NULL) < 0)
        return fail("the handlers of a crash can't be set");
# endif
    /* inside the network TCP's own check is enough */
    rpc_set_checksum(false);

    /* before the worker threads: it is for one thread only */
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0)
        return fail("libcurl can't be set up");
    nw_loop_init();
    log_vip("accessws starting: %u threads", settings.svr.thread_count);
    log_info("config %s: Kafka %s, trades every %.2f s, whole depths every %.0f s, %u subscriptions at most", argv[1],
            settings.kafka.brokers, settings.trades_interval, settings.depth_full_interval, settings.max_subscriptions);
    if (settings.auth_url == NULL)
        log_warn("config %s: no auth_url, so nobody can log in", argv[1]);
    else
        log_info("config %s: tokens are checked at %s", argv[1], settings.auth_url);
    settings.matchengine.on_connect = on_engine_connect;
    settings.matchengine.on_close = on_engine_close;
    settings.matchengine.on_error = on_engine_error;
    engine_pool = rpc_pool_create(&settings.matchengine);
    if (engine_pool == NULL)
        return fail("the pool of the engine can't be made");
    nw_loop_signal(SIGTERM, on_signal, NULL);
    nw_loop_signal(SIGINT, on_signal, NULL);
    /* the rest starts once the engine is connected: on_engine_connect */
    nw_loop_run();

    /* what makes messages first, then the server that takes them */
    nw_timer_stop(&retry_timer);
    rpc_pool_release(engine_pool);
    fini_ticker();
    fini_event();
    fini_depth();
    fini_server();
    private_fini();
    fini_topic();
    free(market_list);
    curl_global_cleanup();
    log_vip("accessws stopped");
    nw_log_release(nw_log_default);
    return exit_code;
}
