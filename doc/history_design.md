# History service design

The history of every user: finished orders, trades and balance changes, from the output of the matching engine, kept in MySQL (InnoDB) for the queries of users. It consists of three programs:

- **history writer:** one process. It reads the events of the engine and writes them to MySQL in batches.
- **history reader:** any number of processes, with no state of their own. They answer the queries of users from MySQL.
- **history cleaner:** one process. It deletes, user by user, what is beyond what a user keeps (section 7).

Why MySQL and not PostgreSQL: section 9.

Status: the writer (`historywriter/`) and the reader (`historyreader/`) are **implemented**, without what is marked *not yet*: the cleaner, the columnar database, and a few filters (section 5.1). Numbers marked "estimate" have not been measured.

---

## 1. Scope

**In scope**

- Finished orders, trades and balance changes of a user: newest first, filtered by market, side, asset, business and time, page by page.
- An order by its id, and the trades of an order.
- Writing every event once, through restarts and crashes.
- A limit of what each user keeps.

**Out of scope**

- Open orders, and orders that finished in the last few seconds: the engine answers for those (`order.pending_detail`, `doc/matchengine_design.md`, section 5).
- Statistics over all users, and history beyond what users keep: the trades also go to a columnar database (as for the K-lines, `doc/kline_design.md`), which is not queried here.
- Section 5.2 lists, with the queries that are here, those that are not, and where they go: deposits and withdrawals with what the chain knows of them, sums over many rows, exports, and lookups that name no user.

---

## 2. Overall structure

```
matching engine ── orders, trades, balances ──▶ Kafka ──▶ history writer ──▶ MySQL, one primary
                                                               │
                                                               └── trades ──▶ columnar database (statistics, archive)

clients ◀── gateway ◀── history readers (no state) ◀── MySQL (replicas)
                        history cleaner ──────────────▶ MySQL (primary)
```

The engine sends its events to Kafka, in the topics `orders`, `trades` and `balances` (see `matchengine/README.md`): orders and balance history keyed by user, trades by market. A message is never written twice by the engine; the writer may still read one twice (after a restart, from the last offsets its group committed: section 6.2), and its row is written once (section 6.1).

---

## 3. Principles

1. **Every query names a user.** The data is split by user, and every index begins with `user_id`.
2. **The primary key is (user_id, an id of the business).** InnoDB keeps a table in the order of its primary key, so the rows of a user lie together: a page of a query is a short scan of the primary key, the oldest rows of a user are one range to delete (section 7), and a row written twice is passed over (section 6.1).
3. **Rows are ordered by their id, not by time.** Order ids, trade ids and balance ids grow with time, so newest first is the id descending, and most queries need no index on time.
4. **Pages by cursor.** The next page is `id < the last id of the page before`, not `LIMIT offset, n`: a deep page costs what the first does.
5. **Ids, not names.** Markets and assets are stored by id, as the engine knows them: renaming one changes nothing here.
6. **One type for amounts: `DECIMAL(38,18)`.** The engine's numbers have at most 18 decimals, so any value of any asset fits, and a change of precision needs no change of the tables. Times are `BIGINT`, microseconds since the epoch, UTC.

---

## 4. Tables

**One database.** All the history is in one MySQL primary, with replicas for the readers. One primary takes the history of thousands of trades a second: a trade is two rows of `trade_history`, up to six of `balance_history` (for each side what it pays, what it gets and its fee) and, when an order ends, one of `order_history`, in batches of many rows a statement (estimate). Several databases are left for when one is not enough (section 10).

If one database is not enough, then congratulations: the exchange is a success, and the history can be split over several.

**Partitions.** The tables are in `historywriter/schema.sql`. Each is one partitioned table, `PARTITION BY HASH (user_id) PARTITIONS 100`: a row goes to partition `user_id % 100`, and a query or a delete with `user_id = ?` reads only that partition (partition pruning). Each partition is a table of its own on disk, with its own indexes. The application names the table, never a partition. MySQL asks that every unique key of a partitioned table holds the column it is partitioned by: every primary key here begins with `user_id`.

### 4.1 Finished orders

