/*
 * The depth: from the engine, whole and as what has changed.
 *
 * The engine makes the depth of a market anew every depth_interval_ms, if its
 * book has changed, and says so on a port of its own. The depth of that market
 * is then asked for (depth.query), once for each step that is used, with the
 * most levels that a client can have: the topics of fewer have the first of
 * them. For each topic that is used it is compared with what was published
 * last, and published: the whole of it, for who comes later, and the levels
 * that have changed. Once in depth_full_interval those who are there already
 * get the whole of it too: a client that has made a mistake with the changes is
 * right again then.
 *
 * A topic that has got its first user is found by a look at all of them, every
 * SCAN_INTERVAL, and asked for at once. One that has lost the last is
 * forgotten.
 *
 * The same port says whose balances have changed: that is passed on
 * (aw_private.c).
 *
 * All of it runs on the main thread.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "aw_config.h"
# include "aw_depth.h"
# include "aw_private.h"
# include "aw_server.h"
# include "aw_topic.h"
# include "nw_loop.h"
# include "nw_timer.h"
# include "ut_dec.h"
# include "ut_define.h"

# define SCAN_INTERVAL  0.1
/* seconds after a query that failed before the next of the same depth */
# define RETRY_INTERVAL 1.0

typedef struct level_t {
    dec_t       price;
    char        price_text[DEC_STR_SIZE];
    char        amount_text[DEC_STR_SIZE];
} level_t;

/* a side of the depth, from the best price on */
typedef struct side_t {
    level_t    *levels;
    uint32_t    count;
} side_t;

typedef struct depth_t {
    uint64_t    version;            /* the engine's; 0 for none */
    side_t      asks;
    side_t      bids;
} depth_t;

/* a depth topic */
typedef struct depth_topic {
    uint32_t    topic;
    bool        active;             /* it is used, and kept up to date */
    depth_t     last;               /* as it was published last */
    double      full_time;          /* nw_loop_monotonic() when all on it got the whole of it last */
} depth_topic;

/* the depth of a market and a step: one query, for the topics of all numbers
 * of levels */
typedef struct depth_source {
    depth_topic *topics;            /* settings.depth_levels_count of them */
    bool         active;            /* one of them is */
    bool         asked;             /* a query is under way */
    bool         again;             /* and there is newer already: ask again */
    double       ask_after;         /* nw_loop_monotonic() before which it is not asked: a query has failed */
} depth_source;

static rpc_pool    *engine_pool;
static rpc_clt     *notify_clt;
static void       (*on_notify_connected)(void);
static nw_timer     scan_timer;
static depth_source *sources;       /* those of a market one after the other */
static uint32_t      source_count;
static uint32_t     *market_sources;    /* the first of each market, by its index in the topics */
static uint32_t      max_levels;    /* that a client can have */
static depth_t       next;          /* the one that is being read */
static json_writer  full_json;
static json_writer  update_json;

static void ask_depth(depth_source *source);

/*
 * Reading a depth.
 */

static int read_side(const json_val *list, side_t *side)
{
    side->count = 0;
    if (!json_is_arr(list) || json_arr_size(list) > max_levels)
        return -1;
    for (size_t i = 0; i < json_arr_size(list); i++) {
        const json_val *item = json_arr_get(list, i);
        const char *price;
        const char *amount;
        if (json_arr_get_str(item, 0, &price) < 0 || json_arr_get_str(item, 1, &amount) < 0)
            return -1;
        level_t *level = &side->levels[i];
        if (dec_from_str_auto(&level->price, price) < 0)
            return -1;
        if (strlen(price) >= DEC_STR_SIZE || strlen(amount) >= DEC_STR_SIZE)
            return -1;
        strcpy(level->price_text, price);
        strcpy(level->amount_text, amount);
        side->count++;
    }
    return 0;
}

/* the reply of depth.query */
static int read_depth(const rpc_pkg *pkg, depth_t *depth, double *time)
{
    json_val *root = json_parse(pkg->body, pkg->body_size, 0, NULL);
    const json_val *result = json_obj_get(root, "result");
    int ret = -1;
    if (json_obj_get_uint(result, "version", &depth->version) == 0 &&
            json_obj_get_real(result, "time", time) == 0 &&
            read_side(json_obj_get(result, "asks"), &depth->asks) == 0 &&
            read_side(json_obj_get(result, "bids"), &depth->bids) == 0)
        ret = 0;
    json_free(root);
    return ret;
}

/*
 * Writing it.
 */

static void put_level(json_writer *json, const char *price, const char *amount)
{
    json_begin_arr(json);
    json_put_str(json, price);
    json_put_str(json, amount);
    json_end_arr(json);
}

