# historyreader

Answers the queries of a user's history: finished orders, trades and balance changes, from the MySQL that [`historywriter`](../historywriter/README.md) writes. The design is in [`doc/history_design.md`](../doc/history_design.md). It has no state: any number of them may run, on replicas of MySQL.

## Build and run

Needs libev and MariaDB Connector/C (`apt-get install libev-dev libmariadb-dev`).

```
make                                # builds ../asnw and ../utils first; SAN=1 or TSAN=1 for the sanitizers
./historyreader config.json
```

## rpc

The protocol of the matching engine: the body of a request is a JSON array, the reply `{"error", "result", "id"}`. [`accesshttp`](../accesshttp/README.md) has the methods.

| Method | Command | Parameters | Result |
|---|---|---|---|
| `order.finished` | 401 | `user_id, market_id, side, start_time, end_time, before_id, limit` | A page of orders |
| `order.finished_detail` | 402 | `user_id, order_id` | The order, `null` if it is not there |
| `trade.query_user` | 403 | `user_id, market_id, side, start_time, end_time, before_id, limit` | A page of trades |
| `trade.query_order` | 404 | `user_id, order_id, before_id, limit` | A page of the trades of an order |
| `asset.history` | 405 | `user_id, asset_id, business, start_time, end_time, before_id, limit` | A page of balance changes |

- `market_id`, `side` and `asset_id` 0, and `business` `""`, are for all.
- `start_time` and `end_time` are seconds since the epoch, with decimals or not: from `start_time` on, and before `end_time`; 0 is no bound. The time of an order is that of its creation (`ctime`).
- **A page** is `{"records": [...], "next": id}`, the newest first. `before_id` is 0 for the first page, then the `next` of the page before; `next` is 0 after the last. `limit` is 1 to 100; a page of trades may have one more, as the two rows of a trade of a user with itself are never on two pages.
- Every query is of one user, and the caller says who: the reader checks no one.
- An order: `id, market_id, type, side, finish, ctime, mtime, price, amount, filled_stock, filled_money, money_fee, stock_fee, source`, as the engine's, and `finish`: 1 filled, 2 cancelled, 3 the rest of a market order returned. Only orders that had a trade are here.
- A trade: `id, time, market_id, side, role, order_id, price, amount, money, fee, fee_asset_id`; `role` is 1 maker, 2 taker.
- A balance change: `id, time, asset_id, business, business_id, change, balance, detail`; see the output `balances` in [`matchengine/README.md`](../matchengine/README.md).
- Markets and assets have their ids only; `market.list` and `asset.list` of the engine have the names. Amounts have no zeros at their end.
- What has just happened is here some tenths of a second later: ask the engine for it (`order.pending_detail`).

Errors: 1 invalid argument; 3 service unavailable (MySQL is away, or too many queries wait for it); 5 service timeout; 2 internal error (MySQL refused the query, the log says why). Any of them can be asked again.

## Config

| Key | |
|---|---|
| `log` | As the engine's; see "Logs" |
| `svr` | As the engine's; `thread_count` at least 1 |
| `mysql.host`, `port`, `user`, `password`, `database` | A replica, or the primary |
| `mysql.pool_size` | Connections of each thread, default 4 |
| `mysql.max_waiting` | Queries of a thread that may wait for a connection, default 10000: more are refused |
| `mysql.timeout` | Seconds a query may take, the wait included, default 10: set it to less than its caller waits, 3 say |

The test is that of [`historywriter`](../historywriter/README.md).

## Logs

The levels are those of the engine (`matchengine/README.md`); `log.levels` sets them.

| Level | What |
|------|------|
| `error`, `fatal` | MySQL away, a query that failed or took too long, with its SQL |
| `warn` | A query that took 1 s or more, the wait for a connection included; queries refused, as MySQL is away or too many wait for it: a line a second at most, with how many |
| `info` | The start, with the config, and the stop; connections |
| `debug` | Each query, with its SQL and time; each request refused, with the reason |
| `trace` | Each request as it comes |
