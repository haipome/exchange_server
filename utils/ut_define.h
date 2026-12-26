/*
 * Definitions shared by the services: rpc commands, error codes, limits.
 */

# ifndef _UT_DEFINE_H_
# define _UT_DEFINE_H_

/*
 * rpc commands. The body of a request is a JSON array of parameters, the
 * body of a reply {"error": null or {"code", "message"}, "result", "id"}.
 * The method of JSON-RPC has the same words: CMD_DEPTH_QUERY is depth.query.
 */
# define CMD_ASSET_LIST             101
# define CMD_ASSET_QUERY            103
# define CMD_ASSET_UPDATE           104

# define CMD_ORDER_PUT_LIMIT        201
# define CMD_ORDER_PUT_MARKET       202
# define CMD_ORDER_CANCEL           203
# define CMD_ORDER_BOOK             204
# define CMD_DEPTH_QUERY            205
# define CMD_ORDER_PENDING          206
# define CMD_ORDER_PENDING_DETAIL   207
# define CMD_DEPTH_NOTIFY           208 /* pushed by the server: the depth of markets is new */
# define CMD_ASSET_NOTIFY           209 /* pushed by the server: balances have changed */

# define CMD_MARKET_LIST            301
# define CMD_MARKET_STATUS          303

/* of the history reader */
# define CMD_ORDER_FINISHED         401
# define CMD_ORDER_FINISHED_DETAIL  402
# define CMD_TRADE_QUERY_USER       403
# define CMD_TRADE_QUERY_ORDER      404
# define CMD_ASSET_HISTORY          405

/* of the K-line reader */
# define CMD_KLINE_QUERY            501
# define CMD_TICKER_QUERY           502
# define CMD_TICKER_LIST            503
# define CMD_TRADE_QUERY            504
# define CMD_TICKER_NOTIFY          505 /* pushed by the K-line writer: the tickers of all markets */

/* the greatest id of a market: the K-line writer has them in an array */
# define MARKET_ID_MAX      1000000

/* the topics of Kafka that the engine writes (matchengine/README.md, "Reply and
 * output fields"), and the others read */
# define KAFKA_TOPIC_ORDERS         "orders"
# define KAFKA_TOPIC_TRADES         "trades"
# define KAFKA_TOPIC_BALANCES       "balances"

/* of a user's trade, in the history and in what is pushed */
# define TRADE_ROLE_MAKER           1
# define TRADE_ROLE_TAKER           2

/* how an order ended, there too */
# define ORDER_FINISH_FILLED        1
# define ORDER_FINISH_CANCELLED     2
# define ORDER_FINISH_RETURNED      3   /* the rest of a market order */

/* id_by_minute.kind, in the tables of the history: whose ids. The time of an
 * order is that of its creation */
# define ID_KIND_ORDER         1
# define ID_KIND_TRADE         2
# define ID_KIND_BALANCE       3

/*
 * Error codes, in the "code" of the error of a reply.
 */
# define ERR_INVALID_ARGUMENT       1
# define ERR_INTERNAL               2
# define ERR_SERVICE_UNAVAILABLE    3
# define ERR_METHOD_NOT_FOUND       4
# define ERR_SERVICE_TIMEOUT        5   /* sent to the service, and no reply: done or not, nobody knows */
# define ERR_AUTH_REQUIRED          6   /* for a user who has said who it is */
# define ERR_AUTH_FAILED            7
# define ERR_SERVICE_BUSY           8   /* a queue is full: try again */
# define ERR_TOO_MANY               9   /* more than one client may have */
# define ERR_BALANCE_NOT_ENOUGH     10
# define ERR_AMOUNT_TOO_SMALL       11
# define ERR_ORDER_NOT_FOUND        12
# define ERR_USER_NOT_MATCH         13
# define ERR_REPEAT_UPDATE          14  /* the business id was done already */
# define ERR_MARKET_SUSPENDED       15
# define ERR_NO_LIQUIDITY           16  /* a market order and nothing on the other side */

/*
 * Sides of an order.
 */
# define MARKET_ORDER_SIDE_ASK      1
# define MARKET_ORDER_SIDE_BID      2

/*
 * Types of an order.
 */
# define MARKET_ORDER_TYPE_LIMIT    1
# define MARKET_ORDER_TYPE_MARKET   2   /* takes what the other side has, never rests */

/*
 * Limits of names in requests.
 */
# define ASSET_NAME_MAX_LEN         15
# define MARKET_NAME_MAX_LEN        31
# define BUSINESS_NAME_MAX_LEN      31
# define SOURCE_MAX_LEN             31

/* the user who receives the fees */
# define SYSTEM_USER                0

# endif
