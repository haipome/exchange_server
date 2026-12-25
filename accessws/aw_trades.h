/*
 * The trades: from Kafka, gathered for a moment, to those who are on the
 * trades of a market.
 */

# ifndef _AW_TRADES_H_
# define _AW_TRADES_H_

/* read the trades from now on. -1 on failure */
int init_trades(void);

void fini_trades(void);

# endif
