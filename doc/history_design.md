# History service design (draft)

The history of every user: finished orders, trades and balance changes, from the output of the matching engine, kept in PostgreSQL for the queries of users. It consists of three programs:

- **history writer:** one process. It reads the events of the engine and writes them to PostgreSQL in batches.
- **history reader:** any number of processes, with no state of their own. They answer the queries of users from PostgreSQL.
- **history cleaner:** one process. It deletes, user by user, what is beyond what a user keeps (section 7).

Status: **in design, not implemented**. Numbers marked "estimate" have not been measured.

---

## 1. Scope

**In scope**

- Finished orders, trades and balance changes of a user: newest first, filtered by market, side, asset, business and time, page by page.
- An order by its id, and the trades of an order.
- Writing every event once, through restarts and crashes.
- A limit of what each user keeps.

**Out of scope**

- Open orders, and orders that finished in the last few seconds: the engine answers for those (`doc/matchengine_design.md`, section 15).
- Statistics over all users, and history beyond what users keep: the trades also go to a columnar database (as for the K-lines, `doc/kline_design.md`), which is not queried here.

---

## 2. Overall structure

```
matching engine ── orders, trades, balances ──▶ Kafka ──▶ history writer ──▶ PostgreSQL, N databases, by user
                                                               │
                                                               └── trades ──▶ columnar database (statistics, archive)

clients ◀── gateway ◀── history readers (no state) ◀── PostgreSQL (replicas)
                        history cleaner ──────────────▶ PostgreSQL (primaries)
```

The engine writes its events to local files (`orders`, `trades`, `balances`, see `matchengine/README.md`). As for the WebSocket and K-line services, a bridge forwards them to Kafka, or the engine gets a Kafka output.

---

## 3. Principles

1. **Every query names a user.** The data is split by user, and every index begins with `user_id`.
2. **The primary key is (user_id, an id of the business).** A page of a query is a short range of an index, the oldest rows of a user are one range to delete (section 7), and a row written twice is passed over (section 6.1).
3. **Rows are ordered by their id, not by time.** Order ids, trade ids and binlog sequence numbers grow with time, so newest first is the id descending, and most queries need no index on time.
4. **Pages by cursor.** The next page is `id < the last id of the page before`, not `OFFSET`: a deep page costs what the first does.
5. **Ids, not names.** Markets and assets are stored by id, as the engine knows them: renaming one changes nothing here.
6. **One type for amounts: `numeric(38,18)`.** The engine's numbers have at most 18 decimals, so any value of any asset fits, and a change of precision needs no change of the tables. `numeric` takes room by the digits a value has, not by the most it may have. Times are `bigint`, microseconds since the epoch, UTC.

---

## 4. Tables

A user's rows are in database `user_id % N`. In each database a table is partitioned by `HASH (user_id)` into 100 partitions: queries and deletes name the parent table with `user_id = $1`, and PostgreSQL goes to the one partition of the user. A partition stays small enough for vacuum and for a rewrite (section 6.4).