static void put_side(json_writer *json, const side_t *side)
{
    json_begin_arr(json);
    for (uint32_t i = 0; i < side->count; i++)
        put_level(json, side->levels[i].price_text, side->levels[i].amount_text);
    json_end_arr(json);
}

/* the levels of a side that are not as they were: one that is gone has the
 * amount "0". sign: 1 for asks, whose prices go up, -1 for bids. Returns how
 * many there are */
static uint32_t put_changes(json_writer *json, const side_t *before, const side_t *now, int sign)
{
    uint32_t changes = 0;
    uint32_t i = 0;
    uint32_t j = 0;
    json_begin_arr(json);
    while (i < before->count || j < now->count) {
        int order;
        if (i == before->count)
            order = 1;
        else if (j == now->count)
            order = -1;
        else
            order = dec_cmp(before->levels[i].price, now->levels[j].price) * sign;
        if (order < 0) {
            put_level(json, before->levels[i].price_text, "0");
            changes++;
            i++;
        } else if (order > 0) {
            put_level(json, now->levels[j].price_text, now->levels[j].amount_text);
            changes++;
            j++;
        } else {
            if (strcmp(before->levels[i].amount_text, now->levels[j].amount_text) != 0) {
                put_level(json, now->levels[j].price_text, now->levels[j].amount_text);
                changes++;
            }
            i++;
            j++;
        }
    }
    json_end_arr(json);
    return changes;
}

/* {"id": null, "method": "depth.notify", "params": [market, levels, step, {full, version ... */
static void begin_message(json_writer *json, const topic_t *topic, bool full, uint64_t version, double time)
{
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_null(json, "id");
    json_add_str(json, "method", "depth.notify");
    json_add_arr(json, "params");
    json_put_uint(json, topic->market_id);
    json_put_uint(json, topic->levels);
    json_put_str(json, topic->step);
    json_begin_obj(json);
    json_add_bool(json, "full", full);
    json_add_uint(json, "version", version);
    json_add_real(json, "time", time);
}

static void end_message(json_writer *json)
{
    json_end_obj(json);
    json_end_arr(json);
    json_end_obj(json);
}

/* the first levels of a side */
static side_t first_levels(const side_t *side, uint32_t levels)
{
    side_t first = *side;
    if (first.count > levels)
        first.count = levels;
    return first;
}

static void copy_side(side_t *to, const side_t *from)
{
    memcpy(to->levels, from->levels, from->count * sizeof(level_t));
    to->count = from->count;
}

/* does everybody get the whole depth, and not what has changed */
static bool is_full_due(const depth_topic *depth, const message_t *message)
{
    /* the first: nobody has anything yet */
    if (message->prev_version == 0)
        return true;
    /* most levels have moved: the whole is shorter than what has changed */
    if (message->full_size <= message->update_size)
        return true;
    if (settings.depth_full_interval == 0)
        return false;
    return nw_loop_monotonic() - depth->full_time >= settings.depth_full_interval;
}

/* next is the depth now, of as many levels as a topic can have, or more */
static void publish_depth(depth_topic *depth, double time)
{
    const topic_t *topic = topic_at(depth->topic);
    side_t asks = first_levels(&next.asks, topic->levels);
    side_t bids = first_levels(&next.bids, topic->levels);
    begin_message(&update_json, topic, false, next.version, time);
    json_add_uint(&update_json, "prev_version", depth->last.version);
    json_put_key(&update_json, "asks");
    uint32_t changes = put_changes(&update_json, &depth->last.asks, &asks, 1);
    json_put_key(&update_json, "bids");
    changes += put_changes(&update_json, &depth->last.bids, &bids, -1);
    end_message(&update_json);
    /* the book has changed below the levels that are shown */
    if (changes == 0 && depth->last.version != 0)
        return;

    begin_message(&full_json, topic, true, next.version, time);
    json_put_key(&full_json, "asks");
    put_side(&full_json, &asks);
    json_put_key(&full_json, "bids");
    put_side(&full_json, &bids);
    end_message(&full_json);

    message_t message;
    memset(&message, 0, sizeof(message));
    message.topic = depth->topic;
    message.version = next.version;
    message.prev_version = depth->last.version;
    message.full = json_writer_data(&full_json, &message.full_size);
    message.update = json_writer_data(&update_json, &message.update_size);
    if (message.full == NULL || message.update == NULL) {
        log_error("no memory for a depth");
        return;
    }
    if (is_full_due(depth, &message)) {
        message.update = message.full;
        message.update_size = message.full_size;
        depth->full_time = nw_loop_monotonic();
    }
    server_publish(&message);
    depth->last.version = next.version;
    copy_side(&depth->last.asks, &asks);
    copy_side(&depth->last.bids, &bids);
}

