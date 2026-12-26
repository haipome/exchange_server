/*
 * The tickers, pushed (CMD_TICKER_NOTIFY): all of them, each time, as a JSON
 * array of tickers. So who gets them has nothing to put together: what comes
 * takes the place of what it has, and one that was not connected for a while
 * is right again with the next. A new connection gets them at once.
 *
 * All of it runs on the main thread.
 */

# include <string.h>

# include "kw_config.h"
# include "kw_market.h"
# include "kw_notify.h"
# include "ut_define.h"

static rpc_svr    *svr;
static uint32_t    connection_count;
static json_writer tickers_json;

/* pkg is good until the next. -1 without memory */
static int make_pkg(rpc_pkg *pkg)
{
    json_writer_reset(&tickers_json);
    json_begin_arr(&tickers_json);
    const market_t *market = NULL;
    while ((market = market_next(market)) != NULL) {
        if (market->ticker != NULL)
            json_put_raw(&tickers_json, market->ticker, strlen(market->ticker));
    }
    json_end_arr(&tickers_json);
    size_t size;
    const char *body = json_writer_data(&tickers_json, &size);
    if (body == NULL) {
        log_error("ticker notify: no memory for the tickers");
        return -1;
    }
    memset(pkg, 0, sizeof(*pkg));
    pkg->command = CMD_TICKER_NOTIFY;
    pkg->pkg_type = RPC_PKG_TYPE_PUSH;
    pkg->body = (void *)body;
    pkg->body_size = (uint32_t)size;
    return 0;
}

void notify_tickers(void)
{
    if (connection_count == 0)
        return;
    rpc_pkg pkg;
    if (make_pkg(&pkg) < 0)
        return;
    log_trace("ticker notify: %u bytes to %u connections", pkg.body_size, connection_count);
    if (rpc_svr_broadcast(svr, &pkg) < 0)
        log_error("ticker notify: no memory for %u bytes", pkg.body_size);
}

static void on_open(nw_ses *ses)
{
    connection_count++;
    log_info("ticker notify: connection from %s", nw_sock_human_addr(&ses->peer_addr));
    rpc_pkg pkg;
    if (make_pkg(&pkg) == 0)
        rpc_send(ses, &pkg);
}

static void on_close(nw_ses *ses)
{
    connection_count--;
    log_info("ticker notify: connection from %s closed", nw_sock_human_addr(&ses->peer_addr));
}

/* the connections only listen: a request closes its connection */
static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    log_warn("ticker notify: command %u from %s: it takes no requests, closed", pkg->command,
            nw_sock_human_addr(&ses->peer_addr));
    rpc_svr_close(svr, ses->id);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    if (ses != NULL)
        log_warn("ticker notify: %s: %s", nw_sock_human_addr(&ses->peer_addr), msg);
    else
        log_error("ticker notify: %s", msg);
}

int init_notify(void)
{
    json_writer_init(&tickers_json, 0);
    rpc_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_recv_pkg;
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;
    svr = rpc_svr_create(&settings.ticker_notify, &type, NULL);
    if (svr == NULL)
        return -1;
    if (rpc_svr_start(svr) < 0)
        return -1;
    for (uint32_t i = 0; i < settings.ticker_notify.bind_count; i++)
        log_info("ticker notify listens on %s", nw_sock_human_addr(&settings.ticker_notify.binds[i].addr));
    return 0;
}

void fini_notify(void)
{
    rpc_svr_release(svr);
    json_writer_clear(&tickers_json);
}
