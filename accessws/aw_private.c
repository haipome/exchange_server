/*
 * What is a user's own: its balances, its finished orders, its trades, to
 * those of its connections that want them.
 *
 * The main thread does not know who is connected. It hands what it gets to
 * every worker thread, and each picks out what is for a user of its own: a
 * look at a table that only it has, with no lock.
 *
 *   orders, trades   the main thread writes the message for the user (or for
 *                    each of the two of a trade), many in one post
 *   balances         the main thread passes on whose balances have changed,
 *                    as the engine tells it; the worker asks the engine for
 *                    them (asset.query), on a connection of its own
 *
 * If a notice of the engine may have been missed, as it was not connected,
 * the workers ask for all balances of all their users. If a query failed, all
 * those of its user are asked for again a moment later: the engine tells of a
 * change once.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "aw_config.h"
# include "aw_private.h"
# include "aw_server.h"
# include "nw_timer.h"
# include "ut_define.h"
# include "ut_dict.h"

/* seconds before the balances of a user that could not be had are asked for
 * again */
# define RETRY_INTERVAL     1.0
/* messages that wait for a flush go out when they are as big */
# define MESSAGES_SIZE_MAX  (1 << 20)

/* the head of a message in a post; the text, with its \0, follows */
typedef struct message_head {
    uint32_t    channel;
    uint32_t    user_id;
    uint32_t    size;               /* of the text, with its \0 */
} message_head;

/* a user of a worker: those of its connections that are on a channel */
typedef struct user_t {
    client_t  **clients;
    uint32_t    count;
    uint32_t    room;
    bool        ask_again;          /* its balances could not be had */
} user_t;

/* of the main thread: the messages for the next post */
static char    *messages;
static size_t   messages_size;
static size_t   messages_room;

/* of each worker thread */
static __thread dict_t     *users;      /* user id -> user_t */
static __thread uint32_t    channel_clients[PRIVATE_CHANNEL_COUNT];
static __thread rpc_pool   *engine;
static __thread json_writer balance_json;
static __thread nw_timer    retry_timer;    /* for the users with ask_again */

/*
 * The main thread.
 */

static int grow_messages(size_t size)
{
    if (messages_size + size <= messages_room)
        return 0;
    size_t room = messages_room * 2 + size;
    char *buf = realloc(messages, room);
    if (buf == NULL)
        return -1;
    messages = buf;
    messages_room = room;
    return 0;
}

void private_add(private_channel channel, uint32_t user_id, json_writer *json)
{
    size_t len;
    const char *text = json_writer_data(json, &len);
    message_head head = { .channel = channel, .user_id = user_id, .size = (uint32_t)len + 1 };
    if (text == NULL || grow_messages(sizeof(head) + head.size) < 0) {
        log_error("no memory for a message to user %u", user_id);
        return;
    }
    memcpy(messages + messages_size, &head, sizeof(head));
    memcpy(messages + messages_size + sizeof(head), text, head.size);
    messages_size += sizeof(head) + head.size;
    if (messages_size >= MESSAGES_SIZE_MAX)
        private_flush();
}

void private_flush(void)
{
    if (messages_size == 0)
        return;
    server_post(POST_PRIVATE_MESSAGES, messages, messages_size);
    messages_size = 0;
}

void private_balances_changed(const changed_balance *changes, size_t count)
{
    if (count > 0 && topic_used(topic_private(PRIVATE_ASSET)))
        server_post(POST_BALANCES_CHANGED, changes, count * sizeof(changed_balance));
}

void private_balances_unknown(void)
{
    server_post(POST_BALANCES_UNKNOWN, NULL, 0);
}

void private_fini(void)
{
    free(messages);
}

/*
 * The worker threads: who is there.
 */

static uint32_t user_hash(const void *key)
{
    return dict_hash_u32((uint32_t)(uintptr_t)key);
}

static int user_compare(const void *key1, const void *key2)
{
    return key1 != key2;
}

static void user_free(void *val)
{
    user_t *user = val;
    free(user->clients);
    free(user);
}

static user_t *find_user(uint32_t user_id)
{
    dict_entry *entry = dict_find(users, (void *)(uintptr_t)user_id);
    if (entry == NULL)
        return NULL;
    return entry->val;
}

static user_t *make_user(uint32_t user_id)
{
    user_t *user = calloc(1, sizeof(user_t));
    if (user == NULL)
        return NULL;
    if (dict_add(users, (void *)(uintptr_t)user_id, user) == NULL) {
        free(user);
        return NULL;
    }
    return user;
}

