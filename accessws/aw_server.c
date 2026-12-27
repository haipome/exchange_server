/*
 * The server: the connections of the clients, what they subscribed to, and
 * the messages to them.
 *
 * Threads: the main thread accepts, and makes the messages (aw_depth.c,
 * aw_event.c, aw_ticker.c): each is written, and compressed, once, and
 * handed to every worker thread. A worker thread has its own connections and
 * its own table of who is on which topic, and sends each message to those of
 * its own that want it, with no lock.
 *
 * A worker keeps the state of every topic that has one, as it was told last.
 * Who subscribes gets it at once, and after it the updates: so all who are on
 * a topic, on one worker, are at the version the worker has. If a message did
 * not come to a worker (its queue was full), the next does not follow on what
 * it has, and the worker sends the whole state in place of the update. The
 * main thread knows that a message did not come to all, and posts it again a
 * moment later, if none of its topic has followed: who has it passes over it. A
 * client that reads too slowly is closed, and never misses a message.
 */

# include <errno.h>
# include <inttypes.h>
# include <stdlib.h>
# include <string.h>

# include "aw_auth.h"
# include "aw_client.h"
# include "aw_config.h"
# include "aw_private.h"
# include "aw_server.h"
# include "aw_topic.h"
# include "nw_timer.h"
# include "ut_define.h"
# include "ut_jsonrpc.h"

/* seconds before what did not come to every worker is posted again */
# define REPOST_INTERVAL    0.5

/* what a worker thread has of a topic */
typedef struct topic_slot {
    client_t  **clients;            /* its connections that are on it */
    uint32_t    count;
    uint32_t    room;
    uint64_t    version;            /* of the last message, 0 for none */
    char       *full;               /* the state, NULL if there is none */
} topic_slot;

/* the head of what nw_hub_post carries for a topic: the full text with its
 * \0, the update, and the update compressed come after it */
typedef struct post_head {
    uint32_t    kind;               /* post_kind */
    uint32_t    topic;
    uint32_t    forget;             /* only that: see server_forget */
    uint64_t    version;
    uint64_t    prev_version;
    size_t      full_size;          /* 0 for a topic with no state */
    size_t      update_size;
    size_t      deflated_size;      /* 0 if it is not compressed */
} post_head;

/* the head for every other kind, the data come after it. sequence: one more
 * for each, so that a worker sees when it has missed one */
typedef struct data_head {
    uint32_t    kind;               /* post_kind */
    uint32_t    sequence;
} data_head;

/* the last message of a topic, that did not come to every worker */
typedef struct unsent_message {
    char       *data;               /* NULL for none */
    size_t      size;
} unsent_message;

/* of the main thread */
static nw_ws_svr      *ws_svr;
static uint32_t        data_sequence;
static unsent_message *unsent;          /* of each topic */
static uint32_t        unsent_count;
static bool            data_unsent;     /* the last post of the other kinds did not come to every worker */
static nw_timer        repost_timer;

/* of each worker thread */
static __thread topic_slot *slots;
static __thread json_writer reply_json;
static __thread uint32_t    last_sequence;

/*
 * The worker threads: the subscriptions.
 */

/* the place of a topic in the list of the connection, -1 if it is not on it */
static int find_subscription(const client_t *client, uint32_t topic)
{
    for (uint32_t i = 0; i < client->count; i++) {
        if (client->subscriptions[i].topic == topic)
            return (int)i;
    }
    return -1;
}

static int grow_subscriptions(client_t *client)
{
    if (client->count < client->room)
        return 0;
    uint32_t room = client->room * 2 + 4;
    subscription *list = realloc(client->subscriptions, room * sizeof(subscription));
    if (list == NULL)
        return -1;
    client->subscriptions = list;
    client->room = room;
    return 0;
}

static int grow_slot(topic_slot *slot)
{
    if (slot->count < slot->room)
        return 0;
    uint32_t room = slot->room * 2 + 4;
    client_t **clients = realloc(slot->clients, room * sizeof(client_t *));
    if (clients == NULL)
        return -1;
    slot->clients = clients;
    slot->room = room;
    return 0;
}

/* 0, or the code of the error */
static int enter_topic(client_t *client, uint32_t topic)
{
    if (find_subscription(client, topic) >= 0)
        return 0;
    topic_slot *slot = &slots[topic];
    if (grow_subscriptions(client) < 0)
        return ERR_INTERNAL;
    if (grow_slot(slot) < 0)
        return ERR_INTERNAL;
    client->subscriptions[client->count].topic = topic;
    client->subscriptions[client->count].place = slot->count;
    client->count++;
    slot->clients[slot->count] = client;
    slot->count++;
    if (slot->count == 1)
        topic_enter(topic);
    return 0;
}

