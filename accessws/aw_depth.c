/*
 * The depth: from the engine, whole and as what has changed.
 *
 * The engine makes the depth of a market anew every depth_interval_ms, if its
 * book has changed, and says so on a port of its own. The depth of each topic
 * of that market that is used is then asked for (order.depth), compared with
 * what was published last, and published: the whole of it, for who comes
 * later, and the levels that have changed.
 *
 * A topic that has got its first user is found by a look at all of them, every
 * SCAN_INTERVAL, and asked for at once. One that has lost the last is
 * forgotten.
 *
 * All of it runs on the main thread.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "aw_config.h"
# include "aw_depth.h"
# include "aw_server.h"
# include "aw_topic.h"
# include "nw_timer.h"
# include "ut_dec.h"
# include "ut_define.h"

# define SCAN_INTERVAL  0.1

typedef struct level_t {
    dec_t       price;
    char        price_text[DEC_STR_SIZE];
    char        amount_text[DEC_STR_SIZE];
} level_t;

/* a side of the depth, from the best price on */
typedef struct side_t {
    level_t    *levels;             /* room for settings.depth_levels */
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
    bool        asked;              /* a query is under way */
    bool        again;              /* and there is newer already: ask again */
    depth_t     last;               /* as it was published last */
} depth_topic;

static rpc_pool    *engine_pool;
static rpc_clt     *notify_clt;
static void       (*on_notify_connected)(void);
static nw_timer     scan_timer;
static depth_topic **depth_topics;  /* by topic, NULL for those of other kinds */
static depth_t      next;           /* the one that is being read */
static json_writer  full_json;
static json_writer  update_json;

static void ask_depth(depth_topic *depth);

/*
 * Reading a depth.
 */

