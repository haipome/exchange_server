/*
 * The answers of Redis, see kr_answer.h.
 */

# include <stdlib.h>

# include "kr_answer.h"
# include "ut_define.h"

int answer_code(as_redis_status status)
{
    switch (status) {
    case AS_REDIS_OK:
        return 0;
    case AS_REDIS_ERROR:
        return ERR_INTERNAL;
    case AS_REDIS_CONN_LOST:
        return ERR_SERVICE_UNAVAILABLE;
    case AS_REDIS_TIMEOUT:
        return ERR_SERVICE_TIMEOUT;
    case AS_REDIS_SHUTDOWN:
        return -1;
    }
    return ERR_INTERNAL;
}

void answer_put_last_id(json_writer *json, const redisReply *answer)
{
    uint64_t last_id = 0;
    if (answer->type == REDIS_REPLY_STRING)
        last_id = strtoull(answer->str, NULL, 10);
    json_add_uint(json, "last_id", last_id);
}
