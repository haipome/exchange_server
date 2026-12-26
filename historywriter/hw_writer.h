/*
 * The tables: the messages of Kafka, in batches, into MySQL.
 */

# ifndef _HW_WRITER_H_
# define _HW_WRITER_H_

# include <stdbool.h>

# include "as_kafka.h"
# include "hw_config.h"

/* connect to MySQL, in the background. on_wrong is called if it turns out to be
 * read only, after which nothing more is written. -1 without memory */
int init_writer(void (*on_wrong)(void));

/* a message for the table of kind. It is acked (consumer_ack) once its rows
 * are written. -1 if it is not what the engine writes, or without memory:
 * nothing of it is kept then */
int writer_add(history_kind kind, as_kafka_record *record);

/* a table has as much to send as it may: Kafka is not to be read on until
 * consumer_continue is called */
bool writer_full(void);

/* the end, once nothing is added any more: send what there is without a
 * wait. writer_idle says when all of it is written */
void writer_flush(void);
bool writer_idle(void);

/* what is not written by then is not acked, and read again at the next start */
void fini_writer(void);

# endif