static int read_side(const json_val *list, side_t *side)
{
    side->count = 0;
    if (!json_is_arr(list) || json_arr_size(list) > settings.depth_levels)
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

/* the reply of order.depth */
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

/* {"id": null, "method": "depth.update", "params": [market, step, {full, version ... */
static void begin_message(json_writer *json, const topic_t *topic, bool full, uint64_t version, double time)
{
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_null(json, "id");
    json_add_str(json, "method", "depth.update");
    json_add_arr(json, "params");
    json_put_uint(json, topic->market_id);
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

static void swap_depth(depth_t *a, depth_t *b)
{
    depth_t tmp = *a;
    *a = *b;
    *b = tmp;
}

/* next is the depth of a topic now */
static void publish_depth(depth_topic *depth, double time)
{
    const topic_t *topic = topic_at(depth->topic);
    begin_message(&update_json, topic, false, next.version, time);
    json_add_uint(&update_json, "prev_version", depth->last.version);
    json_put_key(&update_json, "asks");
    uint32_t changes = put_changes(&update_json, &depth->last.asks, &next.asks, 1);
    json_put_key(&update_json, "bids");
    changes += put_changes(&update_json, &depth->last.bids, &next.bids, -1);
    end_message(&update_json);
    /* the book has changed below the levels that are shown */
    if (changes == 0 && depth->last.version != 0)
        return;

    begin_message(&full_json, topic, true, next.version, time);
    json_put_key(&full_json, "asks");
    put_side(&full_json, &next.asks);
    json_put_key(&full_json, "bids");
    put_side(&full_json, &next.bids);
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
    server_publish(&message);
    swap_depth(&depth->last, &next);
}

/*
 * The queries.
 */

static void on_depth(rpc_pool_reply *reply, void *privdata)
{
    depth_topic *depth = privdata;
    if (reply->status == RPC_POOL_SHUTDOWN)
        return;
    depth->asked = false;
    double time;
    if (reply->status != RPC_POOL_OK || reply->pkg->result != 0) {
        const topic_t *topic = topic_at(depth->topic);
        log_error("the depth of market %u, step %s, can't be had: %s", topic->market_id, topic->step, reply->message);
        /* the scan asks again */
        depth->again = true;
        return;
    }
    if (read_depth(reply->pkg, &next, &time) < 0) {
        log_error("a depth of the engine that can't be read");
        return;
    }
    if (depth->active && next.version != depth->last.version)
        publish_depth(depth, time);
    if (depth->active && depth->again)
        ask_depth(depth);
}

/* order.depth: market_id, limit, interval */
static void ask_depth(depth_topic *depth)
{
    if (depth->asked) {
        depth->again = true;
        return;
    }
    const topic_t *topic = topic_at(depth->topic);
    char body[64];
    snprintf(body, sizeof(body), "[%u,%u,\"%s\"]", topic->market_id, settings.depth_levels, topic->step);
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = CMD_ORDER_DEPTH;
    pkg.body = body;
    pkg.body_size = strlen(body);
    if (rpc_pool_call(engine_pool, 0, &pkg, on_depth, depth) < 0) {
        /* the engine is away: the scan asks again */
        depth->again = true;
        return;
    }
    depth->asked = true;
    depth->again = false;
}

/* the topics that are used since the last look, and those that are not any
 * more; and those whose query did not go */
static void on_scan(nw_timer *timer, void *privdata)
{
    for (uint32_t i = 0; i < topic_count(); i++) {
        depth_topic *depth = depth_topics[i];
        if (depth == NULL)
            continue;
        bool used = topic_used(i);
        if (used && !depth->active) {
            depth->active = true;
            ask_depth(depth);
        } else if (used && depth->again && !depth->asked) {
            ask_depth(depth);
        } else if (!used && depth->active) {
            depth->active = false;
            depth->last.version = 0;
            depth->last.asks.count = 0;
            depth->last.bids.count = 0;
            server_forget(i);
        }
    }
}

/*
 * The port that says which depth is new.
 */

static void ask_market(uint32_t market_id)
{
    const market_topics *market = topic_find_market(market_id);
    if (market == NULL)
        return;
    for (uint32_t i = market->depth; i < market->depth + market->depth_count; i++) {
        if (depth_topics[i]->active)
            ask_depth(depth_topics[i]);
    }
}

/* [[market_id, version, time], ...] */
static void on_notify(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->command != CMD_DEPTH_NOTIFY)
        return;
    json_val *list = json_parse(pkg->body, pkg->body_size, 0, NULL);
    for (size_t i = 0; i < json_arr_size(list); i++) {
        uint64_t market_id;
        if (json_arr_get_uint(json_arr_get(list, i), 0, &market_id) == 0)
            ask_market((uint32_t)market_id);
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
        ask_market(topic_market_at(i)->market_id);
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

static int init_sides(depth_t *depth)
{
    depth->asks.levels = calloc(settings.depth_levels, sizeof(level_t));
    depth->bids.levels = calloc(settings.depth_levels, sizeof(level_t));
    if (depth->asks.levels == NULL || depth->bids.levels == NULL)
        return -1;
    return 0;
}

static void free_sides(depth_t *depth)
{
    free(depth->asks.levels);
    free(depth->bids.levels);
}

static int init_depth_topics(void)
{
    depth_topics = calloc(topic_count(), sizeof(depth_topic *));
    if (depth_topics == NULL)
        return -1;
    for (uint32_t i = 0; i < topic_count(); i++) {
        if (topic_at(i)->kind != TOPIC_DEPTH)
            continue;
        depth_topics[i] = calloc(1, sizeof(depth_topic));
        if (depth_topics[i] == NULL)
            return -1;
        depth_topics[i]->topic = i;
        if (init_sides(&depth_topics[i]->last) < 0)
            return -1;
    }
    return init_sides(&next);
}

int init_depth(rpc_pool *engine, void (*on_connected)(void))
{
    engine_pool = engine;
    on_notify_connected = on_connected;
    json_writer_init(&full_json, 0);
    json_writer_init(&update_json, 0);
    if (init_depth_topics() < 0)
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
    for (uint32_t i = 0; i < topic_count(); i++) {
        if (depth_topics[i] == NULL)
            continue;
        free_sides(&depth_topics[i]->last);
        free(depth_topics[i]);
    }
    free(depth_topics);
    free_sides(&next);
    json_writer_clear(&full_json);
    json_writer_clear(&update_json);
}