/* index: in the list of the connection */
static void leave_topic(client_t *client, int index)
{
    subscription left = client->subscriptions[index];
    client->count--;
    client->subscriptions[index] = client->subscriptions[client->count];

    /* the last of the topic takes the place of this one */
    topic_slot *slot = &slots[left.topic];
    slot->count--;
    client_t *last = slot->clients[slot->count];
    if (last != client) {
        slot->clients[left.place] = last;
        last->subscriptions[find_subscription(last, left.topic)].place = left.place;
    }
    if (slot->count == 0)
        topic_leave(left.topic);
}

/*
 * The worker threads: the requests of a client.
 */

static void send_reply(client_t *client)
{
    const char *text = json_writer_data(&reply_json, NULL);
    if (text == NULL) {
        /* the client waits for its own timeout */
        log_error("no memory for a reply");
        return;
    }
    nw_ws_send_text(client->ses, text);
}

void client_reply_error(client_t *client, const uint64_t *id, int code)
{
    log_debug("ws: %s, user %u, id %"PRIu64": refused: %s", nw_sock_human_addr(&client->ses->peer_addr),
            client->user_id, id == NULL ? 0 : *id, jsonrpc_error_text(code));
    jsonrpc_put_error(&reply_json, code, id);
    send_reply(client);
}

void client_reply(client_t *client, uint64_t id, int code, const char *result)
{
    if (code != 0) {
        client_reply_error(client, &id, code);
        return;
    }
    jsonrpc_begin_result(&reply_json);
    json_put_str(&reply_json, result);
    jsonrpc_end_result(&reply_json, id);
    send_reply(client);
}

/* the time here, in seconds since the epoch with decimals */
static void reply_time(client_t *client, uint64_t id)
{
    jsonrpc_begin_result(&reply_json);
    json_put_real(&reply_json, nw_loop_now());
    jsonrpc_end_result(&reply_json, id);
    send_reply(client);
}

/* market_id, levels, step */
static uint32_t read_depth_topic(const json_val *params)
{
    /* market_id: one of the engine */
    uint32_t market_id;
    if (jsonrpc_get_uint32(params, 0, &market_id) < 0)
        return TOPIC_NONE;
    /* levels: one of settings.depth_levels */
    uint32_t levels;
    if (jsonrpc_get_uint32(params, 1, &levels) < 0)
        return TOPIC_NONE;
    /* step: "0", or one of the depth_steps of the market */
    const char *step;
    if (json_arr_get_str(params, 2, &step) < 0)
        return TOPIC_NONE;
    return topic_find_depth(market_id, levels, step);
}

/* the topic of the market that is item i of the params */
static uint32_t read_market_topic(topic_kind kind, const json_val *params, uint32_t i)
{
    uint32_t market_id;
    if (jsonrpc_get_uint32(params, i, &market_id) < 0)
        return TOPIC_NONE;
    const market_topics *market = topic_find_market((uint32_t)market_id);
    if (market == NULL)
        return TOPIC_NONE;
    if (kind == TOPIC_TRADES)
        return market->trades;
    return market->ticker;
}

/* how many topics the params of a request name: a depth is one, trades and
 * tickers have a market each, and no market at all is the tickers of all */
static uint32_t count_topics(topic_kind kind, const json_val *params)
{
    if (kind == TOPIC_DEPTH)
        return 1;
    if (kind == TOPIC_TICKER && json_arr_size(params) == 0)
        return 1;
    return (uint32_t)json_arr_size(params);
}

/* topic i of the params, TOPIC_NONE if it is wrong */
static uint32_t read_topic(topic_kind kind, const json_val *params, uint32_t i)
{
    if (kind == TOPIC_DEPTH)
        return read_depth_topic(params);
    if (kind == TOPIC_TICKER && json_arr_size(params) == 0)
        return topic_tickers();
    return read_market_topic(kind, params, i);
}

/* 0, or the code of the error. added: the topics it is not on yet, one that
 * is named twice counted twice */
