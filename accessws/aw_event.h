/*
 * The events of the engine, from Kafka: the trades, to those who are on the
 * trades of a market, and to their two users; the finished orders, to theirs.
 */

# ifndef _AW_EVENT_H_
# define _AW_EVENT_H_

/* read the events from now on. -1 on failure */
int init_event(void);

void fini_event(void);

# endif
