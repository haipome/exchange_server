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

int init_message(void);
/* write what is queued and stop */
void fini_message(void);

/* an order that ended (filled, or cancelled after it was filled in part) */
void message_order(const order_t *order);

/* a trade: role of the taker by its side; money is price x amount, truncated */
void message_trade(double time, uint64_t trade_id, const market_t *m, uint32_t taker_side,
        const order_t *ask, const order_t *bid, dec_t price, dec_t amount, dec_t money,
        dec_t ask_fee, const asset_t *ask_fee_asset, dec_t bid_fee, const asset_t *bid_fee_asset);

/* a change of the total of a balance: change < 0 for what went out;
 * balance is the available one after it. detail is JSON text or NULL */
void message_balance(double time, uint32_t user_id, const asset_t *asset, const char *business,
        dec_t change, dec_t balance, const char *detail);

/* the same for a trade: the detail (market, order, trade) is put into text
 * by the thread of the output, not by the writer that holds the market */
void message_trade_balance(double time, uint32_t user_id, const asset_t *asset, const char *business,
        dec_t change, dec_t balance, const market_t *m, uint64_t order_id, uint64_t trade_id);

/* events dropped because the queue was full */
uint64_t message_dropped(void);

# endif
