/*
 * The consumer: the trades of the engine, from Kafka.
 */

# ifndef _KW_CONSUMER_H_
# define _KW_CONSUMER_H_

# include <stdint.h>

/* a place in Kafka: the last message of each partition, -1 for none */
typedef struct place_t {
    int64_t    *offsets;
    int32_t     count;
} place_t;

/* join the group and read. on_bad is called for a message that is not a
 * trade, after which no other comes. -1 with a bad cfg */
int init_consumer(void (*on_bad)(void));

/* where it is: all before is counted. NULL without memory */
place_t *consumer_place(void);
void place_release(place_t *place);

/* Redis has all up to that place. It is acked ack_delay seconds later. Takes
 * place */
void consumer_place_written(place_t *place);

/* read on, if it was stopped as Redis was behind */
void consumer_continue(void);

/* read nothing more */
void consumer_stop(void);

void fini_consumer(void);

# endif
