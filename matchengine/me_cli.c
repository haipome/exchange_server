/*
 * The command line, see me_cli.h and doc/matchengine_design.md, 12.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdbool.h>
# include <inttypes.h>

# include "me_cli.h"
# include "me_depth.h"
# include "me_config.h"
# include "me_balance.h"
# include "me_binlog.h"
# include "me_fee.h"
# include "me_funds.h"
# include "me_market.h"
# include "me_order.h"
# include "me_message.h"
# include "me_snapshot.h"
# include "me_writer.h"
# include "ut_rwlock.h"
# include "me_reader.h"
# include "nw_cli.h"
# include "nw_log.h"

static nw_cli *cli;

static void on_status(nw_ses *ses, int argc, char *argv[])
{
    nw_cli_printf(ses, "users: %zu\n", balance_user_count());
    nw_cli_printf(ses, "orders: %zu\n", order_count());
    nw_cli_printf(ses, "business ids: %zu\n", funds_count());
    nw_cli_printf(ses, "order id: %"PRIu64", trade id: %"PRIu64", balance id: %"PRIu64"\n",
            __atomic_load_n(&order_id_last, __ATOMIC_RELAXED), __atomic_load_n(&trade_id_last, __ATOMIC_RELAXED),
            __atomic_load_n(&balance_id_last, __ATOMIC_RELAXED));
    nw_cli_printf(ses, "binlog: %"PRIu64" given, %"PRIu64" written\n", __atomic_load_n(&binlog_index, __ATOMIC_RELAXED),
            binlog_written());
    if (binlog_broken())
        nw_cli_printf(ses, "binlog: BROKEN, nothing more is written and changes are refused: restart\n");
    nw_cli_printf(ses, "snapshot: %"PRIu64"\n", snapshot_last());
    nw_cli_printf(ses, "queues: writers %u, readers %u\n", writer_queued(), reader_queued());
    uint64_t waits, sleeps;
    rwlock_stats(&waits, &sleeps);
    nw_cli_printf(ses, "locks (markets, balances, business ids): %"PRIu64" waits, %"PRIu64" of them slept\n", waits, sleeps);
    uint64_t made;
    uint32_t connections;
    depth_stats(&made, &connections);
    nw_cli_printf(ses, "depth: %"PRIu64" snapshots made, %u connections told of them\n", made, connections);
    uint64_t given = __atomic_load_n(&binlog_index, __ATOMIC_RELAXED);
    nw_cli_printf(ses, "binlog behind: %"PRIu64" records, of %"PRIu64" at most\n", given - binlog_written(),
            settings.binlog_max_lag);
    nw_cli_printf(ses, "output queue: %zu of %u bytes used\n", message_queue_used(), settings.message_queue);
    message_counts counts;
    message_stats(&counts);
    if (settings.kafka_enable) {
        nw_cli_printf(ses, "kafka: %u messages (%"PRIu64" bytes) with the producer, %"PRIu64" lost%s\n",
                counts.pending, counts.pending_bytes, counts.lost,
                message_broken() ? ", BROKEN: changes are refused, restart" : "");
    } else {
        nw_cli_printf(ses, "kafka: off (kafka.enable), %"PRIu64" messages dropped\n", counts.off);
    }
    nw_cli_printf(ses, "changes refused for the binlog or the output behind: %"PRIu64"\n", server_changes_refused());
    nw_cli_printf(ses, "messages dropped (the binlog broke before them): %"PRIu64"\n", message_dropped());
    nw_cli_printf(ses, "special fees: %zu\n", fee_special_count());
}

static void on_market(nw_ses *ses, int argc, char *argv[])
{
    if (argc == 1) {
        for (size_t i = 0; i < market_count(); i++) {
            market_t *market = market_at(i);
            market_lock_read(market);
            const char *status = market->status == MARKET_STATUS_NORMAL ? "normal" : "suspended";
            const char *group = "shared";
            if (market->writer_group[0] != '\0')
                group = market->writer_group;
            nw_cli_printf(ses, "%-6u %-16s %-9s writer %-3d %-11s last %-20s orders %u\n", market->id, market->name, status,
                    market->writer, group, dec_str(market->last, false), dict_size(market->orders));
            market_unlock(market);
        }
        return;
    }
    if (argc != 3 || (strcmp(argv[1], "suspend") != 0 && strcmp(argv[1], "resume") != 0)) {
        nw_cli_printf(ses, "usage: market [suspend|resume <id or name>]\n");
        return;
    }
    /* people type names more readily than ids: either will do */
    char *end;
    unsigned long id = strtoul(argv[2], &end, 10);
    bool is_id = end != argv[2] && *end == '\0';
    market_t *market;
    if (is_id)
        market = market_get_id((uint32_t)id);
    else
        market = market_get(argv[2]);
    if (market == NULL) {
        nw_cli_printf(ses, "no market %s\n", argv[2]);
        return;
    }
    /* a writer does it: the change goes to the binlog from there */
    me_task t;
    memset(&t, 0, sizeof(t));
    t.type = TASK_SET_MARKET_STATUS;
    t.market = market;
    t.status.status = strcmp(argv[1], "suspend") == 0 ? MARKET_STATUS_SUSPENDED : MARKET_STATUS_NORMAL;
    if (writer_post_market(market, &t, sizeof(t)) < 0) {
        nw_cli_printf(ses, "the writer is busy, try again\n");
        return;
    }
    log_info("cli: market %s %u %s", argv[1], market->id, market->name);
    nw_cli_printf(ses, "ok\n");
}

