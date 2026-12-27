/*
 * The answers of Redis: what those of every query have.
 */

# ifndef _KR_ANSWER_H_
# define _KR_ANSWER_H_

# include "as_redis.h"
# include "ut_json.h"

/* 0, the code of the error to answer with, or -1 if the thread ends, and its
 * connections are closed already */
int answer_code(as_redis_status status);

/* "last_id": 0 for a market with no trade */
void answer_put_last_id(json_writer *json, const redisReply *answer);

# endif
