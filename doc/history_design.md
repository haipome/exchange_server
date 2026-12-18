# History service design (draft)

The history of every user: finished orders, trades and balance changes, from the output of the matching engine, kept in MySQL for the queries of users. It consists of three programs:

- **history writer:** one process. It reads the events of the engine and writes them to MySQL in batches.
- **history reader:** any number of processes, with no state of their own. They answer the queries of users from MySQL.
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
matching engine ── orders, trades, balances ──▶ Kafka ──▶ history writer ──▶ MySQL, N databases × 100 tables, by user
                                                               │
                                                               └── trades ──▶ columnar database (statistics, archive)

clients ◀── gateway ◀── history readers (no state) ◀── MySQL (replicas)
                        history cleaner ──────────────▶ MySQL (primaries)
```

The engine writes its events to local files (`orders`, `trades`, `balances`, see `matchengine/README.md`). As for the WebSocket and K-line services, a bridge forwards them to Kafka, or the engine gets a Kafka output.

---

## 3. Principles

1. **Every query names a user.** The tables are split by user, and every index begins with `user_id`.
2. **The primary key is (user_id, an id of the business).** InnoDB keeps a table in the order of its primary key, so the rows of a user lie together: a page of a query is a short scan of the primary key, and the oldest rows of a user are one range to delete (section 7).
3. **Rows are ordered by their id, not by time.** Order ids, trade ids and binlog sequence numbers grow with time, so newest first is the id descending, and most queries need no index on time.
4. **Pages by cursor.** The next page is `id < the last id of the page before`, not `LIMIT offset, n`: a deep page costs what the first does.
5. **Ids, not names.** Markets and assets are stored by id, as the engine knows them: renaming one changes nothing here.
6. **One type for amounts: `DECIMAL(38,18)`.** The engine's numbers have at most 18 decimals, so any value of any asset fits, and a change of precision needs no change of the tables. Times are `BIGINT`, microseconds since the epoch, UTC.

---

## 4. Tables

Each table is split into N databases × 100 tables: table `user_id % 100`, database `(user_id % (100 × N)) / 100`.

### 4.1 Finished orders

```sql
CREATE TABLE order_history_0 (
    user_id       INT UNSIGNED     NOT NULL,
    order_id      BIGINT UNSIGNED  NOT NULL,
    market_id     INT UNSIGNED     NOT NULL,
    type          TINYINT UNSIGNED NOT NULL,   -- 1 limit, 2 market
    side          TINYINT UNSIGNED NOT NULL,   -- 1 ask, 2 bid
    finish        TINYINT UNSIGNED NOT NULL,   -- how it ended: filled, cancelled, the rest returned
    create_time   BIGINT UNSIGNED  NOT NULL,   -- microseconds, UTC
    finish_time   BIGINT UNSIGNED  NOT NULL,
    price         DECIMAL(38,18)   NOT NULL,
    amount        DECIMAL(38,18)   NOT NULL,
    filled_stock  DECIMAL(38,18)   NOT NULL,
    filled_money  DECIMAL(38,18)   NOT NULL,
    money_fee     DECIMAL(38,18)   NOT NULL,
    stock_fee     DECIMAL(38,18)   NOT NULL,
    source        VARCHAR(30) CHARACTER SET ascii NOT NULL,
    PRIMARY KEY (user_id, order_id),
    KEY idx_user_market (user_id, market_id, order_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
```

### 4.2 Trades

A trade is two rows, one for each of its users.

```sql
CREATE TABLE deal_history_0 (
    user_id        INT UNSIGNED     NOT NULL,
    deal_id        BIGINT UNSIGNED  NOT NULL,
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
    deal_user_id   INT UNSIGNED     NOT NULL,  -- the other side, not shown to users
    deal_order_id  BIGINT UNSIGNED  NOT NULL,
    PRIMARY KEY (user_id, deal_id, side),
    KEY idx_user_market (user_id, market_id, deal_id),
    KEY idx_user_order  (user_id, order_id, deal_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
```

### 4.3 Balance changes

```sql
CREATE TABLE balance_history_0 (
    user_id    INT UNSIGNED     NOT NULL,
    seq        BIGINT UNSIGNED  NOT NULL,   -- the binlog record of the change
    n          TINYINT UNSIGNED NOT NULL,   -- the place of the event among those of the record
    asset_id   INT UNSIGNED     NOT NULL,
    business   VARCHAR(30) CHARACTER SET ascii NOT NULL,
    time       BIGINT UNSIGNED  NOT NULL,
    `change`   DECIMAL(38,18)   NOT NULL,
    balance    DECIMAL(38,18)   NOT NULL,
    detail     VARCHAR(1024)    NOT NULL,
    PRIMARY KEY (user_id, seq, n),
    KEY idx_user_asset    (user_id, asset_id, seq),
    KEY idx_user_business (user_id, business, seq)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
```

A balance event has no id of its own in the output today, and one binlog record can stand for several events (the money of a trade and its fee, in one lock of the user): the engine has to give each event its (seq, n) (`doc/matchengine_design.md`, section 15).

### 4.4 Time to id

```sql
CREATE TABLE id_by_minute (
    kind      TINYINT UNSIGNED NOT NULL,   -- 1 order, 2 trade, 3 balance
    minute    INT UNSIGNED     NOT NULL,   -- minutes since the epoch, UTC
    first_id  BIGINT UNSIGNED  NOT NULL,   -- the smallest id the writer saw in that minute
    PRIMARY KEY (kind, minute)
) ENGINE=InnoDB;
```

One small table, in a database of its own, that the writer adds a row to every minute and the readers keep in memory. It turns a range of time into a range of ids (section 5.2).

---

## 5. Queries

### 5.1 Which index

| Query | Index | How |
|---|---|---|
| Orders of a user, newest first | primary key | `WHERE user_id = ? AND order_id < ? ORDER BY order_id DESC LIMIT n` |
| … of a market | `idx_user_market` | the same, with `market_id = ?`; the index holds the primary key, so it is read in the order of the ids |
| … of a side | the one above, and a filter | a side matches about half of the rows: filtered while scanning |
| An order by id | primary key | one row |
| Trades of a user, of a market, of a side | as for orders | |
| Trades of an order | `idx_user_order` | |
| Balance changes of a user | primary key | |
| … of an asset | `idx_user_asset` | |
| … of a business (`deposit`, say) | `idx_user_business` | without it, the deposits of a user who trades much are far apart among the trades and fees |

The readers send every query with the index named (`FORCE INDEX`), as they know which one fits, and the plan does not change with the statistics of a table.

### 5.2 A range of time

Ids grow with time, so a range of time is a range of ids: the reader takes the `first_id` of the minute of the start and of the minute after the end, and scans that range of ids on the index of the query, with `time >= ? AND time < ?` as well for the edges. Ids of different markets can be out of the order of time by a few milliseconds, as several writer threads of the engine make them: the range of ids is taken a minute wider, and the condition on time is exact.

No index on time is needed for this.

### 5.3 Readers

- Threads of a `nw_job`, each with a connection to every database; a query goes to the database and table of its user.
- They read the replicas: a row is there a moment later than on the primary, as the history is a moment behind the engine anyway.
- A reply carries the cursor of the next page: the last id of the page.

---

## 6. The writer

### 6.1 Batches

- Events are read from Kafka, and put into one multi-row `INSERT IGNORE` for each table, of each database. A statement goes to a `nw_job` thread of its database when it reaches 1 MB, or every 0.5 s.
- **`INSERT IGNORE`:** a row already there (same primary key) is passed over, and the other rows of the statement are written. So reading an event twice writes it once.
- Trades also go, in batches, to the columnar database.

### 6.2 The place of reading

The writer saves the Kafka offset it has read to (in Redis, or in the database) **only once every statement with an event before it has been written**: each statement carries the largest offset among its events, and the saved offset is the largest one below which no statement is still waiting or failing. After a crash the writer reads again from there; what was written already is passed over by `INSERT IGNORE`.

### 6.3 Failures and back pressure

- A statement that fails for a lost connection is sent again after reconnecting; one that fails otherwise is retried after a pause, and logged. It is never dropped: the offset can't move past it.
- When the statements waiting for a database pass a limit, the writer stops reading Kafka, and goes on once every queue is below the limit again.

### 6.4 Indexes and writing

A row of `order_history` updates two B+ trees, the primary key and one index; of `deal_history` and `balance_history`, three. Rows go into the part of the primary key of their user, which a user who trades much keeps in the buffer pool (estimate, to be measured).

---

## 7. What a user keeps

Each user keeps, in each table:

- **at least the latest `keep_rows` rows** (100,000, say), whatever their age;
- **at least the rows of the last `keep_days` days** (180, say), however many.

A row is deleted only when it is beyond both. Most users never reach `keep_rows`, and keep their history for ever; a user who places many orders keeps `keep_days` days of it, which is enough to query and to export.

The cleaner:

1. Finds the users over `keep_rows` in a table: the writer adds the rows it writes to a count for each user and table (in Redis), and the cleaner reads the counts.
2. For such a user, takes the id of the row at position `keep_rows` from the newest (a scan of the primary key, backward, of `keep_rows` entries) and the first id of `keep_days` days ago (`id_by_minute`). Rows with an id below the smaller of the two are deleted.
3. Deletes them in batches: `DELETE FROM … WHERE user_id = ? AND order_id < ? LIMIT 5000`, with a pause between batches, so that no transaction is long and the replicas keep up. As the rows of a user lie together, a batch is one range of the primary key.
4. Sets the count of the user to what is left.

The cleaner runs on the primaries, slowly, all the time, a user after the other.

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