```sql
CREATE TABLE order_history (
    user_id       INT UNSIGNED     NOT NULL,
    order_id      BIGINT UNSIGNED  NOT NULL,
    market_id     INT UNSIGNED     NOT NULL,
    type          TINYINT UNSIGNED NOT NULL,   -- 1 limit, 2 market
    side          TINYINT UNSIGNED NOT NULL,   -- 1 ask, 2 bid
    finish        TINYINT UNSIGNED NOT NULL,   -- 1 filled, 2 cancelled, 3 a market order's rest returned
    create_time   BIGINT UNSIGNED  NOT NULL,   -- microseconds, UTC
    finish_time   BIGINT UNSIGNED  NOT NULL,
    price         DECIMAL(38,18)   NOT NULL,
    amount        DECIMAL(38,18)   NOT NULL,
    filled_stock  DECIMAL(38,18)   NOT NULL,
    filled_money  DECIMAL(38,18)   NOT NULL,
    money_fee     DECIMAL(38,18)   NOT NULL,
    stock_fee     DECIMAL(38,18)   NOT NULL,
    source        VARCHAR(31)      NOT NULL,   -- SOURCE_MAX_LEN of the engine
    PRIMARY KEY (user_id, order_id),
    KEY idx_user_market (user_id, market_id, order_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin
  PARTITION BY HASH (user_id) PARTITIONS 100;
```

The engine writes an order to the output once, when it ends, and only if it had a fill (`doc/matchengine_design.md`, section 11): an order cancelled with no fill is not here (section 10). `finish` is not in the output: it is 1 if nothing is `left`, else 2 for a limit order and 3 for a market order. `finish_time` is the order's `mt`.

### 4.2 Trades

A trade is two rows, one for each of its users, from one message of the output: the ask side from `ao`, `au`, `af`, `afi`, the bid side from `bo`, `bu`, `bf`, `bfi`, and `role` from `ts` (the side of the taker).

```sql
CREATE TABLE trade_history (
    user_id        INT UNSIGNED     NOT NULL,
    trade_id       BIGINT UNSIGNED  NOT NULL,
    side           TINYINT UNSIGNED NOT NULL,  -- 1 ask, 2 bid: the two rows of a user trading with itself
    market_id      INT UNSIGNED     NOT NULL,
    order_id       BIGINT UNSIGNED  NOT NULL,
    role           TINYINT UNSIGNED NOT NULL,  -- 1 maker, 2 taker
    time           BIGINT UNSIGNED  NOT NULL,
    price          DECIMAL(38,18)   NOT NULL,
    amount         DECIMAL(38,18)   NOT NULL,
    money          DECIMAL(38,18)   NOT NULL,
    fee            DECIMAL(38,18)   NOT NULL,
    fee_asset_id   INT UNSIGNED     NOT NULL,
    other_user_id  INT UNSIGNED     NOT NULL,  -- the other side, not shown to users
    other_order_id BIGINT UNSIGNED  NOT NULL,
    PRIMARY KEY (user_id, trade_id, side),
    KEY idx_user_market (user_id, market_id, trade_id),
    KEY idx_user_order  (user_id, order_id, trade_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin
  PARTITION BY HASH (user_id) PARTITIONS 100;
```

### 4.3 Balance changes

```sql
CREATE TABLE balance_history (
    user_id    INT UNSIGNED     NOT NULL,
    balance_id BIGINT UNSIGNED  NOT NULL,   -- from the engine
    asset_id   INT UNSIGNED     NOT NULL,
    business   VARCHAR(31)      NOT NULL,   -- BUSINESS_NAME_MAX_LEN of the engine
    business_id BIGINT UNSIGNED NOT NULL,   -- `bi`: of asset.update, or the trade id
    time       BIGINT UNSIGNED  NOT NULL,
    `change`   DECIMAL(38,18)   NOT NULL,
    balance    DECIMAL(38,18)   NOT NULL,   -- the total after the change, available + frozen (`bl`)
    detail     VARCHAR(4096)    NOT NULL,   -- JSON, at most 4096 bytes in the engine; '' for none
    PRIMARY KEY (user_id, balance_id),
    KEY idx_user_asset    (user_id, asset_id, balance_id),
    KEY idx_user_business (user_id, business, balance_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin
  PARTITION BY HASH (user_id) PARTITIONS 100;
```

