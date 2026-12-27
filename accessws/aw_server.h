/*
 * The server: the connections of the clients, what they subscribed to, and
 * the messages to them.
 */

# ifndef _AW_SERVER_H_
# define _AW_SERVER_H_

# include <stddef.h>
# include <stdint.h>

/*
 * A message to all that are on a topic.
 *
 * Of a topic with a state (the depth, a ticker) full is all of it, for who
 * comes later, and update what has changed since prev_version; of one with
 * none (trades) full is NULL. The versions make a chain: a worker thread that
 * missed a message sees that prev_version is not what it has.
 */
typedef struct message_t {
    uint32_t    topic;
    uint64_t    version;            /* not 0 */
    uint64_t    prev_version;       /* of the message before, 0 for the first: all get full */
    const char *full;
    size_t      full_size;
    const char *update;
    size_t      update_size;
} message_t;

/* make the worker threads, and listen. After init_topic. -1 on failure */
int init_server(void);

/* the main thread: to every worker thread, and from there to the clients */
void server_publish(const message_t *message);

/* what the main thread hands to the workers, but for the messages of topics */
typedef enum post_kind {
    POST_TOPIC,
    POST_PRIVATE_MESSAGES,          /* private_on_messages */
    POST_BALANCES_CHANGED,          /* private_on_changes */
    POST_BALANCES_UNKNOWN,          /* private_on_unknown */
    POST_NOTHING,                   /* only its sequence: a post before it was missed */
} post_kind;

/* the main thread: data to every worker thread, for the function of its kind */
void server_post(post_kind kind, const void *data, size_t size);

/* the main thread: nobody is on the topic, and its state is not kept up to
 * date any more: the worker threads forget it */
void server_forget(uint32_t topic);

/* tell the clients that the server goes, and end the loop in a second */
void stop_server(void);

/* after the loop */
void fini_server(void);

# endif
