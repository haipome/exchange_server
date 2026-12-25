/*
 * The tickers: every ticker_interval all of them are read from the K-line
 * reader (kline.tickers), if anyone is on one, and those that are not as they
 * were are published: each to its topic, and all of them together to the
 * topic of all markets.
 *
 * All of it runs on the main thread.
 */

# include <stdlib.h>
# include <string.h>

# include "aw_config.h"
# include "aw_server.h"
# include "aw_ticker.h"
# include "aw_topic.h"
# include "nw_timer.h"
# include "ut_define.h"

/* a look at who is new on a topic, for whom all tickers are read at once */
# define SCAN_INTERVAL  0.1

typedef struct ticker_topic {
    bool        active;             /* it is used, and kept up to date */
    uint64_t    version;            /* of the last message, 0 for none since it is active */
} ticker_topic;

static rpc_pool     *reader_pool;
static nw_timer      scan_timer;
static bool          asked;         /* a query is under way */
static double        next_time;     /* nw_loop_monotonic() of the next */
static char        **texts;         /* the ticker of each market, as it was read last; NULL for none */
static bool         *changed;       /* of each market, by the last read */
static ticker_topic *market_state;  /* of the topic of each market */
static ticker_topic  all_state;     /* of the topic of all */
static uint64_t      last_version;  /* one count for all */
static json_writer   text_json;
static json_writer   full_json;
static json_writer   update_json;

/*
 * The messages.
 */

/* {"id": null, "method": "ticker.update", "params": [[ticker, ...]]} */
static void begin_message(json_writer *json)
{
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_null(json, "id");
    json_add_str(json, "method", "ticker.update");
    json_add_arr(json, "params");
    json_begin_arr(json);
}

static void end_message(json_writer *json)
{
    json_end_arr(json);
    json_end_arr(json);
    json_end_obj(json);
}

static void publish(uint32_t topic, ticker_topic *state, json_writer *full, json_writer *update)
{
    message_t message;
    memset(&message, 0, sizeof(message));
    message.topic = topic;
    message.prev_version = state->version;
    message.full = json_writer_data(full, &message.full_size);
    message.update = json_writer_data(update, &message.update_size);
    if (message.full == NULL || message.update == NULL) {
        log_error("no memory for the tickers");
        return;
    }
    last_version++;
    message.version = last_version;
    state->version = last_version;
    server_publish(&message);
}

/* a ticker is small: what has changed is all of it */
static void publish_market(uint32_t index)
{
    ticker_topic *state = &market_state[index];
    if (!state->active || texts[index] == NULL)
        return;
    if (!changed[index] && state->version != 0)
        return;
    begin_message(&full_json);
    json_put_raw(&full_json, texts[index], strlen(texts[index]));
    end_message(&full_json);
    publish(topic_market_at(index)->ticker, state, &full_json, &full_json);
}

static void publish_all(void)
{
    if (!all_state.active)
        return;
    uint32_t count = 0;
    begin_message(&full_json);
    begin_message(&update_json);
    for (uint32_t i = 0; i < topic_market_count(); i++) {
        if (texts[i] == NULL)
            continue;
        json_put_raw(&full_json, texts[i], strlen(texts[i]));
        if (changed[i]) {
            json_put_raw(&update_json, texts[i], strlen(texts[i]));
            count++;
        }
    }
    end_message(&full_json);
    end_message(&update_json);
    if (count > 0 || all_state.version == 0)
        publish(topic_tickers(), &all_state, &full_json, &update_json);
}

/*
 * The query.
 */

static void keep_ticker(const json_val *ticker)
{
    uint64_t market_id;
    if (json_obj_get_uint(ticker, "market_id", &market_id) < 0 || market_id > UINT32_MAX)
        return;
    const market_topics *market = topic_find_market((uint32_t)market_id);
    if (market == NULL)
        return;
    uint32_t index = (uint32_t)(market - topic_market_at(0));
    json_writer_reset(&text_json);
    json_put_val(&text_json, ticker);
    const char *text = json_writer_data(&text_json, NULL);
    if (text == NULL || (texts[index] != NULL && strcmp(texts[index], text) == 0))
        return;
    char *copy = strdup(text);
    if (copy == NULL)
        return;
    free(texts[index]);
    texts[index] = copy;
    changed[index] = true;
}

static void on_tickers(rpc_pool_reply *reply, void *privdata)
{
    if (reply->status == RPC_POOL_SHUTDOWN)
        return;
    asked = false;
    if (reply->status != RPC_POOL_OK || reply->pkg->result != 0) {
        log_error("the tickers can't be had: %s", reply->message);
        return;
    }
    json_val *root = json_parse(reply->pkg->body, reply->pkg->body_size, 0, NULL);
    const json_val *tickers = json_obj_get(root, "result");
    memset(changed, 0, topic_market_count() * sizeof(bool));
    for (size_t i = 0; i < json_arr_size(tickers); i++)
        keep_ticker(json_arr_get(tickers, i));
    json_free(root);
    for (uint32_t i = 0; i < topic_market_count(); i++)
        publish_market(i);
    publish_all();
}

static void ask_tickers(void)
{
    if (asked)
        return;
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = CMD_KLINE_TICKERS;
    pkg.body = "[]";
    pkg.body_size = 2;
    if (rpc_pool_call(reader_pool, 0, &pkg, on_tickers, NULL) == 0)
        asked = true;
}

/*
 * Who is on them.
 */

/* true if the topic has got its first user since the last look */
static bool scan_topic(uint32_t topic, ticker_topic *state)
{
    bool used = topic_used(topic);
    if (used && !state->active) {
        state->active = true;
        return true;
    }
    if (!used && state->active) {
        state->active = false;
        state->version = 0;
        server_forget(topic);
    }
    return false;
}

static void on_scan(nw_timer *timer, void *privdata)
{
    bool any = false;
    bool fresh = false;
    for (uint32_t i = 0; i < topic_market_count(); i++) {
        if (scan_topic(topic_market_at(i)->ticker, &market_state[i]))
            fresh = true;
        if (market_state[i].active)
            any = true;
    }
    if (scan_topic(topic_tickers(), &all_state))
        fresh = true;
    if (all_state.active)
        any = true;

    double now = nw_loop_monotonic();
    if (!any)
        return;
    if (fresh || now >= next_time) {
        ask_tickers();
        next_time = now + settings.ticker_interval;
    }
}

/*
 * Start and stop.
 */

int init_ticker(rpc_pool *reader)
{
    reader_pool = reader;
    size_t count = topic_market_count() + 1;
    texts = calloc(count, sizeof(char *));
    changed = calloc(count, sizeof(bool));
    market_state = calloc(count, sizeof(ticker_topic));
    if (texts == NULL || changed == NULL || market_state == NULL)
        return -1;
    json_writer_init(&text_json, 0);
    json_writer_init(&full_json, 0);
    json_writer_init(&update_json, 0);
    nw_timer_set(&scan_timer, SCAN_INTERVAL, true, on_scan, NULL);
    nw_timer_start(&scan_timer);
    return 0;
}

/* after the pool of the reader is released: no query ends any more */
void fini_ticker(void)
{
    if (market_state == NULL)
        return;
    nw_timer_stop(&scan_timer);
    for (uint32_t i = 0; i < topic_market_count(); i++)
        free(texts[i]);
    free(texts);
    free(changed);
    free(market_state);
    json_writer_clear(&text_json);
    json_writer_clear(&full_json);
    json_writer_clear(&update_json);
}
