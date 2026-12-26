# klinewriter

Makes the bars (K-lines), the 24-hour ticker and the last trades of every market from the trades that the matching engine sends to Kafka, and keeps them in Redis, for [`klinereader`](../klinereader/README.md) to answer from. The design is in [`doc/kline_design.md`](../doc/kline_design.md).

## Build and run

Needs libev, librdkafka and hiredis (`apt-get install libev-dev librdkafka-dev libhiredis-dev`), and a Redis.

```
make                                # builds ../asnw and ../utils first; SAN=1 or TSAN=1 for the sanitizers
./klinewriter config.json
```

## What it does

- One thread reads Kafka, counts each trade in the bars of its market (1s, 1m, 15m, 1h and 1d; the reader merges the others from them), and every `flush_interval` pushes the tickers and writes what has changed to Redis. While Redis is slow or away the trades are counted in memory, and what is written next has all of them.
- **The ticker is of the last 24 hours to the second.** Right after each second (24 ms, measured) the tickers of all markets are pushed to who is connected to `ticker_notify`: an rpc packet (`asnw/rpc/rpc_pkg.h`), command 505, its body a JSON array of tickers as `ticker.list` of the reader has them. `accessws` gets them there.
- **Each trade is counted once.** All of a market is written by one script, together with the id of the last trade that is counted; a trade that is read again has an id that is not greater, and is passed over.
- **Redis may lose its last writes** (a restart, a replica made primary): the writer finds out within a minute, ends with code 1, and at its next start goes on from what Redis has. The trades that are missing come from Kafka again, as they are acked only `ack_delay` seconds after they were written. It ends in the same way if Redis is read only, no longer the primary. So **run it under something that starts it again**, systemd say.
- **Only one may run.** A second one that writes the same markets makes one of the two end, in the same way.
- **A message that is not a trade of the engine** ends it with code 1, with the topic, partition and offset in the log.
- A group that has read nothing yet starts with the oldest trade there is. To make all again: stop it, delete the keys `k:*`, give it a new `group`, and start it. The bars then go back as far as Kafka keeps the trades, and no further: **there is no other copy of older bars yet**, so back up Redis (its own persistence, a replica).
- `SIGTERM` stops reading, writes what was counted (10 s at most), and ends.

On a machine of 4 cores, with Kafka and Redis on it too: 20,000 trades a second over 1000 markets take 0.06 of a core of the writer, and as much of Redis; a million trades are counted in 1.5 s of a core. A bar takes about 200 bytes in Redis. The bars of a second, of the last day, are the most of them: up to 17 MB in Redis for a market with a trade in every second, and 15 MB in the memory of the writer.

## Config

| Key | |
|---|---|
| `log` | As the engine's; see "Logs" |
| `kafka.brokers`, `kafka.group` | Required |
| `kafka.config` | More properties of librdkafka. `session.timeout.ms`, 10 s in the config that comes with it (Kafka's own is 45), is how long a new writer waits for the trades after a crash of the one before |
| `redis.host`, `port`, `password`, `db` | The primary |
| `redis.timeout` | Seconds a write may take, default 5 |
| `ticker_notify` | The port that the tickers are pushed on: `bind`, `max_pkg_size`, `buf_limit`, `heartbeat_timeout` |
| `flush_interval` | Seconds from a push and a write to the next, default 1, and at most that; a part of a second that divides it, such as 0.2, has new trades in the tickers sooner |
| `trades_max` | The last trades of each market that Redis keeps, default 1000 |
| `ack_delay` | Seconds from a write until its trades are acked, default 120: more than Redis may lose, and than the minute it takes to find out |

## Test

```
python3 ../test/kline_test.py ../matchengine/matchengine ./klinewriter ../klinereader/klinereader ../accesshttp/accesshttp
```

With a real Kafka (as for `me_test.py`) and a Redis that the test starts for itself. Trades over a year, made up, with gaps and a clock that steps back, are counted by the test too, and every interval is compared, in time zones and ranges at random; again after the writer was killed twice and Redis lost its last writes. Needs `redis-server` and the Python packages `redis` and `confluent_kafka`.

## Logs

The levels are those of the engine (`matchengine/README.md`); `log.levels` sets them.

| Level | What |
|------|------|
| `error`, `fatal` | Redis away, a write that failed (sent again), another writer, a message that is not a trade of the engine |
| `warn` | Kafka not read on, as Redis is behind; a write that took 1 s or more; markets not written at the stop |
| `info` | The start, with the config, the markets in Redis and the time to read them, and the stop; from which offset each partition is read; the first trade of a market; a write done after it had failed; connections for the tickers |
| `debug` | Each write, with its markets and time |
| `trace` | Each message of Kafka, each trade that was counted before, each push of the tickers |
