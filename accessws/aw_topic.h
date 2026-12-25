/*
 * The topics: everything that can be subscribed to.
 *
 * They are made once, from the list of markets of the engine, before the
 * worker threads: then all is only read, but for the count of the users of a
 * topic. A topic is known by its number, 0 to topic_count() - 1.
 */

# ifndef _AW_TOPIC_H_
# define _AW_TOPIC_H_

# include <stdbool.h>
# include <stdint.h>

# include "ut_json.h"

typedef enum topic_kind {
    TOPIC_DEPTH,                    /* of a market, so many levels, merged by a price step */
    TOPIC_TRADES,                   /* of a market */
    TOPIC_TICKER,                   /* of a market */
    TOPIC_TICKERS,                  /* of all markets */
    TOPIC_PRIVATE,                  /* of a user: one for each channel, only to count who uses it */
} topic_kind;

/* what a user can have of its own, see aw_private.h */
typedef enum private_channel {
    PRIVATE_BALANCES,
    PRIVATE_ORDERS,
    PRIVATE_TRADES,
    PRIVATE_CHANNEL_COUNT,
} private_channel;

typedef struct topic_t {
    topic_kind  kind;
    uint32_t    market_id;          /* 0 for TOPIC_TICKERS */
    uint32_t    levels;             /* of TOPIC_DEPTH: of each side, one of settings.depth_levels */
    char       *step;               /* of TOPIC_DEPTH: "0" for not merged */
} topic_t;

/* the topics of a market */
typedef struct market_topics {
    uint32_t    market_id;
    uint32_t    depth;              /* the first of its depths: for each step, one for each of settings.depth_levels */
    uint32_t    step_count;
    uint32_t    trades;
    uint32_t    ticker;
} market_topics;

/* no topic of that kind */
# define TOPIC_NONE     UINT32_MAX

/* from the result of market.list. -1 if it is not that, or without memory */
int init_topic(const json_val *market_list);
void fini_topic(void);

uint32_t topic_count(void);
const topic_t *topic_at(uint32_t topic);
/* TOPIC_NONE if there is no such market, or number of levels, or step */
uint32_t topic_find_depth(uint32_t market_id, uint32_t levels, const char *step);
uint32_t topic_tickers(void);
uint32_t topic_private(private_channel channel);

uint32_t topic_market_count(void);
const market_topics *topic_market_at(uint32_t index);
const market_topics *topic_find_market(uint32_t market_id);

/*
 * How many worker threads have connections on a topic. A worker says when it
 * has the first, and when it has none left; the main thread asks, and gets
 * for the topics that are used only what it publishes. Any thread.
 */
void topic_enter(uint32_t topic);
void topic_leave(uint32_t topic);
bool topic_used(uint32_t topic);

# endif
