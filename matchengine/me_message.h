/*
 * The output in place of Kafka and a history database: orders, trades and
 * the balance history, one JSON object a line, in files of message_dir,
 * a file an hour, kept message_keep_days days. See
 * doc/matchengine_design.md, 11.
 *
 * Only what has substance: an order once it ends, if it was filled at all; a
 * change of a balance only when its total changes (not freezing, not
 * locking). The writer threads hand the events over, a thread of its own
 * puts them into text and files.
 */

# ifndef _ME_MESSAGE_H_
# define _ME_MESSAGE_H_

# include <stdint.h>

# include "me_order.h"

/* the last balance id given: the writers take the next ones, atomically,
 * when they make a line of the balance history (message_balance). Saved
 * with the counters of order and trade ids, see me_binlog.h */
extern uint64_t balance_id_last;

int init_message(void);
/* write what is queued and stop */
void fini_message(void);

/* an order that ended (filled, or cancelled after it was filled in part) */
void message_order(const order_t *order);

/* a trade: role of the taker by its side; money is price x amount, truncated */
void message_trade(double time, uint64_t trade_id, const market_t *m, uint32_t taker_side,
        const order_t *ask, const order_t *bid, dec_t price, dec_t amount, dec_t money,
        dec_t ask_fee, const asset_t *ask_fee_asset, dec_t bid_fee, const asset_t *bid_fee_asset);

/* a line of the history of balances: a change of the total of a balance,
 * by asset.update or by a trade */
typedef struct balance_line {
    double          time;
    uint32_t        user_id;
    const asset_t  *asset;
    const char     *business;   /* asset.update: the name it was given; a trade: "trade" or "fee" */
    dec_t           change;     /* < 0 for what went out */
    dec_t           balance;    /* the available one after it */
    const char     *detail;     /* asset.update: the detail it was given, JSON text; NULL for none */
    const market_t *market;     /* a trade: its market, order and trade; NULL for none */
    uint64_t        order_id;
    uint64_t        trade_id;
} balance_line;

/* a line of the history of balances; none for the system user, who gets
 * the fees of every trade. The detail of a trade is put into text by the
 * thread of the output, not by the writer that holds the market */
void message_balance(const balance_line *line);

/* an event a writer kept until the binlog held its request (me_writer.h),
 * to the queue of the output now */
void message_release(const void *ev, size_t size);
/* one the binlog broke before: dropped, and counted */
void message_discard(void);

/* events dropped: the binlog broke before them. A full queue drops none,
 * the writer waits */
uint64_t message_dropped(void);

/* bytes of the queue of the output in use, of message_queue. Any thread */
size_t message_queue_used(void);

/* past this percent of message_queue in use, changes are refused */
# define MESSAGE_QUEUE_REFUSE_PCT   80

# endif