static int add_client(client_t *client)
{
    user_t *user = find_user(client->user_id);
    if (user == NULL)
        user = make_user(client->user_id);
    if (user == NULL)
        return -1;
    if (user->count == user->room) {
        uint32_t room = user->room * 2 + 1;
        client_t **clients = realloc(user->clients, room * sizeof(client_t *));
        if (clients == NULL)
            return -1;
        user->clients = clients;
        user->room = room;
    }
    user->clients[user->count] = client;
    user->count++;
    return 0;
}

static void remove_client(client_t *client)
{
    user_t *user = find_user(client->user_id);
    if (user == NULL)
        return;
    for (uint32_t i = 0; i < user->count; i++) {
        if (user->clients[i] == client) {
            user->count--;
            user->clients[i] = user->clients[user->count];
            break;
        }
    }
    if (user->count == 0)
        dict_delete(users, (void *)(uintptr_t)client->user_id);
}

int private_enter(client_t *client, private_channel channel)
{
    uint32_t bit = 1u << channel;
    if (client->channels & bit)
        return 0;
    if (client->channels == 0 && add_client(client) < 0)
        return ERR_INTERNAL;
    client->channels |= bit;
    channel_clients[channel]++;
    if (channel_clients[channel] == 1)
        topic_enter(topic_private(channel));
    return 0;
}

void private_leave(client_t *client, private_channel channel)
{
    uint32_t bit = 1u << channel;
    if ((client->channels & bit) == 0)
        return;
    client->channels &= ~bit;
    if (client->channels == 0)
        remove_client(client);
    channel_clients[channel]--;
    if (channel_clients[channel] == 0)
        topic_leave(topic_private(channel));
}

void private_leave_all(client_t *client)
{
    for (int i = 0; i < PRIVATE_CHANNEL_COUNT; i++)
        private_leave(client, i);
}

static bool has_channel(const user_t *user, private_channel channel)
{
    for (uint32_t i = 0; i < user->count; i++) {
        if (user->clients[i]->channels & (1u << channel))
            return true;
    }
    return false;
}

static void send_to_user(uint32_t user_id, private_channel channel, const char *text)
{
    const user_t *user = find_user(user_id);
    if (user == NULL)
        return;
    for (uint32_t i = 0; i < user->count; i++) {
        client_t *client = user->clients[i];
        if (client->channels & (1u << channel))
            nw_ws_send_text(client->ses, text);
    }
}

/*
 * The worker threads: orders and trades.
 */

void private_on_messages(const void *data, size_t size)
{
    const char *p = data;
    const char *end = p + size;
    while (p < end) {
        message_head head;
        memcpy(&head, p, sizeof(head));
        p += sizeof(head);
        send_to_user(head.user_id, head.channel, p);
        p += head.size;
    }
}

/*
 * The worker threads: balances.
 */

/* {"id": null, "method": "asset.notify", "params": [{asset_id, asset,
 * available, frozen}, ...]}, from the result of asset.query:
 * {"BTC": {"id", "available", "frozen"}, ...} */
static void send_balances(uint32_t user_id, const json_val *result)
{
    json_writer *json = &balance_json;
    json_writer_reset(json);
    json_begin_obj(json);
    json_add_null(json, "id");
    json_add_str(json, "method", "asset.notify");
    json_add_arr(json, "params");
    for (size_t i = 0; i < json_obj_size(result); i++) {
        const json_val *balance = json_obj_val(result, i);
        json_begin_obj(json);
        json_add_val(json, "asset_id", json_obj_get(balance, "id"));
        json_add_str(json, "asset", json_obj_key(result, i));
        json_add_val(json, "available", json_obj_get(balance, "available"));
        json_add_val(json, "frozen", json_obj_get(balance, "frozen"));
        json_end_obj(json);
    }
    json_end_arr(json);
    json_end_obj(json);
    const char *text = json_writer_data(json, NULL);
    if (text == NULL) {
        log_error("no memory for the balances of user %u", user_id);
        return;
    }
    send_to_user(user_id, PRIVATE_ASSET, text);
}

static void on_retry(nw_timer *timer, void *privdata);

/* the balances of a user could not be had: all of them are asked for again */
static void ask_again(uint32_t user_id)
{
    user_t *user = find_user(user_id);
    if (user == NULL)
        return;
    user->ask_again = true;
    if (nw_timer_active(&retry_timer))
        return;
    nw_timer_set(&retry_timer, RETRY_INTERVAL, false, on_retry, NULL);
    nw_timer_start(&retry_timer);
}

static void on_balances(rpc_pool_reply *reply, void *privdata)
{
    uint32_t user_id = (uint32_t)(uintptr_t)privdata;
    if (reply->status == RPC_POOL_SHUTDOWN)
        return;
    if (reply->status != RPC_POOL_OK || reply->pkg->result != 0) {
        if (reply->status == RPC_POOL_OK)
            log_error("the balances of user %u can't be had: error %u", user_id, reply->pkg->result);
        else
            log_error("the balances of user %u can't be had: %s", user_id, reply->message);
        ask_again(user_id);
        return;
    }
    json_val *root = json_parse(reply->pkg->body, reply->pkg->body_size, 0, NULL);
    const json_val *result = json_obj_get(root, "result");
    if (!json_is_obj(result))
        log_error("the balances of user %u can't be read", user_id);
    if (json_obj_size(result) > 0)
        send_balances(user_id, result);
    json_free(root);
}

