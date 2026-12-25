/*
 * The consumer: the topics of the engine, from Kafka.
 */

# ifndef _HW_CONSUMER_H_
# define _HW_CONSUMER_H_

# include <stdint.h>

# include "hw_config.h"

/* join the group and read. on_bad is called for a message that can't be
 * written, after which no other comes. -1 with a bad cfg */
int init_consumer(void (*on_bad)(void));

/* the messages of a topic up to this one, in this partition, are written:
 * after a restart they are not read again */
void consumer_ack(history_kind kind, int32_t partition, int64_t offset);

/* read on, if it was stopped as the tables were full */
void consumer_continue(void);

/* read nothing more */
void consumer_stop(void);

/* leave the group; what was acked is committed first */
void fini_consumer(void);

# endif