`balance_id` is the id the engine gives each line of the balance history (`i` in the output), from a global counter, as it does for orders and trades. The engine gives it under the lock of the balance, so the rows of a user and an asset, by `balance_id`, are in the order of the changes, and add up: the `balance` of a row is that of the row before plus its `change`. A user's statement of an asset is a scan of `idx_user_asset`, and each row can be checked against the one before. The id comes from the engine, not from the writer: a Kafka offset is no key, as the same event read again, or sent again, may come at another offset.

`business_id` is what a row comes of (`bi` in the output). Of `asset.update`, the id the caller gave it, which the engine runs once only for a user, an asset and a business: the wallet's id of a deposit or a withdrawal, say; with `user_id`, `asset_id` and `business`, it ties a row to the caller's record, for its checks and its support. Of a trade or its fee, the trade id: the row of `trade_history` is `(user_id, trade_id)`. It is no key: a user who trades with itself has two rows of the same trade and asset.

`detail` is the `detail` of `asset.update`, as the request gave it, or for a trade or a fee `{"mi", "m", "o"}`: the market and the order (the trade is `business_id`).

### 4.4 Time to id

```sql
CREATE TABLE id_by_minute (
    kind      TINYINT UNSIGNED NOT NULL,   -- 1 order, 2 trade, 3 balance
    minute    INT UNSIGNED     NOT NULL,   -- minutes since the epoch, UTC
    id        BIGINT UNSIGNED  NOT NULL,
    PRIMARY KEY (kind, minute)
) ENGINE=InnoDB;
```

One small table, half a million rows a year for each kind, that turns a range of time into a range of ids (section 5.3). It has **one id that was given in that minute, any of them**: not the smallest, which would have to be kept right as smaller ones come later, from a partition of Kafka that is behind. For an order it is the minute of its creation, when its id was given.

The writer gives it an id at the first message of a new minute in each partition; one that is there already stays. A minute may be missing: nothing happened in it, or MySQL was away for the statement, which is not sent again. The reader then takes the next one that is there, and looks at a few more rows; no row is lost by it.

---

## 5. Queries

### 5.1 What users ask, and which index

