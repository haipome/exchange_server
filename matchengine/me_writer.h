/*
 * The writer threads, which change the state. The orders of a market go to
 * the writer of the market (market_t.writer, see me_market.c): one of its
 * own for a dedicated market, else one of the writer_num shared writers,
 * so that the book of a market is worked on by one thread and its lock is
 * not fought over. asset.update goes to the shared writer user_id %
 * writer_num. The requests of a market are done in the order they came;
 * those of a user on two markets, or an order and an asset.update, may not
 * be. The readers are in me_reader.h.
 */

# ifndef _ME_WRITER_H_
# define _ME_WRITER_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>

# include "me_server.h"

int init_writer(void);

/* writer threads in all: market_dedicated_count() + writer_num. Known once
 * the markets are read */
int writer_count(void);

/*
 * The replies of the writers and their output wait for the binlog to hold
 * their requests: a reply that says done is kept, a crash or not. On a
 * writer thread, writer_defer keeps a copy of data, to go with
 * reply_release (me_server.h) or message_release (me_message.h) once the
 * binlog is written up to the sequence number of the end of its request;
 * if the binlog breaks first, the reply goes as failed and the event is
 * dropped. false on any other thread: it is to go at once.
 */
enum {
    WRITER_DEFER_REPLY = 1,
    WRITER_DEFER_EVENT,
};
bool writer_defer(uint32_t kind, const void *data, size_t size);

/* the binlog was written further, or broke: the writers let go of what
 * waits. From the thread of the binlog */
void writer_notify(void);

/* queue a task on the writer of a market, or on the shared writer of a
 * user; -1 if the queue is full */
int writer_post_market(const market_t *m, const me_task *task, size_t size);
int writer_post_user(uint32_t user_id, const me_task *task, size_t size);

/* a task for every writer (flush marks, snapshot barriers): waits for
 * room, it is not to be dropped */
void writer_post_all(const me_task *task);

/* the next binlog round: a flush mark to every writer. final: the last
 * one, before the stop */
void writer_flush_round(bool final);

/* stop the threads once their queues are done (after the readers) */
void fini_writer(void);

/* tasks waiting in the queues, for the status */
uint32_t writer_pending(void);

# endif
