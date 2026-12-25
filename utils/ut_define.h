/*
 * Definitions shared by the services: rpc commands, error codes, limits.
 */

# ifndef _UT_DEFINE_H_
# define _UT_DEFINE_H_

/*
 * rpc commands. The body of a request is a JSON array of parameters, the
 * body of a reply {"error": null or {"code", "message"}, "result", "id"}.
 * The numbers are those of coinex.
 */
# define CMD_ASSET_LIST             101
# define CMD_ASSET_QUERY            103
# define CMD_ASSET_UPDATE           104

# define CMD_ORDER_PUT_LIMIT        201
# define CMD_ORDER_PUT_MARKET       202
# define CMD_ORDER_CANCEL           203
# define CMD_ORDER_DEPTH            205
# define CMD_ORDER_PENDING          206
# define CMD_ORDER_PENDING_DETAIL   207
# define CMD_DEPTH_NOTIFY           208 /* pushed by the server: the depth of markets is new */

# define CMD_MARKET_LIST            301
# define CMD_MARKET_STATUS          303

/* of the history reader */
# define CMD_HISTORY_ORDERS         401
# define CMD_HISTORY_ORDER_DETAIL   402
# define CMD_HISTORY_TRADES         403
# define CMD_HISTORY_ORDER_TRADES   404
# define CMD_HISTORY_BALANCES       405

/* of the K-line reader */
# define CMD_KLINE_QUERY            501
# define CMD_KLINE_TICKER           502
# define CMD_KLINE_TICKERS          503
# define CMD_KLINE_TRADES           504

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
