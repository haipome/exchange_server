/*
 * A batch: an INSERT of many rows of one table, being put together, and the
 * messages of Kafka it comes from.
 */

# ifndef _HW_BATCH_H_
# define _HW_BATCH_H_

# include <stddef.h>
# include <stdint.h>
# include <stdio.h>

# include "hw_config.h"

typedef struct batch {
    history_kind kind;
    /* the statement: a stream into memory, text and text_size are what is in
     * it after a fflush */
    FILE        *sql;
    char        *text;
    size_t       text_size;
    uint32_t     row_count;
    /* what the ? of the statement stand for, in their order */
    char       **params;
    uint32_t     param_count;
    uint32_t     param_room;
    size_t       param_bytes;
    /* of the message added last: its id, and the time that was given,
     * microseconds */
    uint64_t     last_id;
    uint64_t     last_time;
    /* the last message of each partition that is in it, -1 for none */
    int64_t     *offsets;
    int32_t      partition_count;
    /* nw_loop_monotonic() of its first message */
    double       start;
} batch;

/* NULL without memory */
batch *batch_create(history_kind kind);
void batch_release(batch *b);

/* add the rows of a message of Kafka: one for an order or a balance change,
 * two for a trade. -1 if the message is not what the engine writes: nothing
 * of it is in the batch then */
int batch_add_message(batch *b, const char *data, size_t size);

/* the message was that one */
int batch_set_offset(batch *b, int32_t partition, int64_t offset);

/* bytes of the statement so far, params included */
size_t batch_size(const batch *b);

/* the end of the statement: nothing is added any more. -1 if it did not fit
 * into memory */
int batch_finish(batch *b);

# endif
