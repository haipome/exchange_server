"""Test of the K-line writer and reader: the matching engine, Kafka, the
writer, a Redis of its own, the reader and accesshttp, all of them real.

    python3 kline_test.py <matchengine> <klinewriter> <klinereader> <accesshttp>

Trades are made up here, over a year, and every interval is compared with
what is counted here from the trades, one by one; and so are the tickers, each
second while trades leave their 24 hours. Then trades come all the time, while
the writer is killed and Redis loses its last writes, and all is compared
again. Needs a Kafka (as me_test.py), redis-server, and the Python
packages redis and confluent_kafka.
"""
import json
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime, timedelta, timezone
from decimal import Decimal as D

import redis

import me_test as T
import ah_test as H
from history_test import Program, wait_for
from me_client import ASK, BID, CMD_TICKER_NOTIFY, Client

REDIS_PORT, READER_PORT, NOTIFY_PORT = 17379, 17516, 17616
TICKER_CACHE = 0.3
KLINE_CACHE = 0.3
TRADES_MAX = 700            # that the writer keeps: less than a query may ask for
ERR_ARGUMENT, ERR_UNAVAILABLE = 1, 3
DAY = 86400
STORED = {"1s": (1, DAY + 60), "1m": (60, 7 * DAY), "15m": (900, 90 * DAY), "1h": (3600, 366 * DAY), "1d": (DAY, 10 ** 10)}
FROM = {"1s": "1s", "1m": "1m", "3m": "1m", "5m": "1m", "15m": "15m", "30m": "15m", "1h": "1h", "2h": "1h", "4h": "1h", "6h": "1h",
        "12h": "1h", "1d": "1d", "1w": "1d", "1M": "1d"}
SECONDS = {"1s": 1, "1m": 60, "3m": 180, "5m": 300, "15m": 900, "30m": 1800, "1h": 3600, "2h": 7200, "4h": 14400, "6h": 21600,
           "12h": 43200, "1d": DAY}
check = T.check


class Redis:
    def __init__(self, workdir):
        self.dir, self.proc = workdir, None
        self.start()

    def start(self):
        self.proc = subprocess.Popen(["redis-server", "--port", str(REDIS_PORT), "--dir", self.dir, "--save", "", "--bind",
                                      "127.0.0.1", "--logfile", os.path.join(self.dir, "redis.log")])
        self.client = redis.Redis(port=REDIS_PORT)
        wait_for("redis", self.up)

    def up(self):
        try:
            return self.client.ping()
        except redis.exceptions.RedisError:
            return False

    def lose_writes(self):
        """killed, and started with what was saved last"""
        self.proc.kill()
        self.proc.wait()
        self.start()