static int check_topics(const client_t *client, topic_kind kind, const json_val *params, uint32_t *added)
{
    uint32_t count = count_topics(kind, params);
    if (count == 0)
        return ERR_INVALID_ARGUMENT;
    if (count > settings.max_subscriptions)
        return ERR_TOO_MANY;
    *added = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t topic = read_topic(kind, params, i);
        if (topic == TOPIC_NONE)
            return ERR_INVALID_ARGUMENT;
        if (find_subscription(client, topic) < 0)
            (*added)++;
    }
    return 0;
}

/* is topic i of the params named before it too */
static bool is_repeated(topic_kind kind, const json_val *params, uint32_t i)
{
    uint32_t topic = read_topic(kind, params, i);
    for (uint32_t j = 0; j < i; j++) {
        if (read_topic(kind, params, j) == topic)
            return true;
    }
    return false;
}

/* all the topics of a request, or none of them. The state of each comes right
 * after the reply, once, if there is one: so also to who is on the topic already,
 * and asks for it again. If there is none yet the main thread sees that the
 * topic is used now, and publishes it */
static void do_subscribe(client_t *client, uint64_t id, topic_kind kind, const json_val *params)
{
    uint32_t added;
    int code = check_topics(client, kind, params, &added);
    if (code == 0 && client->count + added > settings.max_subscriptions)
        code = ERR_TOO_MANY;
    uint32_t count = count_topics(kind, params);
    for (uint32_t i = 0; code == 0 && i < count; i++)
        code = enter_topic(client, read_topic(kind, params, i));
    client_reply(client, id, code, "success");
    for (uint32_t i = 0; code == 0 && i < count; i++) {
        const topic_slot *slot = &slots[read_topic(kind, params, i)];
        if (slot->full != NULL && !is_repeated(kind, params, i))
            nw_ws_send_text(client->ses, slot->full);
    }
}

static void do_unsubscribe(client_t *client, uint64_t id, topic_kind kind, const json_val *params)
{
    uint32_t added;
    int code = check_topics(client, kind, params, &added);
    uint32_t count = count_topics(kind, params);
    for (uint32_t i = 0; code == 0 && i < count; i++) {
        int index = find_subscription(client, read_topic(kind, params, i));
        if (index >= 0)
            leave_topic(client, index);
    }
    client_reply(client, id, code, "success");
}

/* a channel of the user of the connection: nothing comes at once, as the
 * client has what is there from HTTP */
static void do_private_subscribe(client_t *client, uint64_t id, private_channel channel)
{
    int code = ERR_AUTH_REQUIRED;
    if (client->user_id != 0)
        code = private_enter(client, channel);
    client_reply(client, id, code, "success");
}

static void do_private_unsubscribe(client_t *client, uint64_t id, private_channel channel)
{
    private_leave(client, channel);
    client_reply(client, id, 0, "success");
}

/* params: the token */
static void do_auth(client_t *client, uint64_t id, const json_val *params)
{
    const char *token;
    int code = ERR_INVALID_ARGUMENT;
    if (json_arr_get_str(params, 0, &token) == 0)
        code = auth_start(client, id, token);
    /* else the reply comes with the answer of the web site */
    if (code != 0)
        client_reply_error(client, &id, code);
}

/* text: the whole request. Not that of server.auth: a token is a secret */
static void log_request(const client_t *client, const char *method, const char *text, size_t size)
{
    if (strcmp(method, "server.auth") == 0) {
        text = method;
        size = strlen(method);
    }
    log_trace("ws: %s, user %u: %.*s", nw_sock_human_addr(&client->ses->peer_addr), client->user_id, (int)size, text);
}

