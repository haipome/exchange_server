/*
 * Fee rates by user: the default ones of the main configuration, and the
 * special ones of fee.json, which the cli can load again while running.
 */

# ifndef _ME_FEE_H_
# define _ME_FEE_H_

# include <stdint.h>
# include <stddef.h>

# include "ut_dec.h"

typedef struct fee_rate {
    dec_t taker;
    dec_t maker;
} fee_rate;

/* read fee.json (a missing file is an empty table). -1 on failure, with
 * the reason on stderr */
int init_fee(const char *path);

/*
 * The rates of a user, at this moment. Any thread, no lock: the table is
 * never changed, a reload publishes a new one and frees the old one some
 * seconds later, when no thread can still be reading it.
 */
void fee_get(uint32_t user_id, fee_rate *rate);

/* read the file again and use it from now on. On the thread of the main
 * loop (the cli). -1 and a message in err if the file is not good: the
 * table in use stays */
int fee_reload(char *err, size_t err_size);

/* number of users with special rates */
size_t fee_special_count(void);

# endif