static void on_fee(nw_ses *ses, int argc, char *argv[])
{
    if (argc == 2 && strcmp(argv[1], "reload") == 0) {
        char err[512];
        if (fee_reload(err, sizeof(err)) < 0) {
            log_error("cli: fee not reloaded: %s", err);
            nw_cli_printf(ses, "not reloaded: %s\n", err);
            return;
        }
        log_info("cli: fee reloaded, %zu users with special rates", fee_special_count());
        nw_cli_printf(ses, "ok, %zu users with special rates\n", fee_special_count());
        return;
    }
    if (argc == 3 && strcmp(argv[1], "show") == 0) {
        fee_rate rate;
        fee_get((uint32_t)strtoul(argv[2], NULL, 10), &rate);
        nw_cli_printf(ses, "taker %s, maker %s\n", dec_str(rate.taker, true), dec_str(rate.maker, true));
        return;
    }
    nw_cli_printf(ses, "usage: fee reload | fee show <user_id>\n");
}

static void on_snapshot(nw_ses *ses, int argc, char *argv[])
{
    if (snapshot_start() < 0)
        nw_cli_printf(ses, "not started: one is being written\n");
    else
        nw_cli_printf(ses, "started\n");
}

static void on_log(nw_ses *ses, int argc, char *argv[])
{
    if (argc < 2) {
        nw_cli_printf(ses, "usage: log <levels: fatal error warn info notice debug trace>\n");
        return;
    }
    char levels[256];
    size_t n = 0;
    levels[0] = '\0';
    for (int i = 1; i < argc; i++) {
        int w = snprintf(levels + n, sizeof(levels) - n, "%s,", argv[i]);
        if (w < 0 || (size_t)w >= sizeof(levels) - n) {
            nw_cli_printf(ses, "too long\n");
            return;
        }
        n += (size_t)w;
    }
    int flag = nw_log_parse_levels(levels);
    __atomic_store_n(&nw_log_levels, flag, __ATOMIC_RELAXED);
    nw_cli_printf(ses, "ok\n");
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    log_error("cli: %s", msg);
}

int init_cli(void)
{
    nw_cli_type type;
    memset(&type, 0, sizeof(type));
    type.on_error_msg = on_error_msg;
    cli = nw_cli_create(&settings.cli, &type, NULL);
    if (cli == NULL)
        return -1;
    nw_cli_add_cmd(cli, "status", "counts, queues, binlog", on_status);
    nw_cli_add_cmd(cli, "market", "market [suspend|resume <id or name>]", on_market);
    nw_cli_add_cmd(cli, "fee", "fee reload | fee show <user_id>", on_fee);
    nw_cli_add_cmd(cli, "snapshot", "take a snapshot now", on_snapshot);
    nw_cli_add_cmd(cli, "log", "log <levels>: what the log writes", on_log);
    return nw_cli_start(cli);
}

void fini_cli(void)
{
    if (cli) {
        nw_cli_release(cli);
        cli = NULL;
    }
}
