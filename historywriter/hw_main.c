/*
 * The history writer: what the matching engine writes to Kafka, the orders
 * that finished, the trades and the balance changes, into MySQL.
 *
 *     historywriter <config.json>
 *
 * See doc/history_design.md. One thread does all: it reads Kafka
 * (hw_consumer.c), makes the statements (hw_batch.c) and has MySQL run them
 * (hw_writer.c), and waits for none of them.
 */

# include <signal.h>
# include <stdio.h>
# include <stdlib.h>

# include "hw_config.h"
# include "hw_consumer.h"
# include "hw_writer.h"
# include "nw_log.h"
# include "nw_loop.h"
# include "nw_timer.h"
# include "ut_config.h"

/* seconds the stop waits for what was read to be written. What is not then
 * is read again at the next start */
# define STOP_TIMEOUT       10.0
# define STOP_INTERVAL      0.02

static nw_timer stop_timer;
static double   stop_time;          /* nw_loop_monotonic() when the stop began, 0 before */
static int      exit_code = EXIT_SUCCESS;

static void on_stop_timer(nw_timer *timer, void *privdata)
{
    if (writer_idle()) {
        log_info("stop: all that was read is written");
        nw_loop_break();
    } else if (nw_loop_monotonic() - stop_time > STOP_TIMEOUT) {
        log_warn("stop: not all is written after %.0f s: it is read again at the next start", STOP_TIMEOUT);
        nw_loop_break();
    }
}

/* read nothing more, and end once all that was read is written */
static void begin_stop(void)
{
    if (stop_time > 0)
        return;
    log_info("stop: Kafka is not read on, what was read is written");
    stop_time = nw_loop_monotonic();
    consumer_stop();
    writer_flush();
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

/* nothing more can be written: what was read and not written is read again at
 * the next start */
static void on_wrong_server(void)
{
    exit_code = EXIT_FAILURE;
    consumer_stop();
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
    /* a write to a connection, or a stderr, whose reader is gone fails, it
     * does not end the process */
    signal(SIGPIPE, SIG_IGN);
    /* a crash writes out the log and its stack before the process ends. Not
     * under a sanitizer, whose own report would be lost */
# if !defined(HW_SANITIZER)
    if (nw_log_catch_crashes(nw_log_default, NULL) < 0)
        return fail("the handlers of a crash can't be set");
# endif
    nw_loop_init();
    log_vip("historywriter starting: Kafka %s, group %s, MySQL %s:%u", settings.kafka.brokers, settings.kafka.group,
            settings.mysql.host, settings.mysql.port);
    log_info("config %s: a statement every %.2f s, or of %zu bytes; %zu bytes wait at most", argv[1],
            settings.flush_interval, (size_t)settings.batch_size, (size_t)settings.batch_max);
    if (init_writer(on_wrong_server) < 0)
        return fail("the pool of MySQL can't be made");
    if (init_consumer(on_bad_message) < 0)
        return fail("the consumer of Kafka can't be made");
    nw_loop_signal(SIGTERM, on_signal, NULL);
    nw_loop_signal(SIGINT, on_signal, NULL);
    log_vip("historywriter started");
    nw_loop_run();

    /* the tables first: no statement ends, and acks, once the consumer is gone */
    nw_timer_stop(&stop_timer);
    fini_writer();
    fini_consumer();
    log_vip("historywriter stopped");
    nw_log_release(nw_log_default);
    return exit_code;
}