static void on_request(client_t *client, uint64_t id, const char *method, const json_val *params)
{
    if (strcmp(method, "server.ping") == 0)
        client_reply(client, id, 0, "pong");
    else if (strcmp(method, "server.time") == 0)
        reply_time(client, id);
    else if (strcmp(method, "server.auth") == 0)
        do_auth(client, id, params);
    else if (strcmp(method, "depth.subscribe") == 0)
        do_subscribe(client, id, TOPIC_DEPTH, params);
    else if (strcmp(method, "depth.unsubscribe") == 0)
        do_unsubscribe(client, id, TOPIC_DEPTH, params);
    else if (strcmp(method, "trade.subscribe") == 0)
        do_subscribe(client, id, TOPIC_TRADES, params);
    else if (strcmp(method, "trade.unsubscribe") == 0)
        do_unsubscribe(client, id, TOPIC_TRADES, params);
    else if (strcmp(method, "ticker.subscribe") == 0)
        do_subscribe(client, id, TOPIC_TICKER, params);
    else if (strcmp(method, "ticker.unsubscribe") == 0)
        do_unsubscribe(client, id, TOPIC_TICKER, params);
    else if (strcmp(method, "asset.subscribe") == 0)
        do_private_subscribe(client, id, PRIVATE_ASSET);
    else if (strcmp(method, "asset.unsubscribe") == 0)
        do_private_unsubscribe(client, id, PRIVATE_ASSET);
    else if (strcmp(method, "order.subscribe") == 0)
        do_private_subscribe(client, id, PRIVATE_ORDER);
    else if (strcmp(method, "order.unsubscribe") == 0)
        do_private_unsubscribe(client, id, PRIVATE_ORDER);
    else if (strcmp(method, "trade.subscribe_user") == 0)
        do_private_subscribe(client, id, PRIVATE_TRADE);
    else if (strcmp(method, "trade.unsubscribe_user") == 0)
        do_private_unsubscribe(client, id, PRIVATE_TRADE);
    else
        client_reply_error(client, &id, ERR_METHOD_NOT_FOUND);
}

static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    client_t *client = nw_ws_privdata(ses);
    if (binary) {
        log_debug("ws: %s: not text, closed", nw_sock_human_addr(&ses->peer_addr));
        nw_ws_close(ses, NW_WS_CLOSE_UNSUPPORTED, "text only");
        return;
    }
    /* it checks the UTF-8 too */
    json_val *root = json_parse(data, size, 0, NULL);
    if (root == NULL) {
        log_debug("ws: %s: not JSON, closed", nw_sock_human_addr(&ses->peer_addr));
        nw_ws_close(ses, NW_WS_CLOSE_INVALID_DATA, "not JSON");
        return;
    }
    /* id: an integer of 0 or more, given back in the reply */
    uint64_t id;
    const char *method = json_get_str(json_obj_get(root, "method"));
    const json_val *params = json_obj_get(root, "params");
    if (json_obj_get_uint(root, "id", &id) < 0) {
        client_reply_error(client, NULL, ERR_INVALID_ARGUMENT);
    } else if (method == NULL || !json_is_arr(params)) {
        client_reply_error(client, &id, ERR_INVALID_ARGUMENT);
    } else {
        log_request(client, method, data, size);
        on_request(client, id, method, params);
    }
    json_free(root);
}

static void on_open(nw_ses *ses)
{
    client_t *client = nw_ws_privdata(ses);
    client->ses = ses;
    log_debug("ws: connection from %s", nw_sock_human_addr(&ses->peer_addr));
}

static void on_close(nw_ses *ses)
{
    client_t *client = nw_ws_privdata(ses);
    log_debug("ws: connection from %s closed, code %d: user %u, %u subscriptions", nw_sock_human_addr(&ses->peer_addr),
            nw_ws_close_code(ses), client->user_id, client->count);
    auth_cancel(client);
    private_leave_all(client);
    while (client->count > 0)
        leave_topic(client, (int)client->count - 1);
}

static void *on_privdata_alloc(void *svr)
{
    return calloc(1, sizeof(client_t));
}

static void on_privdata_free(void *svr, void *privdata)
{
    client_t *client = privdata;
    free(client->subscriptions);
    free(client);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    log_info("ws: %s: %s", nw_sock_human_addr(&ses->peer_addr), msg);
}

/*
 * The worker threads: the messages of the main thread.
 */

static void send_full(topic_slot *slot)
{
    for (uint32_t i = 0; i < slot->count; i++)
        nw_ws_send_text(slot->clients[i]->ses, slot->full);
}

static void send_update(topic_slot *slot, const post_head *head, const char *update)
{
    const char *deflated = NULL;
    if (head->deflated_size > 0)
        deflated = update + head->update_size;
    for (uint32_t i = 0; i < slot->count; i++)
        nw_ws_send_deflated(slot->clients[i]->ses, false, update, head->update_size, deflated, head->deflated_size);
}

/* messages of a topic with no state were lost: nothing makes up for them but
 * a new start of the client */
static void close_clients(topic_slot *slot)
{
    log_error("messages were lost on their way to this thread: %u connections closed", slot->count);
    for (uint32_t i = 0; i < slot->count; i++)
        nw_ws_close(slot->clients[i]->ses, NW_WS_CLOSE_SERVER_ERROR, "messages lost, connect again");
}

