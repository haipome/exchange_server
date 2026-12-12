/*
 * The writer threads, which change the state: a user goes to writer
 * user_id % writer_num, so that its requests are done in the order they
 * came. The readers are in me_reader.h.
 */

# ifndef _ME_WRITER_H_
# define _ME_WRITER_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>

# include "me_server.h"

int init_writer(void);

/* queue a task; -1 if the queue is full */
int writer_post(uint32_t user_id, const me_task *task, size_t size);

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
