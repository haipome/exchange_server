/*
 * The queries: the statement of each, and its rows as JSON. No state, for
 * any thread.
 */

# ifndef _HR_QUERY_H_
# define _HR_QUERY_H_

# include <stdint.h>

# include "as_mysql.h"
# include "ut_define.h"
# include "ut_json.h"

/* bytes of a statement at most */
# define QUERY_SQL_SIZE     2048

/* what is asked. 0, or "" for the business, is no condition */
typedef struct history_query {
    uint32_t command;               /* one of those of the history reader, see ut_define.h */
    uint32_t user_id;
    uint32_t market_id;
    uint32_t asset_id;
    uint32_t side;
    char     business[BUSINESS_NAME_MAX_LEN + 1];
    uint64_t order_id;
    uint64_t start_time;            /* microseconds; from this one on */
    uint64_t end_time;              /* up to, and not, this one */
    uint64_t before_id;             /* only rows with a smaller id */
    uint32_t limit;
} history_query;

/* the statement of a query. It has a ? for the business, if there is one,
 * and no other */
void query_sql(const history_query *query, char *sql, size_t size);

/* the rows, as the "result" of the reply */
void query_result(const history_query *query, MYSQL_RES *res, json_writer *json);

# endif
