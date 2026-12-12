/*
 * The writer threads, which change the state, and the reader threads,
 * which look at it. A user goes to writer user_id % writer_num, so that
 * its requests are done in the order they came.
 */

# ifndef _ME_WRITER_H_
# define _ME_WRITER_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>

# include "me_server.h"

int init_writer(void);
int init_reader(void);

/* queue a task; -1 if the queue is full */
int writer_post(uint32_t user_id, const me_task *task, size_t size);
int reader_post(const me_task *task, size_t size);

/* a task for every writer (flush marks), or for every writer and reader
 * (snapshot barriers): waits for room, it is not to be dropped */
void writer_post_all(const me_task *task);
void worker_post_all(const me_task *task);

/* the next binlog round: a flush mark to every writer. final: the last
 * one, before the stop */
void writer_flush_round(bool final);

/* stop the threads once their queues are done: readers, then writers */
void fini_reader(void);
void fini_writer(void);

/* tasks waiting in the queues, for the status */
uint32_t writer_pending(void);
uint32_t reader_pending(void);

# endif