static void on_topic_post(const void *data)
{
    post_head head;
    memcpy(&head, data, sizeof(head));
    const char *full = (const char *)data + sizeof(head);
    const char *update = full;
    if (head.full_size > 0)
        update = full + head.full_size + 1;
    topic_slot *slot = &slots[head.topic];
    if (!head.forget && head.version == slot->version)
        return;             /* posted again for another worker */
    bool follows = slot->version != 0 && slot->version == head.prev_version;
    /* of a topic with no state: every worker has all, from the first on, whose
     * prev_version is 0 */
    bool missed = slot->version != head.prev_version;
    slot->version = head.version;
    if (head.forget || head.full_size > 0) {
        free(slot->full);
        slot->full = NULL;
    }
    if (head.forget)
        return;

    if (head.full_size == 0) {
        if (missed)
            close_clients(slot);
        else
            send_update(slot, &head, update);
        return;
    }
    slot->full = malloc(head.full_size + 1);
    if (slot->full == NULL) {
        log_error("no memory for the state of a topic");
        slot->version = 0;
        return;
    }
    memcpy(slot->full, full, head.full_size + 1);
    if (follows)
        send_update(slot, &head, update);
    else
        send_full(slot);
}

static void on_data_post(const void *data, size_t size)
{
    data_head head;
    memcpy(&head, data, sizeof(head));
    data = (const char *)data + sizeof(head);
    size -= sizeof(head);
    if (head.sequence != last_sequence + 1)
        private_on_lost();
    last_sequence = head.sequence;
    switch (head.kind) {
    case POST_PRIVATE_MESSAGES:
        private_on_messages(data, size);
        break;
    case POST_BALANCES_CHANGED:
        private_on_changes(data, size);
        break;
    case POST_BALANCES_UNKNOWN:
        private_on_unknown();
        break;
    case POST_NOTHING:
        break;
    }
}

static void on_hub_post(nw_ws_svr *svr, uint32_t index, const void *data, size_t size)
{
    uint32_t kind;
    memcpy(&kind, data, sizeof(kind));
    if (kind == POST_TOPIC)
        on_topic_post(data);
    else
        on_data_post(data, size);
}

/*
 * The worker threads: start and stop.
 */

static int on_thread_start(nw_ws_svr *svr, uint32_t index)
{
    if (auth_thread_start() < 0) {
        log_error("worker %u can't be started: no HTTP client", index);
        return -1;
    }
    if (private_thread_start() < 0) {
        log_error("worker %u can't be started: no pool of the engine", index);
        return -1;
    }
    slots = calloc(topic_count(), sizeof(topic_slot));
    if (slots == NULL) {
        log_error("worker %u can't be started: no memory for %u topics", index, topic_count());
        return -1;
    }
    json_writer_init(&reply_json, 0);
    log_info("worker %u started", index);
    return 0;
}

static void on_thread_stop(nw_ws_svr *svr, uint32_t index)
{
    auth_thread_stop();
    private_thread_stop();
    if (slots == NULL)
        return;
    for (uint32_t i = 0; i < topic_count(); i++) {
        free(slots[i].clients);
        free(slots[i].full);
    }
    free(slots);
    json_writer_clear(&reply_json);
}

/*
 * The main thread.
 */

static void drop_unsent(uint32_t topic)
{
    if (unsent[topic].data == NULL)
        return;
    free(unsent[topic].data);
    unsent[topic].data = NULL;
    unsent_count--;
}

/* a message of a topic to every worker. Takes data: kept, to be posted again,
 * if it did not come to all */
static void post_topic(uint32_t topic, char *data, size_t size)
{
    /* the one before is of no use any more: a worker that has not got it sees
     * that by this one */
    drop_unsent(topic);
    if (nw_hub_post(ws_svr->hub, data, size) == 0) {
        free(data);
        return;
    }
    log_error("a message of topic %u did not come to every worker thread: its queue is full", topic);
    unsent[topic].data = data;
    unsent[topic].size = size;
    unsent_count++;
    nw_timer_start(&repost_timer);
}

static void on_repost(nw_timer *timer, void *privdata)
{
    if (data_unsent)
        server_post(POST_NOTHING, NULL, 0);     /* its sequence shows the gap */
    for (uint32_t i = 0; unsent_count > 0 && i < topic_count(); i++) {
        if (unsent[i].data == NULL)
            continue;
        char *data = unsent[i].data;
        unsent[i].data = NULL;
        unsent_count--;
        post_topic(i, data, unsent[i].size);
    }
}