/*
 * The queries.
 */

static void on_depth(rpc_pool_reply *reply, void *privdata)
{
    depth_source *source = privdata;
    if (reply->status == RPC_POOL_SHUTDOWN)
        return;
    source->asked = false;
    if (reply->status != RPC_POOL_OK || reply->pkg->result != 0) {
        const topic_t *topic = topic_at(source->topics[0].topic);
        if (reply->status == RPC_POOL_OK)
            log_error("the depth of market %u, step %s, can't be had: error %u", topic->market_id, topic->step,
                    reply->pkg->result);
        else
            log_error("the depth of market %u, step %s, can't be had: %s", topic->market_id, topic->step,
                    reply->message);
        /* the scan asks again */
        source->again = true;
        source->ask_after = nw_loop_monotonic() + RETRY_INTERVAL;
        return;
    }
    double time;
    if (read_depth(reply->pkg, &next, &time) < 0) {
        log_error("a depth of the engine that can't be read");
        return;
    }
    for (uint32_t i = 0; i < settings.depth_levels_count; i++) {
        depth_topic *depth = &source->topics[i];
        if (depth->active && next.version != depth->last.version)
            publish_depth(depth, time);
    }
    if (source->active && source->again)
        ask_depth(source);
}

/* depth.query: market_id, limit, interval */
static void ask_depth(depth_source *source)
{
    if (source->asked || nw_loop_monotonic() < source->ask_after) {
        source->again = true;
        return;
    }
    const topic_t *topic = topic_at(source->topics[0].topic);
    char body[64];
    snprintf(body, sizeof(body), "[%u,%u,\"%s\"]", topic->market_id, max_levels, topic->step);
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = CMD_DEPTH_QUERY;
    pkg.body = body;
    pkg.body_size = strlen(body);
    if (rpc_pool_call(engine_pool, 0, &pkg, on_depth, source) < 0) {
        /* the engine is away: the scan asks again */
        source->again = true;
        return;
    }
    source->asked = true;
    source->again = false;
}

/* the topics that are used since the last look, and those that are not any
 * more. True if there are any of the first */
static bool scan_topics(depth_source *source)
{
    bool fresh = false;
    source->active = false;
    for (uint32_t i = 0; i < settings.depth_levels_count; i++) {
        depth_topic *depth = &source->topics[i];
        bool used = topic_used(depth->topic);
        if (used && !depth->active) {
            depth->active = true;
            fresh = true;
        } else if (!used && depth->active) {
            depth->active = false;
            depth->last.version = 0;
            depth->last.asks.count = 0;
            depth->last.bids.count = 0;
            server_forget(depth->topic);
        }
        if (used)
            source->active = true;
    }
    return fresh;
}

static void on_scan(nw_timer *timer, void *privdata)
{
    for (uint32_t i = 0; i < source_count; i++) {
        depth_source *source = &sources[i];
        if (scan_topics(source))
            ask_depth(source);
        else if (source->active && source->again && !source->asked)
            ask_depth(source);      /* the query before did not go, or failed */
    }
}

/*
 * The port that says which depth is new.
 */

static void ask_market(const market_topics *market)
{
    uint32_t first = market_sources[market - topic_market_at(0)];
    for (uint32_t i = first; i < first + market->step_count; i++) {
        if (sources[i].active)
            ask_depth(&sources[i]);
    }
}

/* list: [[user_id, asset_id], ...] */
static void on_balances_notified(const json_val *list)
{
    size_t count = json_arr_size(list);
    changed_balance *changes = malloc(count * sizeof(changed_balance) + 1);
    if (changes == NULL) {
        log_error("no memory for %zu changed balances", count);
        return;
    }
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        const json_val *item = json_arr_get(list, i);
        uint64_t user_id;
        uint64_t asset_id;
        if (json_arr_get_uint(item, 0, &user_id) < 0 || json_arr_get_uint(item, 1, &asset_id) < 0)
            continue;
        changes[n].user_id = (uint32_t)user_id;
        changes[n].asset_id = (uint32_t)asset_id;
        n++;
    }
    private_balances_changed(changes, n);
    free(changes);
}

/* list: [[market_id, version, time], ...] */
static void on_depth_notified(const json_val *list)
{
    for (size_t i = 0; i < json_arr_size(list); i++) {
        uint64_t market_id;
        if (json_arr_get_uint(json_arr_get(list, i), 0, &market_id) < 0)
            continue;
        const market_topics *market = topic_find_market((uint32_t)market_id);
        if (market != NULL)
            ask_market(market);
    }
}