/* asset.query: user_id[, asset_id]; asset_id 0 for all the user has */
static void ask_balances(uint32_t user_id, uint32_t asset_id)
{
    char body[32];
    if (asset_id == 0)
        snprintf(body, sizeof(body), "[%u]", user_id);
    else
        snprintf(body, sizeof(body), "[%u,%u]", user_id, asset_id);
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = CMD_ASSET_QUERY;
    pkg.body = body;
    pkg.body_size = strlen(body);
    if (rpc_pool_call(engine, user_id, &pkg, on_balances, (void *)(uintptr_t)user_id) < 0)
        ask_again(user_id);
}

static void on_retry(nw_timer *timer, void *privdata)
{
    dict_iterator iter;
    dict_entry *entry;
    dict_iter_init(&iter, users);
    while ((entry = dict_next(&iter)) != NULL) {
        user_t *user = entry->val;
        if (!user->ask_again)
            continue;
        user->ask_again = false;
        if (has_channel(user, PRIVATE_ASSET))
            ask_balances((uint32_t)(uintptr_t)entry->key, 0);
    }
}

void private_on_changes(const void *data, size_t size)
{
    for (size_t at = 0; at < size; at += sizeof(changed_balance)) {
        changed_balance change;
        memcpy(&change, (const char *)data + at, sizeof(change));
        const user_t *user = find_user(change.user_id);
        if (user != NULL && has_channel(user, PRIVATE_ASSET))
            ask_balances(change.user_id, change.asset_id);
    }
}

void private_on_unknown(void)
{
    dict_iterator iter;
    dict_entry *entry;
    uint32_t count = 0;
    dict_iter_init(&iter, users);
    while ((entry = dict_next(&iter)) != NULL) {
        if (!has_channel(entry->val, PRIVATE_ASSET))
            continue;
        ask_balances((uint32_t)(uintptr_t)entry->key, 0);
        count++;
    }
    if (count > 0)
        log_info("changes of balances may have been missed: all of %u users are asked for", count);
}

/* orders and trades may be missing, and nothing makes up for them but a new
 * start of the client; of the balances the last value is enough */
void private_on_lost(void)
{
    log_error("messages of users were lost on their way to this thread: their connections are closed");
    dict_iterator iter;
    dict_entry *entry;
    dict_iter_init(&iter, users);
    while ((entry = dict_next(&iter)) != NULL) {
        const user_t *user = entry->val;
        for (uint32_t i = 0; i < user->count; i++) {
            client_t *client = user->clients[i];
            if (client->channels & (1u << PRIVATE_ORDER | 1u << PRIVATE_TRADE))
                nw_ws_close(client->ses, NW_WS_CLOSE_SERVER_ERROR, "messages lost, connect again");
        }
    }
    private_on_unknown();
}

/*
 * The worker threads: start and stop.
 */

static void on_engine_connect(rpc_pool *pool, nw_ses *ses)
{
    log_info("%s: connected to %s, for the balances", pool->name, nw_sock_human_addr(&ses->peer_addr));
    /* what was asked for while it was away got no answer */
    private_on_unknown();
}

static void on_engine_close(rpc_pool *pool, nw_ses *ses)
{
    log_error("%s: connection to %s lost", pool->name, nw_sock_human_addr(&ses->peer_addr));
}

static void on_engine_error(rpc_pool *pool, const char *message)
{
    log_error("%s: %s", pool->name, message);
}

int private_thread_start(void)
{
    dict_types type;
    memset(&type, 0, sizeof(type));
    type.hash_function = user_hash;
    type.key_compare = user_compare;
    type.val_destructor = user_free;
    users = dict_create(&type, 1024);
    if (users == NULL)
        return -1;
    json_writer_init(&balance_json, 0);
    rpc_pool_cfg cfg = settings.matchengine;
    cfg.size = 1;
    cfg.on_connect = on_engine_connect;
    cfg.on_close = on_engine_close;
    cfg.on_error = on_engine_error;
    engine = rpc_pool_create(&cfg);
    if (engine == NULL)
        return -1;
    return 0;
}

void private_thread_stop(void)
{
    if (users == NULL)
        return;
    nw_timer_stop(&retry_timer);
    if (engine != NULL)
        rpc_pool_release(engine);
    dict_release(users);
    json_writer_clear(&balance_json);
}
