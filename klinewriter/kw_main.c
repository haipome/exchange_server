/*
 * The K-line writer: from the trades that the matching engine writes to
 * Kafka, the bars, the ticker and the last trades of every market, into
 * Redis.
 *
 *     klinewriter <config.json>
 *
 * See doc/kline_design.md. One thread does all: it reads what Redis has
 * (kw_redis.c), then the trades (kw_consumer.c), counts them (kw_market.c,
 * kw_window.c), and every flush_interval pushes the tickers (kw_notify.c) and
 * writes what has changed. Only one writer may run.
 */

# include <math.h>
# include <signal.h>
# include <stdio.h>
# include <stdlib.h>

# include "kw_config.h"
# include "kw_consumer.h"
# include "kw_market.h"
# include "kw_notify.h"
# include "kw_redis.h"
# include "nw_log.h"
# include "nw_loop.h"
# include "nw_timer.h"
# include "ut_config.h"

/* seconds the stop waits for what was counted to be written. What is not
 * then is counted again at the next start */
# define STOP_TIMEOUT       10.0
# define STOP_INTERVAL      0.02

/* seconds after a whole second at which its tickers are made: the last trades
 * of the second before are still on their way until then */
# define TICK_DELAY         0.02

static nw_timer tick_timer;
static nw_timer stop_timer;
static double   stop_time;          /* nw_loop_monotonic() when the stop began, 0 before */
static int      exit_code = EXIT_SUCCESS;

/*
 * The ticks: every flush_interval by the clock, so that one comes right after
 * each whole second, when the 24 hours of the tickers have moved on.
 */

static void start_tick_timer(void);

static void on_tick(nw_timer *timer, void *privdata)
{
    double now = nw_loop_now();
    market_t *market = NULL;
    while ((market = market_next(market)) != NULL) {
        if (market_update_ticker(market, now) < 0)
            log_error("market %u: no memory for its ticker", market->id);
    }
    /* first who waits for them: Redis takes longer */
    notify_tickers();
    redis_flush();
    start_tick_timer();
}

/* one tick at a time, as the clock may be set */
static void start_tick_timer(void)
{
    double now = nw_loop_now();
    /* a timer can be a little early: the tick that it was for is not due again */
    double last = floor((now - TICK_DELAY + 0.002) / settings.flush_interval);
    double next = (last + 1) * settings.flush_interval + TICK_DELAY;
    nw_timer_set(&tick_timer, next - now, false, on_tick, NULL);
    nw_timer_start(&tick_timer);
}

/*
 * The start and the stop.
 */

static void on_stop_timer(nw_timer *timer, void *privdata)
{
    redis_flush();
    if (redis_idle()) {
        log_info("stop: all that was counted is written");
        nw_loop_break();
    } else if (nw_loop_monotonic() - stop_time > STOP_TIMEOUT) {
        log_warn("stop: not all is written after %.0f s: it is counted again at the next start", STOP_TIMEOUT);
        nw_loop_break();
    }
}

/* read nothing more, and end once all that was counted is written */
static void begin_stop(void)
{
    if (stop_time > 0)
        return;
    log_info("stop: Kafka is not read on, what was counted is written");
    stop_time = nw_loop_monotonic();
    consumer_stop();
    nw_timer_set(&stop_timer, STOP_INTERVAL, true, on_stop_timer, NULL);
    nw_timer_start(&stop_timer);
}

static void on_signal(int signum, void *privdata)
{
    log_info("signal %d: stopping", signum);
    begin_stop();
}

static void on_bad_message(void)
{
    exit_code = EXIT_FAILURE;
    begin_stop();
}

/* what is here is not what Redis has: nothing more is written */
static void on_redis_failed(void)
{
    exit_code = EXIT_FAILURE;
    consumer_stop();
    nw_loop_break();
}

static void on_redis_loaded(void)
{
    if (stop_time > 0)
        return;
    if (init_consumer(on_bad_message) < 0) {
        log_fatal("the consumer of Kafka can't be made");
        on_redis_failed();
        return;
    }
    start_tick_timer();
    log_vip("klinewriter started");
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
    /* a write to a connection, or a stderr, whose reader is gone fails, it
     * does not end the process */
    signal(SIGPIPE, SIG_IGN);
    /* a crash writes out the log and its stack before the process ends. Not
     * under a sanitizer, whose own report would be lost */
# if !defined(KW_SANITIZER)
    if (nw_log_catch_crashes(nw_log_default, NULL) < 0)
        return fail("the handlers of a crash can't be set");
# endif
    /* inside the network TCP's own check is enough */
    rpc_set_checksum(false);
    nw_loop_init();
    log_vip("klinewriter starting: Kafka %s, group %s, Redis %s:%d", settings.kafka.brokers, settings.kafka.group,
            settings.redis.host, settings.redis.port);
    log_info("config %s: tickers and writes every %.1f s, %u trades of a market kept, Kafka is told %.0f s later",
            argv[1], settings.flush_interval, settings.trades_max, settings.ack_delay);
    if (init_notify() < 0)
        return fail("the port of the tickers can't be opened");
    if (init_redis(on_redis_loaded, on_redis_failed) < 0)
        return fail("the pool of Redis can't be made");
    nw_loop_signal(SIGTERM, on_signal, NULL);
    nw_loop_signal(SIGINT, on_signal, NULL);
    nw_loop_run();

    /* Redis first: no write ends, and gives its place, once the consumer is gone */
    nw_timer_stop(&tick_timer);
    nw_timer_stop(&stop_timer);
    fini_redis();
    fini_consumer();
    fini_notify();
    fini_market();
    log_vip("klinewriter stopped");
    nw_log_release(nw_log_default);
    return exit_code;
}