The queries of the web site, the app and the API, each of one user, the one who asks (from the gateway's login or API key), page by page, newest first unless said:

| Query | Filters | Index | How |
|---|---|---|---|
| **Orders:** the finished orders of a user | none | primary key | `WHERE user_id = ? AND order_id < ? ORDER BY order_id DESC LIMIT n` |
| … of a market | market | `idx_user_market` | the same, with `market_id = ?`; the index holds the primary key, so it is read in the order of the ids |
| … of a side, a type, filled or cancelled | side, `type`, `finish` | one of the two above, and a filter | a side matches about half of the rows: filtered while scanning |
| … of the last 7 or 30 days, or a range of time | time | one of the above, on a range of ids | section 5.3 |
| An order by its id | order id | primary key | one row |
| **Trades:** the trades of a user, of a market, of a side, of a range of time | as for orders | as for orders | |
| … as maker or as taker (to check the fees) | `role` | as above, and a filter | |
| The trades of an order | order id | `idx_user_order` | `WHERE user_id = ? AND order_id = ?`; the rows of the order only, also when a user trades with itself (the other row has the other order) |
| The trades after one already seen, oldest first: what an API client polls with (`fromId`, often with a market) | `trade_id > ?` | primary key or `idx_user_market` | the same index, read ascending |
| **Balances:** the balance changes of a user, of a range of time | none, time | primary key | |
| … of an asset | asset | `idx_user_asset` | |
| … of a business (`deposit`, `withdraw`, `trade`, `fee`) | business | `idx_user_business` | without it, the deposits of a user who trades much are far apart among the trades and fees |
| … of an asset and a business | both | `idx_user_business`, and a filter on the asset | the deposits of a user are few, the changes of an asset it trades are many |
| A change by the caller's id: the wallet, or support, checks a deposit or a withdrawal | business, `business_id` | `idx_user_business`, and a filter on `business_id` | the deposits of a user are few; with the asset too, it is one row |

Every one is a range of ids of one user, on an index that begins with `user_id`: a page costs a few pages of the index, however deep (section 3), and a query reads the partition of its user only.

Implemented are the filters by market and side (orders, trades), by asset and business (balances), and by a range of time (all three), an order by its id and the trades of an order. *Not yet:* `type`, `finish`, `role`, oldest first, and `business_id`.

**A user who trades with itself** has two rows of one trade. A page that ended between them would lose the second, as the next page begins below the id: a page ends between two ids, and may have one row more than was asked.

The readers send every query with the index named (`FORCE INDEX`), as they know which one fits, and the plan does not change with the statistics of a table.

### 5.2 What the readers do not answer

| Query | Why not here | Where |
|---|---|---|
| Deposits and withdrawals, with the address, the transaction of the chain, its confirmations | The engine knows only that a balance changed; the rest is the wallet's | The wallet service, in its own tables; the balance change here has the wallet's id of it (`business_id`), and the `detail` it gave |
| Sums over many rows: the volume and the fees of the last 30 days, for the VIP level or rebates | Too many rows to add up at each request | Computed apart, every day or as the trades come (the columnar database, or a counter of the writer), and read as one value |
| Exports: months of orders, trades or changes, a statement, what taxes ask for | Tens or hundreds of thousands of rows at once | A job in the background, which reads page by page, at its own pace, writes a file and tells the user; never on the readers that answer pages |
| An order, or a trade, by its id alone, the user not known (customer support) | Every query names a user (section 3): with no user, every partition is read | A table of `order_id` to `user_id`, if support needs it (section 10); else the columnar database |
| The trades of a user with another (`other_user_id`), the counterparties of a user (risk) | `other_user_id` has no index | The columnar database |
| Statistics over all users, rankings | Over every user | The columnar database |

### 5.3 A range of time

Ids grow with time, so a range of time is a range of ids on the index of the query, with the condition on time as well, which is exact:

```sql
... WHERE user_id = ? AND time >= :start AND time < :end
      AND trade_id > IFNULL((SELECT id FROM id_by_minute WHERE kind = 2 AND minute <= :start_minute - 2
                             ORDER BY minute DESC LIMIT 1), 0)
      AND trade_id < IFNULL((SELECT id FROM id_by_minute WHERE kind = 2 AND minute >= :end_minute + 2
                             ORDER BY minute LIMIT 1), 18446744073709551615)
```

Ids are not quite in the order of time: several writer threads of the engine give them, and a pair can be out of order by a few milliseconds. The bounds are ids of a whole minute or more before the range, and after it, so that this does not matter. It would, if the clock of the engine were set back by more than a minute.

MySQL runs the two subqueries first, a row each, and reads the index from one bound to the other. No index on time is needed, and the readers keep nothing in memory. Measured, for a user with 500,000 rows over 180 days: a page of a day 170 days ago reads 28 rows, in 5 ms; without the bounds 470,000, in 600 ms.

The time of an order is that of its creation (`create_time`), as its id is given then.

### 5.4 Readers

- Asynchronous, with asnw's `as_mysql` (the calls of MariaDB Connector/C that do not block): on each worker thread of the reader's `nw_hub`, a pool of a few connections to a replica. A query waits for MySQL without holding its thread (section 6.5).
- They read the replicas: a row is there a moment later than on the primary, as the history is a moment behind the engine anyway.
- That moment is some tenths of a second: the output of the engine, a batch of up to 0.1 s (section 6.1), and the replication. An order that has just ended may not be here yet; the engine keeps the orders that ended in the last `finished_keep_seconds` (10 by default) for `order.pending_detail`, which covers it (section 1). The client asks the engine for an order it has just seen end, and the history for the rest.
- A reply carries the cursor of the next page: the last id of the page.

---

## 6. The writer

### 6.1 Batches

- Events are read from Kafka, and put into one multi-row `INSERT` for each table. A statement goes to MySQL when it reaches 1 MB, or after 0.1 s, with `as_mysql`, asynchronously (section 6.5): the main thread reads Kafka, makes the statements and keeps the offsets, and never waits for MySQL.
- **One statement of a table runs at a time,** while the next one fills. The statements of a table then end in the order of their messages, which makes the offsets simple (section 6.2), and never wait for the locks of each other. When MySQL is slow the statements get bigger, up to a limit (section 6.3). When one writer is not enough, more join its group, and Kafka shares the partitions out.
- **`ON DUPLICATE KEY UPDATE time = time`:** a row already there (same primary key) stays as it is, and the other rows of the statement are written. So reading an event twice writes it once. Not `INSERT IGNORE`, which does that too, but makes warnings of all other errors: a number that does not fit is written as the biggest that does. The two are equally fast (measured: 47,000 to 53,000 rows a second each, on 4 cores with Kafka and the writer on them too).
- **Strings** (`source`, `business`, `detail`) come from requests, and are parameters, escaped by `as_mysql`; numbers are checked to be numbers, and go into the statement as they are.
- *Not yet:* trades also go, in batches, to the columnar database. A message of a trade counts as written (section 6.2) once its rows are in both: in MySQL and in the columnar database.

### 6.2 The place of reading

The writer is a consumer of a group of Kafka (asnw's `as_kafka`, without `auto_ack`), on the three topics. Kafka keeps where a group is in each partition: what was acked is committed every few seconds. A message is acked (`as_kafka_ack`) **only once its rows have been written, and those of every message before it in its partition**. A topic goes to one table, and the statements of a table run one after the other: so when a statement is written, the last offset it has of each partition is acked. After a crash, or when a rebalance gives a partition to another writer, it is read again from the last commit; the rows written already stay as they are.

The order of the messages does not matter here: each row has its own key, from the engine, and the tables are not changed but by inserts. The topics are split by user (orders, balances) and by market (trades) for the other services.

### 6.3 Failures and back pressure

- A statement that fails for a lost connection, or has no answer within its timeout, may have been done or not; it is sent again a second later, and the rows it wrote stay as they are. One refused (an error of MySQL) is sent again too, and logged. It is never dropped: the offset can't move past it. But if MySQL is read only (error 1290), it is no longer the primary: the writer ends with code 1, and looks the primary up at its next start.
- When the statement of a table that fills reaches a limit (8 MB), as the one before still runs, the writer stops reading Kafka (`as_kafka_consumer_pause`), and goes on (`as_kafka_consumer_resume`) once every table is below the limit again; it stays in its group meanwhile.
- A message that is not what the engine writes ends the writer, with its place in the log. To pass over it would lose a row and tell nobody.
- While the writer is stopped, or behind, the events wait in Kafka. They must be kept longer than the writer may be away: the retention of the three topics (7 days, say) is the longest the history can be behind and still come back whole.

### 6.4 Indexes and writing

A row of `order_history` updates two B+ trees, the primary key and one index; of `trade_history` and `balance_history`, three. Rows go into the part of the primary key of their user, which a user who trades much keeps in the buffer pool (estimate, to be measured).

### 6.5 Why asynchronous

The reader and the writer both use `as_mysql`, asynchronously, rather than the blocking calls on the threads of a `nw_job`. Either way MySQL runs one statement at a time on a connection, so how many run at once is the number of connections; what changes is the program:

- **Reader:** many small queries, each one statement, mostly waiting for MySQL. Blocking, a query in flight takes a thread, and a slow replica takes them all. Asynchronous, a thread has as many in flight as its connections take, each with a timeout, and with a limit on the queries that wait for a connection, so that a slow replica is answered with errors soon, not with a queue that grows. A query is one statement, so its callback is one step, not a chain.
- **Writer:** few, big statements, one for each table at a time; blocking threads would do as well. Asynchronous keeps all its state on one thread: what was read from Kafka, the statements in flight and their offsets, what was acked. And the cases of `as_mysql` are the ones of section 6.3: refused, or not known, which is sent again.
- **The cost:** the statements are made on the main thread of the writer (rows escaped into the text: `as_mysql` has no prepared statements). That is little: 0.2 of a core at 50,000 rows a second. The calls of Connector/C that do not block switch between coroutines, which costs a little on each call; not measured.

---

## 7. What a user keeps

*Not yet.*

Each user keeps, in each table:

- **at least the latest `keep_rows` rows** (100,000, say), whatever their age;
- **at least the rows of the last `keep_days` days** (180, say), however many.

A row is deleted only when it is beyond both. Most users never reach `keep_rows`, and keep their history for ever; a user who places many orders keeps `keep_days` days of it, which is enough to query and to export.

The cleaner:

1. Finds the users over `keep_rows` in a table: the writer adds the rows it writes to a count for each user and table (in Redis), and the cleaner reads the counts. A count can be too high: rows read again after a restart are counted though they were there. That costs one scan in step 2, which finds fewer rows and deletes nothing, and step 4 sets it right.
2. For such a user, takes the id of the row at position `keep_rows` from the newest (a scan of the primary key, backward, of `keep_rows` entries) and an id of `keep_days` days ago (`id_by_minute`). Rows with an id below the smaller of the two are deleted.
3. Deletes them in batches, with a pause between batches, so that no transaction is long and the replicas keep up:

   ```sql
   DELETE FROM order_history WHERE user_id = ? AND order_id < ? ORDER BY order_id LIMIT 5000;
   ```

   The delete reads only the partition of the user, and as the rows of a user lie together, a batch is one range of the primary key.
4. Sets the count of the user to what is left.

The cleaner runs on the primary, slowly, all the time, a user after the other.

Deleting the oldest rows of a user leaves the rest of `balance_history` as it was: the rows left still add up, each from the one before it (section 4.3), the first from a balance this table no longer shows.

---

## 8. What the engine gives

Nothing more: order, trade and balance events carry their ids (`i`), which are the keys of their rows, and markets and assets are in the output by id (their names too, which are not stored). Times are Unix seconds with decimals in the output (a double), stored rounded to microseconds. Amounts are strings with all the decimals of their precision, which `DECIMAL(38,18)` takes as they are.

---

## 9. Why MySQL, not PostgreSQL

Every query and every delete here is a range of ids of one user. What decides is how a database lays out the rows of a table:

| | MySQL (InnoDB) | PostgreSQL |
|---|---|---|
| Where rows lie | In the B+ tree of the primary key: the rows of a user lie together | In a heap, in the order they were written: the rows of a user are spread among those of others |
| A page of a query | A short scan of the primary key: a few pages | A short range of an index, then a heap page for each row: up to as many pages as rows, unless the rows are recent and in memory |
| Deleting the old rows of a user | One range of the primary key | Rows spread over the heap, and room taken until vacuum frees it; the cleaner deletes all the time |
| Keeping the rows of a user together | Needs nothing | Rewrite each partition from time to time in key order (`pg_repack --order-by`), or a covering primary key that doubles the data |
| Writing a row | Into the place of its user in the primary key | At the end of the heap, cheaper; the indexes as in MySQL |
| Writing a row twice | `INSERT … ON DUPLICATE KEY UPDATE`, with nothing changed | `INSERT … ON CONFLICT DO NOTHING`: the same |
| Partitions by user | `PARTITION BY HASH (user_id)`, partition `user_id % 100` | `PARTITION BY HASH (user_id)`, with its own hash function: the same |
| Amounts | `DECIMAL` of fixed size | `numeric`, by the digits a value has: usually smaller |
| Index hints | `FORCE INDEX` | None; the planner chooses (`pg_hint_plan` as an extension) |
| Where it is stronger | Simple queries by key, at a high rate | Complex queries, analysis, extensions |

The table is about how the two store data; what it says of speed follows from that and has not been measured here.

So, for this service:

1. **The way the data is used fits InnoDB.** Reads and deletes of a range of one user are what a clustered primary key is for. PostgreSQL gets close only with a rewrite of the tables from time to time and a closer watch on vacuum: one more thing to run for ever.
2. **What PostgreSQL does better is not used here.** The queries are simple, and the analysis goes to the columnar database.
3. **What PostgreSQL does better in writing is small here.** Appending to a heap is cheaper than inserting into a primary key, but the indexes are written either way, and the writer works in the background, in batches, while a user waits for a read.

A team that runs PostgreSQL already, and not MySQL, may still find it the better choice: the design holds with the changes of the table above.

---

## 10. To be decided

- `keep_rows` and `keep_days`, for each table.
- Whether the orders that end without a fill are recorded, and for which users (`doc/matchengine_design.md`, section 15).
- Whether customer support looks up orders and trades by their id alone: a table of `order_id` to `user_id`, written by the writer with the orders (12 bytes of data for each finished order), or the columnar database, slower.
- The export job: which formats, how far back, how many at a time.
- When one database is not enough: users can be split over several by groups of whole partitions (partitions 0 to 49 on one, 50 to 99 on the other, say), so that a partition moves as a whole, and the database of a user is still found from `user_id % 100`.
