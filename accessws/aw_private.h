/*
 * What is a user's own: its balances, its finished orders, its trades, to
 * those of its connections that want them.
 */

# ifndef _AW_PRIVATE_H_
# define _AW_PRIVATE_H_

# include <stdbool.h>
# include <stddef.h>

# include "aw_client.h"
# include "aw_topic.h"
# include "ut_json.h"

/* a balance that has changed */
typedef struct changed_balance {
    uint32_t    user_id;
    uint32_t    asset_id;
} changed_balance;

/*
 * The main thread.
 */

/* a message for the connections of a user that are on the channel; it goes out
 * with others, at private_flush */
void private_add(private_channel channel, uint32_t user_id, json_writer *json);
void private_flush(void);
/* these have changed: the workers ask for those of their users */
void private_balances_changed(const changed_balance *changes, size_t count);
/* what has changed is not known: the workers ask for all of their users */
void private_balances_unknown(void);
void private_fini(void);

/*
 * The worker threads.
 */

/* before a worker has connections, and after */
int private_thread_start(void);
void private_thread_stop(void);

/* on a channel of its user, which it has: 0, or the code of an error */
int private_enter(client_t *client, private_channel channel);
void private_leave(client_t *client, private_channel channel);
void private_leave_all(client_t *client);

/* what the main thread has posted: see server_post */
void private_on_messages(const void *data, size_t size);
void private_on_changes(const void *data, size_t size);
void private_on_unknown(void);
/* a post was missed */
void private_on_lost(void);

# endif
