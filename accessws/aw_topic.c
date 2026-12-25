/*
 * The topics, see aw_topic.h.
 */

# include <stdlib.h>
# include <string.h>

# include "aw_config.h"
# include "aw_topic.h"
# include "ut_misc.h"

/* made by the main thread before the workers, then only read */
static topic_t       *topics;
static uint32_t       count;
static market_topics *markets;
static uint32_t       market_count;
static uint32_t       all_tickers;
static uint32_t       first_private;

/* of each topic, changed by the workers and read by the main thread: atomic */
static uint32_t      *users;

static uint32_t add_topic(topic_kind kind, uint32_t market_id)
{
    topics[count].kind = kind;
    topics[count].market_id = market_id;
    count++;
    return count - 1;
}

/* a depth of every number of levels */
static int add_step(market_topics *market, const char *step)
{
    for (uint32_t i = 0; i < settings.depth_levels_count; i++) {
        topic_t *topic = &topics[add_topic(TOPIC_DEPTH, market->market_id)];
        topic->levels = settings.depth_levels[i];
        topic->step = strdup(step);
        if (topic->step == NULL)
            return -1;
    }
    market->step_count++;
    return 0;
}

static int add_market(const json_val *node)
{
    uint64_t id;
    ERR_RET_LN(json_obj_get_uint(node, "id", &id));
    const json_val *steps = json_obj_get(node, "depth_steps");
    if (!json_is_arr(steps) || id == 0 || id > UINT32_MAX)
        return -1;
    market_topics *market = &markets[market_count];
    market_count++;
    market->market_id = (uint32_t)id;
    market->depth = count;
    ERR_RET_LN(add_step(market, "0"));
    for (size_t i = 0; i < json_arr_size(steps); i++) {
        const char *step;
        ERR_RET_LN(json_arr_get_str(steps, i, &step));
        ERR_RET_LN(add_step(market, step));
    }
    market->trades = add_topic(TOPIC_TRADES, market->market_id);
    market->ticker = add_topic(TOPIC_TICKER, market->market_id);
    return 0;
}

int init_topic(const json_val *market_list)
{
    if (!json_is_arr(market_list))
        return -1;
    size_t market_total = json_arr_size(market_list);
    size_t topic_total = 1 + PRIVATE_CHANNEL_COUNT;
    for (size_t i = 0; i < market_total; i++) {
        size_t steps = 1 + json_arr_size(json_obj_get(json_arr_get(market_list, i), "depth_steps"));
        topic_total += steps * settings.depth_levels_count + 2;
    }
    topics = calloc(topic_total, sizeof(topic_t));
    users = calloc(topic_total, sizeof(uint32_t));
    markets = calloc(market_total + 1, sizeof(market_topics));
    if (topics == NULL || users == NULL || markets == NULL)
        return -1;
    for (size_t i = 0; i < market_total; i++) {
        if (add_market(json_arr_get(market_list, i)) < 0)
            return -1;
    }
    all_tickers = add_topic(TOPIC_TICKERS, 0);
    first_private = count;
    for (int i = 0; i < PRIVATE_CHANNEL_COUNT; i++)
        add_topic(TOPIC_PRIVATE, 0);
    return 0;
}

void fini_topic(void)
{
    for (uint32_t i = 0; i < count; i++)
        free(topics[i].step);
    free(topics);
    free(users);
    free(markets);
}

uint32_t topic_count(void)
{
    return count;
}

const topic_t *topic_at(uint32_t topic)
{
    return &topics[topic];
}

uint32_t topic_tickers(void)
{
    return all_tickers;
}

uint32_t topic_private(private_channel channel)
{
    return first_private + channel;
}

uint32_t topic_market_count(void)
{
    return market_count;
}

const market_topics *topic_market_at(uint32_t index)
{
    return &markets[index];
}

/* a hundred markets or a thousand: no table for it */
const market_topics *topic_find_market(uint32_t market_id)
{
    for (uint32_t i = 0; i < market_count; i++) {
        if (markets[i].market_id == market_id)
            return &markets[i];
    }
    return NULL;
}

uint32_t topic_find_depth(uint32_t market_id, uint32_t levels, const char *step)
{
    const market_topics *market = topic_find_market(market_id);
    if (market == NULL)
        return TOPIC_NONE;
    uint32_t end = market->depth + market->step_count * settings.depth_levels_count;
    for (uint32_t i = market->depth; i < end; i++) {
        if (topics[i].levels == levels && strcmp(topics[i].step, step) == 0)
            return i;
    }
    return TOPIC_NONE;
}

void topic_enter(uint32_t topic)
{
    __atomic_add_fetch(&users[topic], 1, __ATOMIC_RELAXED);
}

void topic_leave(uint32_t topic)
{
    __atomic_sub_fetch(&users[topic], 1, __ATOMIC_RELAXED);
}

bool topic_used(uint32_t topic)
{
    return __atomic_load_n(&users[topic], __ATOMIC_RELAXED) > 0;
}