static void on_notify(nw_ses *ses, rpc_pkg *pkg)
{
    json_val *list = json_parse(pkg->body, pkg->body_size, 0, NULL);
    if (!json_is_arr(list))
        log_error("%s: command %u, %u bytes, can't be read", rpc_clt_of(ses)->name, pkg->command, pkg->body_size);
    switch (pkg->command) {
    case CMD_DEPTH_NOTIFY:
        on_depth_notified(list);
        break;
    case CMD_ASSET_NOTIFY:
        on_balances_notified(list);
        break;
    }
    json_free(list);
}

/* what was new while it was not connected was not told */
static void on_notify_connect(nw_ses *ses, bool result)
{
    if (!result)
        return;
    log_info("%s: connected to %s", rpc_clt_of(ses)->name, nw_sock_human_addr(&ses->peer_addr));
    for (uint32_t i = 0; i < topic_market_count(); i++)
        ask_market(topic_market_at(i));
    private_balances_unknown();
    on_notify_connected();
}

static void on_notify_close(nw_ses *ses)
{
    log_error("%s: connection to %s lost", rpc_clt_of(ses)->name, nw_sock_human_addr(&ses->peer_addr));
}

static void on_notify_error(nw_ses *ses, const char *msg)
{
    log_error("%s: %s", rpc_clt_of(ses)->name, msg);
}

/*
 * Start and stop.
 */

static int init_sides(depth_t *depth, uint32_t levels)
{
    depth->asks.levels = calloc(levels, sizeof(level_t));
    depth->bids.levels = calloc(levels, sizeof(level_t));
    if (depth->asks.levels == NULL || depth->bids.levels == NULL)
        return -1;
    return 0;
}

static void free_sides(depth_t *depth)
{
    free(depth->asks.levels);
    free(depth->bids.levels);
}

/* first: the topic of the fewest levels, those of more follow it */
static int init_source(depth_source *source, uint32_t first)
{
    source->topics = calloc(settings.depth_levels_count, sizeof(depth_topic));
    if (source->topics == NULL)
        return -1;
    for (uint32_t i = 0; i < settings.depth_levels_count; i++) {
        source->topics[i].topic = first + i;
        if (init_sides(&source->topics[i].last, settings.depth_levels[i]) < 0)
            return -1;
    }
    return 0;
}

static int init_sources(void)
{
    max_levels = settings.depth_levels[settings.depth_levels_count - 1];
    uint32_t total = 0;
    for (uint32_t i = 0; i < topic_market_count(); i++)
        total += topic_market_at(i)->step_count;
    sources = calloc(total + 1, sizeof(depth_source));
    market_sources = calloc(topic_market_count() + 1, sizeof(uint32_t));
    if (sources == NULL || market_sources == NULL)
        return -1;
    for (uint32_t i = 0; i < topic_market_count(); i++) {
        const market_topics *market = topic_market_at(i);
        market_sources[i] = source_count;
        for (uint32_t j = 0; j < market->step_count; j++) {
            depth_source *source = &sources[source_count];
            source_count++;
            if (init_source(source, market->depth + j * settings.depth_levels_count) < 0)
                return -1;
        }
    }
    return init_sides(&next, max_levels);
}

int init_depth(rpc_pool *engine, void (*on_connected)(void))
{
    engine_pool = engine;
    on_notify_connected = on_connected;
    json_writer_init(&full_json, 0);
    json_writer_init(&update_json, 0);
    if (init_sources() < 0)
        return -1;

    rpc_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_notify;
    type.on_connect = on_notify_connect;
    type.on_close = on_notify_close;
    type.on_error_msg = on_notify_error;
    notify_clt = rpc_clt_create(&settings.depth_notify, &type, NULL);
    if (notify_clt == NULL)
        return -1;
    rpc_clt_start(notify_clt);
    nw_timer_set(&scan_timer, SCAN_INTERVAL, true, on_scan, NULL);
    nw_timer_start(&scan_timer);
    return 0;
}

/* after the pool of the engine is released: no query ends any more */
void fini_depth(void)
{
    if (notify_clt == NULL)
        return;
    nw_timer_stop(&scan_timer);
    rpc_clt_release(notify_clt);
    for (uint32_t i = 0; i < source_count; i++) {
        for (uint32_t j = 0; j < settings.depth_levels_count; j++)
            free_sides(&sources[i].topics[j].last);
        free(sources[i].topics);
    }
    free(sources);
    free(market_sources);
    free_sides(&next);
    json_writer_clear(&full_json);
    json_writer_clear(&update_json);
}
