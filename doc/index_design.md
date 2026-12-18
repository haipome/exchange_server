# Index price service design (draft)

An index price for each asset pair: a price from several outside exchanges, weighed and filtered, updated every second. Spot uses it to show and value assets; futures, later, would base their mark price and liquidations on it, which is why it is built to be checked and replayed.

It is one program, in **Python**, not in C as the other services: it is not sensitive to speed (an update a second, a few dozen prices each), and most of its work is to talk to outside exchanges, whose WebSocket and REST interfaces differ, change, and fail, and to change its rules of filtering often. Python has the libraries for that, and is quicker to change.

Status: **in design, not implemented**.

---

## 1. Scope

**In scope**

- Prices from outside exchanges, over WebSocket, with REST as a fallback.
- An index for each pair, every second: from the sources that are fresh and not far off, weighed.
- The index published to Redis and Kafka, for the other services.
- A record of every index with what it was made of, to check it and replay it.

**Out of scope**

- The mark price, funding and liquidation of futures: they would read the index, and are designed with futures.
- Our own markets as a source, by default: an index that follows our book can be moved by trading on it, which is what it is there to prevent.

---

## 2. Overall structure

```
outside exchanges ── WebSocket (REST when down) ──▶ index service (Python, asyncio) ──▶ Redis: the last index of each pair
                                                       one task a source              └─▶ Kafka: every index, with its inputs
                                                       one task makes the indexes
                                                           every second
```

- **One task a source** (an exchange): it keeps a connection, subscribes to the best bid and ask of the pairs it serves, keeps the last price of each with its time, and connects again when the connection is lost, with a growing pause.
- **One task makes the indexes**, every second, from what the sources hold at that moment (section 4).
- The program uses `asyncio`; a source is an adapter of its own, a small class over `websockets` or `aiohttp` (or the WebSocket part of ccxt, where it covers the exchange well), as each exchange has its own messages.

---

## 3. Configuration

An index is a list of sources with weights:

```json
{
    "BTCUSDT": {
        "prec": 2,
        "sources": [
            {"exchange": "binance",  "symbol": "BTCUSDT",  "weight": "0.4"},
            {"exchange": "okx",      "symbol": "BTC-USDT", "weight": "0.2"},
            {"exchange": "coinbase", "symbol": "BTC-USDT", "weight": "0.2"},
            {"exchange": "bybit",    "symbol": "BTCUSDT",  "weight": "0.2"}
        ],
        "max_age": 10,
        "max_deviation": "0.02",
        "min_sources": 2
    }
}
```

| Field | Meaning |
|---|---|
| `prec` | Decimals of the index, as the `price_prec` of the market |
| `sources` | Exchange, its symbol, weight (strings, read as `Decimal`) |
| `max_age` | Seconds after which the price of a source is too old |
| `max_deviation` | How far from the median a price may be, 2% above |
| `min_sources` | Fewer sources left than this: no index is published (section 4.3) |

The file is read again when it changes: weights and sources change without a restart.

---

## 4. Making an index

### 4.1 The price of a source

The middle of its best bid and ask, `(bid + ask) / 2`, if the spread is sane (below `max_spread`, 1% say); else its last trade. The middle moves with every order of the book, not only with trades, and one large trade does not move it.

### 4.2 Filtering, then weighing

Every second, for each index:

1. **Too old:** drop the sources whose price is older than `max_age` (their connection hangs, or the market stopped).
2. **Too far:** take the median of what is left, and drop the sources more than `max_deviation` from it (a wrong price, a market that broke).
3. **Too few:** if fewer than `min_sources` are left, no index this second (section 4.3).
4. **Weighed:** the mean of the prices left by their weights, the weights of the dropped ones shared out over the others in proportion, rounded to `prec`.

All of it in `decimal.Decimal`, never in floats: an index that liquidations may follow must be the same number wherever it is computed, and floats round differently than the prices are written.

### 4.3 When there is no index

When too few sources are left, the service does not publish a guess from one or two: it keeps the last index, marked with its time, and logs. Whoever reads it sees how old it is, and decides: spot shows it as stale; futures, later, would stop liquidating on a stale index.

---

## 5. Publishing

- **Redis:** `index:<pair>`, the last index: `{"price", "time", "seq", "sources"}` (`sources`: how many went in). Services that need the price now read it.
- **Kafka:** topic `index`, every index, with its inputs: the price and time of each source, which ones were dropped and why, the weights used. It is the record of section 6.
- `seq` grows by one at every index of a pair, so a reader sees one it missed.

The C services read Redis or Kafka; this one needs no rpc server. (If one is ever needed, `test/me_client.py` has the rpc protocol in Python.)

---

## 6. Records and replay

Every index is kept with what made it (Kafka, and from there the columnar database). So:

- a question about a price ("why was the index 64,012.50 at 14:03:07?") is answered from the record, not from memory;
- a change of rules (weights, `max_deviation`) is tried first on the record of past days, offline: the code that makes an index is one function of the inputs of a second, with no clock and no network in it, so a replay gives the same numbers as the service did.

---

## 7. Failures and deployment

- **A source:** its task connects again by itself; while it is down, its prices grow old and leave the index (section 4.2). After `rest_after` seconds without WebSocket, the task polls the REST ticker of the exchange every second, until the WebSocket is back.
- **The service:** two instances, on two servers, each with all sources. Both compute; only the one that holds a lock in Redis (with a timeout of a few seconds, renewed every second) publishes. When it stops, the lock runs out, and the other publishes within seconds, with its own `seq`, from its own sources: the two make the same index from the same prices, but not to the last digit, as their prices come at slightly different times.
- **Running it:** a container with the Python version and its libraries fixed; a supervisor that restarts it; metrics: sources up, age of each price, sources dropped, seconds with no index.

---

## 8. To be decided

- The sources and weights of each pair; pairs that few exchanges trade.
- Pairs that are not quoted in USDT outside: an index through another pair (ABC/BTC × BTC/USDT), and what it does to the filtering.
- `max_age`, `max_deviation`, `max_spread`, `min_sources`.
- Whether futures need the index more often than every second.
