/*
 * The reader threads, which look at the state: balances, depth, pending
 * orders, market status. A request goes to the less busy of two readers
 * in turn; what it needs is copied under the lock, the reply written
 * after it.
 */

# ifndef _ME_READER_H_
# define _ME_READER_H_

# include <stdint.h>
# include <stddef.h>

# include "me_server.h"

int init_reader(void);

/* queue a task; -1 if the queues are full */
int reader_post(const me_task *task, size_t size);

/* a task for every reader (snapshot barriers): waits for room */
void reader_post_all(const me_task *task);

/* stop the threads once their queues are done (before the writers) */
void fini_reader(void);

/* tasks waiting in the queues, for the status */
uint32_t reader_pending(void);

# endif
