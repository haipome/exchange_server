# historywriter

Writes what the matching engine sends to Kafka (the orders that finished, the trades and the balance changes) to MySQL, for [`historyreader`](../historyreader/README.md) to query. The design is in [`doc/history_design.md`](../doc/history_design.md).

## Build and run

Needs libev, librdkafka and MariaDB Connector/C (`apt-get install libev-dev librdkafka-dev libmariadb-dev`), and MySQL 8 (or MariaDB) with the tables of `schema.sql`:

```
mysql -e "CREATE DATABASE history"
mysql history < schema.sql
make                                # builds ../asnw and ../utils first; SAN=1 or TSAN=1 for the sanitizers
./historywriter config.json
```

Tables made before `id_by_minute` was in `schema.sql` need that one too; what was written before it came is found all the same, only slower.

Its user of MySQL needs `SELECT`, `INSERT` and `UPDATE` on the tables. MySQL has to run in its strict mode (the default): else it cuts a value that does not fit, and does not say so.

## What it does

- One thread reads Kafka, puts the messages into statements of many rows, and has MySQL run them. For each table one statement runs at a time, while the next one fills: when MySQL is slow, the statements get bigger.
- **Every message is written once.** One is acked to Kafka only when its rows are written; what was read and not acked is read again after a restart or a crash. A row that is there already stays as it is.
- **A statement that fails is sent again** every second for as long as it takes, also when nobody knows whether it was done. If MySQL is read only, no longer the primary, the program ends with code 1: run it under something that starts it again, systemd say. While MySQL is away, the messages wait in Kafka, whose retention of the topics is the longest it may be.
- **A message that the engine would not write** (no JSON, a field missing) ends the program with code 1, with the topic, partition and offset in the log. It is not passed over: that would lose a row and tell nobody.
- A group that has read nothing yet starts with the oldest message there is.
- `SIGTERM` stops reading, writes what was read (10 s at most), and ends.
- Several writers may run, with the same `group`: Kafka shares the partitions out among them.

On a machine of 4 cores, with Kafka and MySQL on it too: about 50,000 rows a second, that is 8,000 trades a second with 6 rows each. The writer takes 0.2 of a core of it; MySQL is what limits.

## Config

| Key | |
|---|---|
| `log` | As the engine's; see "Logs" |
| `kafka.brokers`, `kafka.group` | Required |
| `kafka.config` | More properties of librdkafka. `session.timeout.ms`, 10 s in the config that comes with it (Kafka's own is 45), is how long the messages of a writer that crashed wait for another |
| `mysql.host`, `port`, `user`, `password`, `database` | The primary |
| `mysql.timeout` | Seconds a statement may take, default 10; 30 in the config that comes with it, as a statement can be big |
| `flush_interval` | Seconds a row waits for others, default 0.1 |
| `batch_size` | Bytes of a statement that is sent at once, default 1 MB |
| `batch_max` | Bytes at which a statement that fills makes the writer stop reading Kafka, default 8 MB. With its strings escaped it may be up to twice as big for MySQL: keep `max_allowed_packet` (64 MB by default) well above |

## Test

```
cd ../test
python3 history_test.py ../matchengine/matchengine ../historywriter/historywriter ../historyreader/historyreader ../accesshttp/accesshttp ./me_bench
```

The whole way, from an order over HTTP to its history over HTTP, with a real Kafka (as for `me_test.py`) and a MySQL that the test makes for itself. With the writer killed three times and MySQL stopped for a while under load, every message in Kafka is in the tables once, and the balance changes add up. Needs `mysqld`, `mysql`, and the Python packages `pymysql` and `confluent_kafka`.

## Logs

The levels are those of the engine (`matchengine/README.md`); `log.levels` sets them.

| Level | What |
|------|------|
| `error`, `fatal` | MySQL away, a statement that failed (sent again), a message that is not one of the engine |
| `warn` | Kafka not read on, as MySQL is behind; a statement that took 1 s or more; rows not written at the stop |
| `info` | The start, with the config, and the stop; from which offset each partition is read; Kafka read again; a statement written after it had failed |
| `debug` | Each statement, with its rows, bytes and time |
| `trace` | Each message of Kafka |