PostgreSQL has no unsigned integers: ids are `bigint` (a user id of the engine is a `uint32`, which `integer` can't always hold), small codes `smallint`.

### 4.1 Finished orders

```sql
CREATE TABLE order_history (
    user_id       bigint         NOT NULL,
    order_id      bigint         NOT NULL,
    market_id     integer        NOT NULL,
    type          smallint       NOT NULL,   -- 1 limit, 2 market
    side          smallint       NOT NULL,   -- 1 ask, 2 bid
    finish        smallint       NOT NULL,   -- how it ended: filled, cancelled, the rest returned
    create_time   bigint         NOT NULL,   -- microseconds, UTC
    finish_time   bigint         NOT NULL,
    price         numeric(38,18) NOT NULL,
    amount        numeric(38,18) NOT NULL,
    filled_stock  numeric(38,18) NOT NULL,
    filled_money  numeric(38,18) NOT NULL,
    money_fee     numeric(38,18) NOT NULL,
    stock_fee     numeric(38,18) NOT NULL,
    source        text           NOT NULL,
    PRIMARY KEY (user_id, order_id)
) PARTITION BY HASH (user_id);
CREATE INDEX order_history_user_market ON order_history (user_id, market_id, order_id);
-- and 100 partitions: CREATE TABLE order_history_0 PARTITION OF order_history
--                     FOR VALUES WITH (MODULUS 100, REMAINDER 0); ...
```

### 4.2 Trades

A trade is two rows, one for each of its users.

```sql
CREATE TABLE deal_history (
    user_id        bigint         NOT NULL,
    deal_id        bigint         NOT NULL,
    side           smallint       NOT NULL,  -- 1 ask, 2 bid: the two rows of a user trading with itself
    market_id      integer        NOT NULL,
    order_id       bigint         NOT NULL,
    role           smallint       NOT NULL,  -- 1 maker, 2 taker
    time           bigint         NOT NULL,
    price          numeric(38,18) NOT NULL,
    amount         numeric(38,18) NOT NULL,
    money          numeric(38,18) NOT NULL,
    fee            numeric(38,18) NOT NULL,
    fee_asset_id   integer        NOT NULL,
    deal_user_id   bigint         NOT NULL,  -- the other side, not shown to users
    deal_order_id  bigint         NOT NULL,
    PRIMARY KEY (user_id, deal_id, side)
) PARTITION BY HASH (user_id);
CREATE INDEX deal_history_user_market ON deal_history (user_id, market_id, deal_id);
CREATE INDEX deal_history_user_order  ON deal_history (user_id, order_id, deal_id);
```

### 4.3 Balance changes

```sql
CREATE TABLE balance_history (
    user_id    bigint         NOT NULL,
    seq        bigint         NOT NULL,   -- the binlog record of the change
    n          smallint       NOT NULL,   -- the place of the event among those of the record
    asset_id   integer        NOT NULL,
    business   text           NOT NULL,
    time       bigint         NOT NULL,
    change     numeric(38,18) NOT NULL,
    balance    numeric(38,18) NOT NULL,
    detail     text           NOT NULL,
    PRIMARY KEY (user_id, seq, n)
) PARTITION BY HASH (user_id);
CREATE INDEX balance_history_user_asset    ON balance_history (user_id, asset_id, seq);
CREATE INDEX balance_history_user_business ON balance_history (user_id, business, seq);
```

A balance event has no id of its own in the output today, and one binlog record can stand for several events (the money of a trade and its fee, in one lock of the user): the engine has to give each event its (seq, n) (`doc/matchengine_design.md`, section 15).

### 4.4 Time to id

```sql
CREATE TABLE id_by_minute (
    kind      smallint NOT NULL,   -- 1 order, 2 trade, 3 balance
    minute    integer  NOT NULL,   -- minutes since the epoch, UTC
    first_id  bigint   NOT NULL,   -- the smallest id the writer saw in that minute
    PRIMARY KEY (kind, minute)
);
```

One small table, in a database of its own, that the writer adds a row to every minute and the readers keep in memory. It turns a range of time into a range of ids (section 5.2).

---

## 5. Queries

### 5.1 Which index

| Query | Index | How |
|---|---|---|
| Orders of a user, newest first | primary key | `WHERE user_id = $1 AND order_id < $2 ORDER BY order_id DESC LIMIT $3` |
| … of a market | `order_history_user_market` | the same, with `market_id = $4`: the index is in the order of the ids within a market |
| … of a side | the one above, and a filter | a side matches about half of the rows: filtered while scanning |
| An order by id | primary key | one row |
| Trades of a user, of a market, of a side | as for orders | |
| Trades of an order | `deal_history_user_order` | |
| Balance changes of a user | primary key | |
| … of an asset | `balance_history_user_asset` | |
| … of a business (`deposit`, say) | `balance_history_user_business` | without it, the deposits of a user who trades much are far apart among the trades and fees |

PostgreSQL has no index hints. Each query is written so that one index matches all of its conditions of equality and its order (the columns of the `WHERE` with `=`, then the id of the `ORDER BY`), and the planner takes it: a range of a B-tree, read backward, stopped by the `LIMIT`. The queries are prepared statements. If a plan goes wrong on some table, `pg_hint_plan` can fix it; it is not needed by design.

### 5.2 A range of time

Ids grow with time, so a range of time is a range of ids: the reader takes the `first_id` of the minute of the start and of the minute after the end, and scans that range of ids on the index of the query, with `time >= $x AND time < $y` as well for the edges. Ids of different markets can be out of the order of time by a few milliseconds, as several writer threads of the engine make them: the range of ids is taken a minute wider, and the condition on time is exact.

No index on time is needed for this.

### 5.3 Readers

- Threads of a `nw_job`, each with a connection to every database; a query goes to the database of its user.
- They read the replicas: a row is there a moment later than on the primary, as the history is a moment behind the engine anyway. A replica cancels a query that conflicts with the cleanup of the primary, unless `hot_standby_feedback` is on; with queries of milliseconds, either way is fine.
- A reply carries the cursor of the next page: the last id of the page.

---

## 6. The writer

### 6.1 Batches

- Events are read from Kafka, and put into one multi-row `INSERT … ON CONFLICT DO NOTHING` for each table, of each database. A statement goes to a `nw_job` thread of its database when it reaches 1 MB, or every 0.5 s. (`COPY` into a temporary table, then `INSERT … SELECT … ON CONFLICT DO NOTHING`, is faster for large batches.)
- **`ON CONFLICT DO NOTHING`:** a row already there (same primary key) is passed over, and the other rows of the statement are written. So reading an event twice writes it once.
- Trades also go, in batches, to the columnar database.

### 6.2 The place of reading

The writer saves the Kafka offset it has read to (in Redis, or in a table) **only once every statement with an event before it has been written**: each statement carries the largest offset among its events, and the saved offset is the largest one below which no statement is still waiting or failing. After a crash the writer reads again from there; what was written already is passed over by `ON CONFLICT DO NOTHING`.

### 6.3 Failures and back pressure

- A statement that fails for a lost connection is sent again after reconnecting; one that fails otherwise is retried after a pause, and logged. It is never dropped: the offset can't move past it.
- When the statements waiting for a database pass a limit, the writer stops reading Kafka, and goes on once every queue is below the limit again.

### 6.4 Where the rows lie

PostgreSQL keeps the rows of a table in a heap, in the order they are written, not in the order of the primary key: the rows of one user are spread over the pages of their partition, among those of other users. A page of a query is a short range of an index, but the rows it points to can be on as many heap pages as it has rows.

- **Recent rows** were written lately, and their pages are in memory: this costs little for the queries most users make.
- **Older rows:** each partition is rewritten from time to time in the order of its primary key, with `pg_repack --order-by` (online, a partition at a time), so that the rows of a user lie together again. New rows go after them, until the next rewrite.
- A covering primary key (`INCLUDE` of the other columns) would answer queries from the index alone, but it doubles the size of the data; not taken.

A row of `order_history` updates the heap and two B-trees (the primary key and one index); of `deal_history` and `balance_history`, the heap and three. The heap is appended to; the B-trees take a row in the part of its user (estimate of the cost, to be measured).

---

## 7. What a user keeps

Each user keeps, in each table:

- **at least the latest `keep_rows` rows** (100,000, say), whatever their age;
- **at least the rows of the last `keep_days` days** (180, say), however many.

A row is deleted only when it is beyond both. Most users never reach `keep_rows`, and keep their history for ever; a user who places many orders keeps `keep_days` days of it, which is enough to query and to export.

The cleaner:

1. Finds the users over `keep_rows` in a table: the writer adds the rows it writes to a count for each user and table (in Redis), and the cleaner reads the counts.
2. For such a user, takes the id of the row at position `keep_rows` from the newest (a scan of the primary key, backward, of `keep_rows` entries) and the first id of `keep_days` days ago (`id_by_minute`). Rows with an id below the smaller of the two are deleted.
3. Deletes them in batches, with a pause between batches, so that no transaction is long and the replicas keep up. `DELETE` has no `LIMIT` in PostgreSQL, so a batch is chosen by a subquery:

   ```sql
   DELETE FROM order_history
   WHERE user_id = $1 AND order_id IN (
       SELECT order_id FROM order_history
       WHERE user_id = $1 AND order_id < $2
       ORDER BY order_id LIMIT 5000);
   ```

4. Sets the count of the user to what is left.

The cleaner runs on the primaries, slowly, all the time, a user after the other. A deleted row takes room until vacuum frees it: the partitions have an autovacuum of their own, set to start after a smaller share of dead rows than the default (`autovacuum_vacuum_scale_factor` of 0.01, say), as a partition can be large and the cleaner deletes all the time. The room freed is used again by new rows, and the next rewrite (section 6.4) puts them in order.

---

## 8. What the engine has to give

- **A unique key for each balance event:** (seq, n), section 4.3.
- Order and trade events carry their ids already, which are the keys of their rows.
- Markets and assets are in the output by id already.

---

## 9. To be decided

- `keep_rows` and `keep_days`, for each table.
- Whether the orders that end without a fill are recorded, and for which users (`doc/matchengine_design.md`, section 15).
- N, the number of databases, and how users move when it grows.
- How often each partition is rewritten (section 6.4).