class Market:
    """the bars of a market, counted here from its trades"""
    def __init__(self, id):
        self.id, self.trades = id, []
        self.bars = {name: {} for name in STORED}       # start -> [open, high, low, close, volume, value, count]
        self.last = dict.fromkeys(STORED, 0)

    def add(self, id, t, side, price, amount):
        value = price * amount
        self.trades.append((id, t, side, price, amount))
        trade = [price, price, price, price, amount, value, 1]
        for name, (seconds, _) in STORED.items():
            start = max(int(t) // seconds * seconds, self.last[name])   # a clock that stepped back
            self.last[name] = start
            add_bar(self.bars[name].setdefault(start, [price, price, price, price, D(0), D(0), 0]), trade)
        return json.dumps({"i": id, "t": t, "mi": self.id, "m": "X", "ts": side, "p": str(price), "q": str(amount),
                           "mn": str(value), "ao": 1, "au": 1, "af": "0", "afi": 1, "bo": 2, "bu": 2, "bf": "0", "bfi": 1})


    def ticker(self, start):
        """of the window that begins at start"""
        bars = self.bars["1s"]
        before = [s for s in bars if s < start]
        inside = [bars[s] for s in sorted(bars) if s >= start]
        last = self.trades[-1][3]
        total = [last, last, last, last, D(0), D(0), 0]
        if inside:
            total = list(inside[0])
            for bar in inside[1:]:
                add_bar(total, bar)
        opened = bars[max(before)][3] if before else bars[min(bars)][0]
        return {"market_id": self.id, "open": opened, "high": total[1], "low": total[2], "last": last,
                "change": round(last / opened - 1, 8), "volume": total[4], "value": total[5], "count": total[6],
                "last_id": self.trades[-1][0]}


def add_bar(bar, later):
    bar[1], bar[2], bar[3] = max(bar[1], later[1]), min(bar[2], later[2]), later[3]
    for i in (4, 5, 6):
        bar[i] += later[i]


def bar_start(interval, t, tz):
    """the start of the bar of a time, by the calendar"""
    zone = timezone(timedelta(hours=tz if interval in ("2h", "4h", "6h", "12h") else 0))
    at = datetime.fromtimestamp(t, zone)
    midnight = at.replace(hour=0, minute=0, second=0, microsecond=0)
    if interval == "1M":
        return int(midnight.replace(day=1).timestamp())
    if interval == "1w":
        return int((midnight - timedelta(days=midnight.weekday())).timestamp())
    seconds = SECONDS[interval]
    return int(midnight.timestamp()) + int((at - midnight).total_seconds()) // seconds * seconds


def bars_before(market, interval, end, limit, tz):
    """what the reader has to answer, by going back from bar to bar"""
    starts = [bar_start(interval, end - 1, tz)]
    while len(starts) < limit:
        starts.append(bar_start(interval, starts[-1] - 1, tz))
    starts.reverse()
    # what Redis has: all from the last bar on that is older than is kept
    every, keep = market.bars[FROM[interval]], STORED[FROM[interval]][1]
    older = [s for s in every if s < market.last[FROM[interval]] - keep]
    oldest = max(older) if older else min(every)
    stored = {s: bar for s, bar in every.items() if s >= oldest}
    merged, price = {}, None
    for start in sorted(stored):
        if start >= end and bar_start(interval, start, tz) > starts[-1]:
            break
        if start < starts[0]:
            price = stored[start][3]
            continue
        own = bar_start(interval, start, tz)
        if own in merged:
            add_bar(merged[own], stored[start])
        else:
            merged[own] = list(stored[start])
    out = []
    for start in starts:
        if start in merged:
            out.append([start] + merged[start])
            price = merged[start][3]
        elif price is not None:
            out.append([start, price, price, price, price, 0, 0, 0])
    # a bar that is merged from what is left of its time is not told
    if oldest < time.time() - keep and starts[0] <= oldest:
        out = [bar for bar in out if bar[0] >= oldest]
    return out


def numbers(bar):
    return [bar[0]] + [D(x) for x in bar[1:7]] + [bar[7]]


def compare_bars(h, market, rnd, rounds):
    """every interval, in time zones and ranges at random"""
    newest = market.trades[-1][1]
    wrong = 0
    for interval in FROM:
        keep = STORED[FROM[interval]][1]
        for n in range(rounds):
            tz = rnd.choice((0, 8, -5, 14, -12, 3))
            limit = rnd.choice((1, 2, 7, 100, 1000 if n == 0 else 30))
            now = int(time.time())
            back = rnd.choice((0, 3600, DAY, 30 * DAY, 300 * DAY)) * rnd.random()
            end = 0 if n % 3 == 0 else int(newest - min(back, keep))
            err, result = h.call("kline.query", market.id, interval, end, limit, tz)
            if err != 0:
                wrong += 1
                continue
            got = [numbers(b) for b in result["bars"]]
            want = [numbers(b) for b in bars_before(market, interval, end or now + 1, limit, tz)]
            # a second bar may have begun between the query and now
            if got != want and end == 0:
                want = [numbers(b) for b in bars_before(market, interval, int(time.time()) + 1, limit, tz)]
            if got != want:
                wrong += 1
                if wrong == 1:
                    diff = [(g, w) for g, w in zip(got, want) if g != w][:1]
                    print(f"market {market.id} {interval} tz {tz} end {end} limit {limit}: {len(got)} bars, {len(want)} wanted, {diff}")
            if result["last_id"] != market.trades[-1][0]:
                wrong += 1
    check(wrong == 0, f"market {market.id}: {wrong} queries of bars are wrong")


def same_ticker(ticker, want):
    """change: the last decimal is rounded in another way than here"""
    return all(abs(D(ticker[k]) - v) <= (D("0.00000001") if k == "change" else 0) for k, v in want.items())


def compare_ticker(h, market):
    """to the second: what is asked for is up to TICKER_CACHE and flush_interval old"""
    for _ in range(3):
        before = int(time.time())
        ticker = h.call("ticker.query", market.id)[1]
        if any(same_ticker(ticker, market.ticker(second - DAY)) for second in range(before - 1, int(time.time()) + 1)):
            return
        time.sleep(1)           # the writer has just started, it may be
    check(False, f"the ticker of market {market.id}: {ticker}, not {market.ticker(before - DAY)}")


def test_ticker_notify(markets):
    """right after each second the tickers of all, of the 24 hours up to that second; trades leave them all the time"""
    c = Client("127.0.0.1", NOTIFY_PORT)
    command, tickers = c.push(1)
    check(command == CMD_TICKER_NOTIFY and len(tickers) == len(markets), "the tickers at once")
    second, late, counts = int(time.time()), [], set()
    end = second + 5
    while second < end:
        command, tickers = c.push(2)
        now = time.time()
        if int(now) == second:
            continue            # flush_interval is less than a second here
        second = int(now)
        late.append(now - second)
        by_id = {t["market_id"]: t for t in tickers}
        wrong = [m.id for m in markets if not same_ticker(by_id[m.id], m.ticker(second - DAY))]
        check(not wrong, f"{late[-1]:.3f} s after a second: the tickers of {wrong}")
        counts.add(by_id[markets[0].id]["count"])
    check(len(late) == 5 and max(late) < 0.5 and len(counts) == 5, f"pushed {late} after each second, counts {counts}")
    c.close()


def compare_trades(h, market):
    result = h.call("trade.query", market.id, 1000)[1]
    got = [(t["id"], t["time"], t["side"], D(t["price"]), D(t["amount"])) for t in result["trades"]]
    check(got == market.trades[::-1][:TRADES_MAX], f"the last trades of market {market.id}")
    check(h.call("trade.query", market.id, 3)[1]["trades"] == result["trades"][:3], "three trades")


def compare(h, markets, rnd, rounds):
    for market in markets:
        wait_for(f"market {market.id}", lambda: h.call("trade.query", market.id, 1)[1] and
                 h.call("trade.query", market.id, 1)[1]["last_id"] == market.trades[-1][0])
        time.sleep(KLINE_CACHE)     # results from before the last trade are gone
        compare_bars(h, market, rnd, rounds)
        compare_ticker(h, market)
        compare_trades(h, market)


class Trades:
    """trades made up, into Kafka: the trades of a market in one partition"""
    def __init__(self, topic, rnd):
        from confluent_kafka import Producer
        self.producer, self.topic, self.rnd, self.next_id = Producer(T.kafka_client()), topic, rnd, 1000

    def add(self, market, t):
        self.next_id += self.rnd.randrange(1, 4)
        last = market.trades[-1][3] if market.trades else D("100.00")
        price = max(D("0.01"), last + D(self.rnd.randrange(-50, 51)) / 100)
        amount = D(self.rnd.randrange(1, 10 ** 9)) / 10 ** 6
        text = market.add(self.next_id, t, self.rnd.choice((ASK, BID)), price, amount)
        self.producer.produce(self.topic, text, str(market.id))
        self.producer.poll(0)


def make_history(trades, markets, rnd):
    """a busy market, a quiet one with long gaps, one whose last trade is long ago, a young one, one of today, and one
    that was quiet for longer than most bars are kept, and is no more"""
    now = time.time()
    plans = ((400 * DAY, 6000, 0), (400 * DAY, 150, 0), (90 * DAY, 500, 3 * DAY), (2 * DAY, 3000, 60), (3600, 500, 5), (400 * DAY, 60, 380 * DAY))
    for market, (back, count, ago) in zip(markets, plans):
        times = [now - ago - (back - ago) * rnd.random() ** 4 for _ in range(count)]        # more of them of late
        if market is markets[0]:
            times += [now - DAY + i / 3 for i in range(240)]        # they leave the last 24 hours while the test runs
        for t in sorted(times):
            # a clock that steps back a little
            trades.add(market, round(t - rnd.choice((0, 0, 0, 0.004)), 6))
    for i in range(50):
        trades.add(markets[5], round(now - 1000 + i * 19.7, 6))
    trades.producer.flush()


def test_errors(h):
    for method, *params in (("kline.query", 1, "7m", 0, 10), ("kline.query", 1, "1m", 0, 0), ("kline.query", 1, "1m", 0, 1001),
                            ("kline.query", 1, "1m", -1, 10), ("kline.query", 1, "1m", 0, 10, 15), ("kline.query", 1, "1m", 0),
                            ("kline.query", "1", "1m", 0, 10), ("trade.query", 1, 1001), ("trade.query", 1), ("ticker.query",)):
        check(h.call(method, *params)[0] == ERR_ARGUMENT, f"not refused: {method} {params}")
    # accesshttp passes 1e15 on as 1000000000000000.0: a request that is much longer then. The reader refuses it, and
    # does not close the connection, which others use too
    body = '{"id": 1, "method": "kline.query", "params": [' + ",".join(["1e15"] * 12000) + "]}"
    status, reply = h.raw("POST", body)
    check(status == 200 and json.loads(reply)["error"]["code"] == ERR_ARGUMENT, f"long parameters: {status} {reply[:100]}")
    check(h.call("kline.query", 77, "1m", 0, 10) == (0, {"last_id": 0, "bars": []}), "the bars of a market with no trade")
    check(h.call("trade.query", 77, 10) == (0, {"last_id": 0, "trades": []}), "its trades")
    check(h.call("ticker.query", 77) == (0, None), "its ticker")


def test_ticker_cache(h, server):
    """the tickers are read once in a while, not for each query, and what is new is there after TICKER_CACHE"""
    def reads():
        return server.client.info("commandstats").get("cmdstat_hgetall", {"calls": 0})["calls"]
    h.call("ticker.list")
    before, start, queries = reads(), time.time(), 0
    while time.time() - start < 4 * TICKER_CACHE:
        check(h.call("ticker.query", 9001)[1]["market_id"] == 9001 and len(h.call("ticker.list")[1]) == 6, "from the cache")
        queries += 2
    # each of the 2 threads reads them once in TICKER_CACHE at most
    count = reads() - before
    check(queries > 200 and 2 <= count <= 12, f"{queries} queries: {count} reads in {time.time() - start:.1f} s")
    server.client.hset("k:tickers", 9100, '{"market_id":9100}')
    time.sleep(TICKER_CACHE + 0.05)
    check(h.call("ticker.query", 9100) == (0, {"market_id": 9100}) and len(h.call("ticker.list")[1]) == 7, "a new ticker")
    server.client.hdel("k:tickers", 9100)
    time.sleep(TICKER_CACHE + 0.05)
    check(h.call("ticker.query", 9100) == (0, None) and len(h.call("ticker.list")[1]) == 6, "a ticker that is gone")


def test_kline_cache(h, server, market):
    """bars are read once in a while, not for each query; what is new is there after KLINE_CACHE; one result is not
    taken for another"""
    def reads():
        return server.client.info("commandstats")["cmdstat_zrangebyscore"]["calls"]
    def query(*params):
        err, result = h.call("kline.query", market.id, *params)
        check(err == 0 and result["bars"], f"kline.query {params}: {err}")
        return result["bars"]
    end = int(time.time()) // 3600 * 3600
    time.sleep(KLINE_CACHE + 0.05)
    before, start, queries = reads(), time.time(), 0
    while time.time() - start < 4 * KLINE_CACHE:
        # another end_time in the same bar is the same query
        check(query("1h", end - queries % 3600, 50)[-1][0] == end - 3600, "the last bar")
        queries += 1
    # each of the 2 threads reads them once in KLINE_CACHE at most
    count = reads() - before
    check(queries > 100 and 2 <= count <= 12, f"{queries} queries: {count} reads in {time.time() - start:.1f} s")

    # many at once, of a range that is not kept: they wait for the same read
    before, got = reads(), []
    threads = [threading.Thread(target=lambda: got.append(H.Http().call("kline.query", market.id, "5m", 0, 1000)))
               for _ in range(20)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    check(len(got) == 20 and all(g[0] == 0 and g[1]["bars"] == got[0][1]["bars"] for g in got), "20 at once")
    check(reads() - before <= 4, f"20 at once: {reads() - before} reads")

    # queries that differ in one thing only
    results = [query("4h", end, 20), query("4h", end, 21), query("4h", end, 20, 1), query("6h", end, 20),
               query("4h", end - 4 * 3600, 20)]
    check(all(results.count(r) == 1 for r in results), "results of different queries are the same")

    # a bar that Redis has anew
    old = query("1h", end, 1)[0]
    text = server.client.zrangebyscore(f"k:{{{market.id}}}:1h", old[0], old[0])[0]
    new = json.loads(text)
    new[7] += 1
    server.client.zadd(f"k:{{{market.id}}}:1h", {json.dumps(new): old[0]})
    server.client.zrem(f"k:{{{market.id}}}:1h", text)
    time.sleep(KLINE_CACHE + 0.05)
    check(query("1h", end, 1)[0] == new, "a bar that has changed")
    server.client.zadd(f"k:{{{market.id}}}:1h", {text: old[0]})
    server.client.zrem(f"k:{{{market.id}}}:1h", json.dumps(new))


def test_engine(h, A, M):
    """a trade of the engine"""
    btc = M["BTCUSDT"]
    h.call("asset.update", 1, A["USDT"], "deposit", 1, "1000000")
    h.call("asset.update", 2, A["BTC"], "deposit", 1, "100")
    h.call("order.put_limit", 1, btc, BID, "1", "20000")
    h.call("order.put_limit", 2, btc, ASK, "0.25", "20000")
    h.call("order.put_limit", 1, btc, BID, "1", "20100")
    h.call("order.put_limit", 2, btc, ASK, "0.5", "20050")
    wait_for("two trades", lambda: len(h.call("trade.query", btc, 10)[1]["trades"]) == 2)
    bar = h.call("kline.query", btc, "1M", 0, 1)[1]["bars"][-1]
    check([D(x) for x in bar[1:7]] == [20000, 20100, 20000, 20100, D("0.75"), 15050] and bar[7] == 2, f"the month: {bar}")
    ticker = wait_for("its ticker", lambda: h.call("ticker.query", btc)[1])
    check(D(ticker["last"]) == 20100 and D(ticker["change"]) == D("0.005") and D(ticker["value"]) == 15050, f"ticker: {ticker}")
    tickers = h.call("ticker.list")[1]
    check(ticker in tickers and len(tickers) == 7, f"{len(tickers)} tickers")


class Supervisor:
    """starts the writer again when it ends, as systemd would"""
    def __init__(self, writer):
        self.writer, self.on, self.codes = writer, True, []
        self.thread = threading.Thread(target=self.run)
        self.thread.start()

    def run(self):
        while self.on:
            code = self.writer.proc.poll()
            if code is not None:
                self.codes.append(code)
                self.writer.start()
            time.sleep(0.05)

    def stop(self):
        self.on = False
        self.thread.join()


def test_failures(h, trades, markets, rnd, writer, server):
    """trades all the time; the writer killed twice, Redis away for a while, and once back without its last writes"""
    supervisor = Supervisor(writer)
    end = time.time() + 17
    # Kafka gives a new writer its partitions once it has missed the old one, 6 seconds later
    plan = [(1.5, lambda: writer.proc.kill()), (3, lambda: writer.proc.kill()), (13, server.client.save), (15, server.lose_writes)]
    start = time.time()
    while time.time() < end:
        for _ in range(40):
            trades.add(rnd.choice(markets), round(time.time(), 6))
        if plan and time.time() - start > plan[0][0]:
            plan.pop(0)[1]()
        time.sleep(0.01)
    trades.producer.flush()
    compare(h, markets, rnd, 6)
    supervisor.stop()
    check(supervisor.codes == [-signal.SIGKILL, -signal.SIGKILL, 1], f"the writer ended with {supervisor.codes}")
    check("Redis has lost writes" in writer.log_text(), "the log of the lost writes")


def test_refused(h, trades, markets, rnd, writer, server):
    """Redis refuses the writes for a while: one try a second. Then it is a replica: the writer ends, to look up the
    primary at its next start"""
    server.client.config_set("maxmemory", 1)
    lines = writer.log_text().count("not written, sent again")
    trades.add(markets[0], round(time.time(), 6))
    trades.producer.flush()
    time.sleep(4)
    lines = writer.log_text().count("not written, sent again") - lines
    check(2 <= lines <= 5, f"{lines} tries in 4 s")
    server.client.config_set("maxmemory", 0)
    compare(h, markets[:1], rnd, 1)
    server.client.execute_command("REPLICAOF", "127.0.0.1", "1")
    trades.add(markets[0], round(time.time(), 6))
    trades.producer.flush()
    code = writer.proc.wait(10)
    check(code == 1 and "no longer the primary" in writer.log_text(), f"exit code {code} when Redis is read only")
    server.client.execute_command("REPLICAOF", "NO", "ONE")
    writer.start()
    compare(h, markets, rnd, 3)


def main():
    engine_bin, writer_bin, reader_bin, access_bin = (os.path.abspath(p) for p in sys.argv[1:5])
    work = tempfile.mkdtemp(prefix="kline_test_")
    seed = int(os.environ.get("SEED", random.randrange(10 ** 6)))
    print("seed", seed)
    rnd = random.Random(seed)
    eng = T.Engine(engine_bin, work)
    A = {a["name"]: a["id"] for a in json.load(open(os.path.join(work, "assets.json")))}
    M = {m["name"]: m["id"] for m in eng.markets}

    group = f"kline_test.{os.getpid()}.{int(time.time())}"

    def writer_cfg(cfg):
        cfg["kafka"].update(brokers=T.KAFKA, group=group,
                            config={"session.timeout.ms": "6000"})      # a writer that is killed is missed sooner
        cfg["redis"]["port"] = REDIS_PORT
        cfg["flush_interval"], cfg["ack_delay"] = 0.2, 4
        cfg["trades_max"] = TRADES_MAX
        cfg["ticker_notify"]["bind"] = f"tcp@127.0.0.1:{NOTIFY_PORT}"

    def reader_cfg(cfg):
        cfg["redis"]["port"] = REDIS_PORT
        cfg["svr"]["bind"] = f"tcp@127.0.0.1:{READER_PORT}"
        cfg["ticker_cache"], cfg["kline_cache"] = TICKER_CACHE, KLINE_CACHE
    writer, reader = Program(writer_bin, work, writer_cfg), Program(reader_bin, work, reader_cfg)
    server = access = None
    try:
        T.kafka_group(group, eng.since)
        server = Redis(work)
        eng.start()
        writer.start()
        reader.start()
        access = H.Access(access_bin, work, kline_port=READER_PORT)
        H.M.update(M)
        H.wait_engine()
        h = H.Http()
        wait_for("the reader", lambda: h.call("ticker.list")[0] == 0)
        markets = [Market(9001 + i) for i in range(6)]
        trades = Trades(T.TOPICS["trades"], rnd)
        make_history(trades, markets, rnd)
        compare(h, markets, rnd, 12)
        test_errors(h)
        test_ticker_notify(markets)
        test_ticker_cache(h, server)
        test_kline_cache(h, server, markets[0])
        test_engine(h, A, M)
        # stopped in good order and started again: it goes on from Redis
        writer.stop()
        for market in markets:
            trades.add(market, round(time.time(), 6))
        writer.start()
        compare(h, markets, rnd, 3)
        test_failures(h, trades, markets, rnd, writer, server)
        test_refused(h, trades, markets, rnd, writer, server)
        # not a trade: the writer says which, and ends
        trades.producer.produce(T.TOPICS["trades"], b'{"i": 1}', partition=1)
        trades.producer.flush()
        check(writer.proc.wait(30) == 1 and "not a trade of the engine" in writer.log_text(), "a bad message")
        server.proc.kill()
        server.proc.wait()
        time.sleep(max(TICKER_CACHE, KLINE_CACHE))
        check(h.call("ticker.list")[0] == ERR_UNAVAILABLE, "Redis is away")
        check(h.call("kline.query", 9001, "1m", 0, 10)[0] == ERR_UNAVAILABLE, "Redis is away")
        reader.stop()
        access.stop()
        eng.stop()
    finally:
        # an exception of the test leaves no process behind
        for program in (eng, writer, reader, access, server):
            if program and program.proc and program.proc.poll() is None:
                program.proc.kill()
                program.proc.wait()
    print(f"{T.failures} failures ({work})" if T.failures else "kline tests ok")
    if not T.failures:
        shutil.rmtree(work)
    sys.exit(1 if T.failures else 0)


if __name__ == "__main__":
    main()