static void post(const post_head *head, const message_t *message, const void *deflated)
{
    size_t size = sizeof(*head) + head->full_size + 1 + head->update_size + head->deflated_size;
    char *buf = malloc(size);
    if (buf == NULL) {
        log_error("no memory for a message of topic %u", head->topic);
        return;
    }
    char *p = buf;
    memcpy(p, head, sizeof(*head));
    p += sizeof(*head);
    if (head->full_size > 0) {
        memcpy(p, message->full, head->full_size);
        p += head->full_size;
        *p = '\0';
        p++;
    }
    if (head->update_size > 0) {
        memcpy(p, message->update, head->update_size);
        p += head->update_size;
    }
    if (head->deflated_size > 0) {
        memcpy(p, deflated, head->deflated_size);
        p += head->deflated_size;
    }
    post_topic(head->topic, buf, (size_t)(p - buf));
}

void server_publish(const message_t *message)
{
    post_head head;
    memset(&head, 0, sizeof(head));
    head.topic = message->topic;
    head.version = message->version;
    head.prev_version = message->prev_version;
    if (message->full != NULL)
        head.full_size = message->full_size;
    head.update_size = message->update_size;

    void *deflated = NULL;
    if (settings.svr.deflate && message->update_size >= settings.svr.deflate_min_size)
        deflated = nw_ws_deflate(message->update, message->update_size, settings.svr.deflate_level, &head.deflated_size);
    if (deflated == NULL || head.deflated_size >= head.update_size)
        head.deflated_size = 0;
    log_trace("topic %u: version %"PRIu64", %zu bytes, %zu compressed", head.topic, head.version, head.update_size,
            head.deflated_size);
    post(&head, message, deflated);
    free(deflated);
}

void server_post(post_kind kind, const void *data, size_t size)
{
    data_sequence++;
    data_head head = { .kind = kind, .sequence = data_sequence };
    char *buf = malloc(sizeof(head) + size);
    if (buf == NULL) {
        log_error("no memory for a post of kind %d, %zu bytes", kind, size);
        return;
    }
    memcpy(buf, &head, sizeof(head));
    if (size > 0)
        memcpy(buf + sizeof(head), data, size);
    data_unsent = nw_hub_post(ws_svr->hub, buf, sizeof(head) + size) < 0;
    if (data_unsent) {
        log_error("a post of kind %d did not come to every worker thread: its queue is full", kind);
        nw_timer_start(&repost_timer);
    }
    free(buf);
}

void server_forget(uint32_t topic)
{
    post_head head;
    memset(&head, 0, sizeof(head));
    head.topic = topic;
    head.forget = 1;
    post(&head, NULL, NULL);
}

int init_server(void)
{
    unsent = calloc(topic_count(), sizeof(unsent_message));
    if (unsent == NULL)
        return -1;
    nw_timer_set(&repost_timer, REPOST_INTERVAL, false, on_repost, NULL);
    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_open = on_open;
    type.on_message = on_message;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;
    type.on_privdata_alloc = on_privdata_alloc;
    type.on_privdata_free = on_privdata_free;
    type.on_thread_start = on_thread_start;
    type.on_thread_stop = on_thread_stop;
    type.on_hub_post = on_hub_post;
    ws_svr = nw_ws_svr_create(&settings.svr, &type, NULL);
    if (ws_svr == NULL)
        return -1;
    if (nw_ws_svr_start(ws_svr) < 0) {
        log_error("can't listen: %s", strerror(errno));
        return -1;
    }
    for (uint32_t i = 0; i < settings.svr.bind_count; i++)
        log_info("ws listens on %s", nw_sock_human_addr(&settings.svr.binds[i].addr));
    return 0;
}

void stop_server(void)
{
    if (ws_svr == NULL) {
        /* the markets are not known yet: there are no clients */
        nw_loop_break();
        return;
    }
    if (nw_ws_svr_shutdown(ws_svr) < 0) {
        log_error("no memory to stop in good order: the clients are cut off");
        nw_loop_break();
        return;
    }
    nw_loop_break_later(NW_WS_SHUTDOWN_TIMEOUT);
}

void fini_server(void)
{
    nw_timer_stop(&repost_timer);
    if (ws_svr != NULL)
        nw_ws_svr_release(ws_svr);
    for (uint32_t i = 0; unsent != NULL && i < topic_count(); i++)
        free(unsent[i].data);
    free(unsent);
}
