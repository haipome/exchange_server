/*
 * The binlog: every change of the state (a balance, an order, a market, a
 * business id), as its new value, with a sequence number. See
 * doc/matchengine_design.md, 9.
 */

# ifndef _ME_BINLOG_H_
# define _ME_BINLOG_H_

# include <stdint.h>
# include <stdbool.h>
# include <stddef.h>

struct balance_t;
struct order_t;
struct market_t;
struct funds_key;

enum {
    BINLOG_BALANCE   = 1,   /* user, asset, available, frozen */
    BINLOG_ORDER     = 2,   /* an order in the book, all of it: new or changed */
    BINLOG_ORDER_DEL = 3,   /* an order out of the book */
    BINLOG_MARKET    = 4,   /* status and last price of a market */
    BINLOG_FUNDS     = 5,   /* a business id done */
    BINLOG_GLOBAL    = 6,   /* the counters of order, trade and balance ids: in a snapshot only */
};

/* the last sequence number given, atomic */
extern uint64_t binlog_index;

/*
 * Records. They are written to a buffer of the calling thread, which must
 * be a writer (binlog_thread_init), under the lock of what changed: the
 * sequence numbers of one user, one order, one market are then in the
 * order of the changes. Before init_binlog (while the state is restored)
 * they are ignored.
 */
void binlog_balance(uint32_t user_id, uint32_t asset_id, const struct balance_t *b);
void binlog_order(const struct order_t *order);
void binlog_order_del(const struct market_t *m, uint64_t order_id);
void binlog_market(const struct market_t *m);
void binlog_funds(const struct funds_key *key, double time);

/*
 * The payloads of the records, for the snapshot, which is made of them:
 * pack one (room for BINLOG_RECORD_MAX bytes is enough), and apply one
 * while the state is restored (-1 if it is damaged).
 */
# define BINLOG_RECORD_MAX 1024
void binlog_pack_balance(void **p, size_t *left, uint32_t user_id, uint32_t asset_id, const struct balance_t *b);
void binlog_pack_order(void **p, size_t *left, const struct order_t *order);
void binlog_pack_market(void **p, size_t *left, const struct market_t *m);
void binlog_pack_funds(void **p, size_t *left, const struct funds_key *key, double time);
void binlog_pack_global(void **p, size_t *left);
int binlog_apply(uint8_t type, void *p, size_t left);

/* the buffer of writer thread `writer`, 0 to writer_count() - 1 */
int binlog_thread_init(int writer);
void binlog_thread_fini(void);

/*
 * In a writer thread, after each task: the records it made since the last
 * call are one request, which the files get whole or not at all.
 */
void binlog_request_end(void);

/*
 * Restore: apply every record with a sequence number above `from` (the one
 * of the snapshot), in order, a segment at a time, and set binlog_index
 * to the last one. A segment cut short or damaged at the end of the last
 * file is cut off the file. Returns the number of records applied, -1 if
 * the files are damaged.
 */
int64_t binlog_replay(uint64_t from);

/* after the restore: the binlog thread and the file to write */
int init_binlog(void);

/*
 * In a writer thread, at a flush task: the id counters if they moved, then
 * the buffer to the binlog thread with the watermark (the watermark alone
 * if the buffer is empty). The binlog thread takes the batches of the
 * writers in the order they came, a round once every writer has handed
 * one; all the rounds that are ready go to the file in one write. With
 * final, every record handed over is written.
 */
void binlog_flush_round(bool final);

/*
 * In a writer thread, right after the snapshot barrier: hand the buffer
 * over, with the sequence number of the snapshot as the watermark. The
 * binlog thread ends a segment at it, and the next segment starts a new
 * file: the snapshot <index>.snap goes on with binlog/<index + 1>.bin.
 */
void binlog_snapshot_flush(uint64_t index);

/* stop the binlog thread once the writers have handed their last batch
 * (final round): everything is written */
void fini_binlog(void);

/* delete the files whose records are all <= index: before the oldest
 * snapshot kept. On the main thread */
void binlog_clean(uint64_t index);

/* the binlog could not write a record: nothing more is written, and the
 * requests that change the state are to be refused. Any thread */
bool binlog_broken(void);

/* the last sequence number in the files (and fdatasync'ed, with
 * binlog_fsync): a request whose records are all up to it is kept. Any
 * thread */
uint64_t binlog_written(void);

# endif
