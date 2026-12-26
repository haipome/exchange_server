/*
 * The consumer: the topics of the engine, from Kafka, a member of a group.
 * Several writers of the same group share the partitions. Kafka keeps where
 * the group is: what was acked is committed every few seconds, and at the
 * stop. After a crash the messages since the last commit come again, and
 * their rows are there already (hw_batch.c).
 *
 * It runs on the main thread, and the threads of librdkafka behind it.
 */

# include <inttypes.h>
# include <stdbool.h>
# include <string.h>

# include "hw_consumer.h"
# include "hw_writer.h"
# include "ut_define.h"

static const char *const topics[HISTORY_KIND_COUNT] = {
    [HISTORY_ORDER]   = KAFKA_TOPIC_ORDERS,
    [HISTORY_TRADE]   = KAFKA_TOPIC_TRADES,
    [HISTORY_BALANCE] = KAFKA_TOPIC_BALANCES,
};

static as_kafka_consumer *consumer;
static void             (*on_bad_message)(void);
static bool               stopped;

/* the kind of what is in a topic, HISTORY_KIND_COUNT for none */
static history_kind find_kind(const char *topic)
{
    int kind = 0;
    while (kind < HISTORY_KIND_COUNT && strcmp(topics[kind], topic) != 0)
        kind++;
    return kind;
}

static void on_message(as_kafka_consumer *c, as_kafka_record *record)
{
    history_kind kind = find_kind(record->topic);
    if (kind == HISTORY_KIND_COUNT)
        return;
    log_trace("%s, partition %d, offset %"PRId64": %.*s", record->topic, record->partition, record->offset,
            (int)record->value_size, (const char *)record->value);
    if (writer_add(kind, record) < 0) {
        /* the engine writes none like it: to pass over it would lose a row
         * and tell nobody */
        log_fatal("%s, partition %d, offset %"PRId64": not a message of the engine, or no memory: %.*s", record->topic,
                record->partition, record->offset, (int)record->value_size, (const char *)record->value);
        consumer_stop();
        on_bad_message();
        return;
    }
    if (writer_full()) {
        log_warn("the tables have more than MySQL takes: Kafka is not read on");
        as_kafka_consumer_pause(c);
    }
}

static void on_error(const char *message)
{
    log_error("%s", message);
}

void consumer_ack(history_kind kind, int32_t partition, int64_t offset)
{
    const char *topic = topics[kind];
    if (as_kafka_ack(consumer, topic, partition, offset) < 0)
        log_info("%s, partition %d: another writer has it now, and reads again what this one wrote last", topic, partition);
}

void consumer_continue(void)
{
    if (stopped || !consumer->paused)
        return;
    log_info("Kafka is read again");
    as_kafka_consumer_resume(consumer);
}

void consumer_stop(void)
{
    stopped = true;
    as_kafka_consumer_pause(consumer);
}

int init_consumer(void (*on_bad)(void))
{
    on_bad_message = on_bad;
    as_kafka_consumer_cfg cfg = settings.kafka;
    cfg.on_message = on_message;
    cfg.on_error = on_error;
    consumer = as_kafka_consumer_create(&cfg, NULL);
    if (consumer == NULL)
        return -1;
    return as_kafka_subscribe(consumer, topics, HISTORY_KIND_COUNT);
}

void fini_consumer(void)
{
    as_kafka_consumer_release(consumer);
}
