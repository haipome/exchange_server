"""Functional tests of matchengine: runs it in a directory of its own, sends
requests, checks every balance and order, stops it, kills it, starts it
again and checks that the state came back.

    python3 me_test.py ../matchengine/matchengine
"""
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from decimal import Decimal as D

from me_client import *

PORT, CLI_PORT, NOTIFY_PORT = 17316, 17317, 17318
# the output goes to Kafka; "off": no Kafka, its messages dropped (kafka.enable),
# and the tests of the output are left out
KAFKA = os.environ.get("ME_TEST_KAFKA", "127.0.0.1:9092")
INTERVAL = 0.02         # depth_interval_ms of the tests
failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print("FAIL:", what)


def kafka_client(**more):
    """the settings of a client of the test: no log of librdkafka on stderr
    (errors still come as exceptions), and not long to wait for a broker
    that is not there"""
    cfg = {"bootstrap.servers": KAFKA, "log_level": 0, "socket.connection.setup.timeout.ms": 5000}
    cfg.update(more)
    return cfg


TOPICS = {"orders": "orders", "trades": "trades", "balances": "balances"}      # KAFKA_TOPIC_xxx of ut_define.h
PARTITIONS = 3


def kafka_topics():
    """the topics of the engine, made if they are not there, with PARTITIONS each or more. They are the same for
    every test: each reads from where they ended when it began (kafka_ends), and none is ever deleted"""
    from confluent_kafka.admin import AdminClient, NewPartitions, NewTopic
    admin = AdminClient(kafka_client())
    there = admin.list_topics(timeout=10).topics
    futures = {}
    new = [NewTopic(t, PARTITIONS, 1) for t in TOPICS.values() if t not in there]
    if new:
        futures.update(admin.create_topics(new))
    few = [NewPartitions(t, PARTITIONS) for t in TOPICS.values() if t in there and len(there[t].partitions) < PARTITIONS]
    if few:
        futures.update(admin.create_partitions(few))
    for future in futures.values():
        future.result()
    for _ in range(100):
        there = admin.list_topics(timeout=10).topics
        if all(t in there and len(there[t].partitions) >= PARTITIONS for t in TOPICS.values()):
            return
        time.sleep(0.1)
    raise RuntimeError("Kafka does not make the topics")


def kafka_try(call):
    """call, again for some seconds if Kafka is not ready: a topic, or the first group, was just made"""
    from confluent_kafka import KafkaException
    for tries in range(100):
        try:
            return call()
        except KafkaException:
            if tries == 99:
                raise
            time.sleep(0.1)


def kafka_ends():
    """where the topics end now: {(topic, partition): offset}"""
    from confluent_kafka import Consumer, TopicPartition
    consumer = Consumer(kafka_client(**{"group.id": "me_test", "enable.auto.commit": False}))
    ends = {}
    for topic in TOPICS.values():
        for p in consumer.list_topics(topic, timeout=10).topics[topic].partitions:
            ends[(topic, p)] = kafka_try(lambda: consumer.get_watermark_offsets(TopicPartition(topic, p), timeout=10))[1]
    consumer.close()
    return ends


def kafka_read(since):
    """every message from since (a kafka_ends of before) to where the topics end now, as (topic, key, value)"""
    from confluent_kafka import Consumer, TopicPartition
    left = {}       # of each partition, up to where it is still to be read
    for at, end in kafka_ends().items():
        if end > since.get(at, 0):
            left[at] = end
    out = []
    if not left:
        return out
    consumer = Consumer(kafka_client(**{"group.id": "me_test", "enable.auto.commit": False}))
    consumer.assign([TopicPartition(t, p, since.get((t, p), 0)) for t, p in left])      # no group to join
    deadline = time.time() + 60
    while left and time.time() < deadline:
        for m in consumer.consume(num_messages=10000, timeout=0.5):
            at = (m.topic(), m.partition())
            if m.error() is None and at in left:
                out.append((m.topic(), m.key(), m.value()))
                if m.offset() + 1 >= left[at]:
                    del left[at]
    consumer.close()
    check(not left, f"Kafka is not read to its end: {left}")
    return out


def kafka_group(group, since):
    """a new consumer group that begins there, not with what other tests have left"""
    from confluent_kafka import Consumer, TopicPartition
    consumer = Consumer(kafka_client(**{"group.id": group, "enable.auto.commit": False}))
    offsets = [TopicPartition(t, p, offset) for (t, p), offset in since.items()]
    kafka_try(lambda: consumer.commit(offsets=offsets, asynchronous=False))
    consumer.close()


class Engine:
    def __init__(self, binary, workdir):
        self.binary, self.workdir, self.proc = binary, workdir, None
        src = os.path.join(os.path.dirname(os.path.abspath(binary)))
        for f in ("assets.json", "markets.json", "fee.json"):
            shutil.copy(os.path.join(src, f), workdir)
        cfg = json.load(open(os.path.join(src, "config.json")))
        cfg["log"]["path"] = os.path.join(workdir, "log", "me")
        cfg["log"]["levels"] = "fatal, error, warn, info"
        cfg["svr"]["bind"] = f"tcp@127.0.0.1:{PORT}"
        cfg["cli"]["bind"] = f"tcp@127.0.0.1:{CLI_PORT}"
        cfg["data_dir"] = os.path.join(workdir, "data")
        cfg["binlog_flush_interval_ms"] = 2        # ms: a reply waits for the binlog, a round or two
        cfg["binlog_file_size"] = 4096          # small files: rotation is tested too
        cfg["depth_notify"]["bind"] = f"tcp@127.0.0.1:{NOTIFY_PORT}"
        cfg["depth_interval_ms"] = int(INTERVAL * 1000)
        cfg["balance_notify_interval_ms"] = 0   # only depth on the notify port, but in its own test
        cfg["depth_max_orders"] = 100           # small: the cut of a side is tested too
        self.since = {}         # where its output begins in Kafka
        if KAFKA != "off":
            kafka_topics()
            self.since = kafka_ends()
        cfg["kafka"]["enable"] = KAFKA != "off"
        cfg["kafka"]["brokers"] = KAFKA
        self.cfg = cfg
        self.markets = json.load(open(os.path.join(src, "markets.json")))
        self.writers({"BTCUSDT": "major", "ETHUSDT": "major"}, 2)

    def writers(self, groups, shared):
        """the writer groups ({market name: group}) and the shared writers:
        for the next start, which may change them (they are not kept)"""
        for m in self.markets:
            m.pop("writer", None)
            if m["name"] in groups:
                m["writer"] = groups[m["name"]]
        self.cfg["writer_num"] = shared
        self.save()

    def save(self):
        json.dump(self.markets, open(os.path.join(self.workdir, "markets.json"), "w"))
        json.dump(self.cfg, open(os.path.join(self.workdir, "config.json"), "w"))

    def start(self):
        self.proc = subprocess.Popen([self.binary, os.path.join(self.workdir, "config.json")])
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", PORT), timeout=1).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("matchengine did not start")

    def stop(self, sig=signal.SIGTERM):
        self.proc.send_signal(sig)
        code = self.proc.wait(30)
        if sig == signal.SIGTERM:
            check(code == 0, f"exit code {code} after SIGTERM")

    def wait_output(self, timeout=20):
        """until the output is with Kafka: before a kill, which loses what is
        not (doc/matchengine_design.md, section 11), and the lines of the
        balances would not add up"""
        if KAFKA == "off":
            return
        deadline = time.time() + timeout
        while time.time() < deadline:
            status = self.cli("status")
            queue = re.search(r"output queue: (\d+) of", status)
            held = re.search(r"kafka: (\d+) messages", status)
            if queue and held and queue.group(1) == "0" and held.group(1) == "0":
                return
            time.sleep(0.05)
        check(False, "the output is not with Kafka in time")

    def messages(self):
        """the output of this engine in Kafka: {kind: [(key, JSON object), ...]}"""
        kinds = {topic: kind for kind, topic in TOPICS.items()}
        out = {kind: [] for kind in TOPICS}
        for topic, key, value in kafka_read(self.since):
            out[kinds[topic]].append((key.decode() if key else None, json.loads(value)))
        return out

    def cli(self, line):
        s = socket.create_connection(("127.0.0.1", CLI_PORT), timeout=5)
        s.sendall((line + "\n").encode())
        time.sleep(0.2)
        out = s.recv(65536).decode()
        s.close()
        return out


def settle(n):
    """wait until the depth thread has told of every change: no push for
    a few intervals. Returns the pushes that came, [[market_id, version,
    time], ...]"""
    told = []
    while True:
        p = n.push(5 * INTERVAL)
        if p is None:
            return told
        check(p[0] == CMD_DEPTH_NOTIFY, f"push command {p[0]}")
        told += p[1]


# names to ids, from asset.list and market.list: requests name assets and
# markets by id, replies give both
A = {}
M = {}
MARKET_ASSETS = {}      # market name -> (stock name, money name)


def load_ids(c):
    A.update({a["name"]: a["id"] for a in c.call(CMD_ASSET_LIST)})
    markets = c.call(CMD_MARKET_LIST)
    M.update({m["name"]: m["id"] for m in markets})
    MARKET_ASSETS.update({m["name"]: (m["stock"], m["money"]) for m in markets})


def balances(c, user, *assets):
    """balances by asset name, of the assets named"""
    r = c.call(CMD_ASSET_QUERY, user, *[A[a] for a in assets])
    return {a: {k: D(v) for k, v in b.items() if k != "id"} for a, b in r.items()}


def avail(c, user, asset):
    return balances(c, user, asset)[asset]["available"]


def state(c, users, assets, markets):
    """everything the tests can see: balances, pending orders, the depth.
    A connection of its own to the notify port: one left unread through
    the requests before would have missed its heartbeats"""
    n = Client("127.0.0.1", NOTIFY_PORT)
    settle(n)
    n.close()
    s = {}
    for u in users:
        s[("b", u)] = c.call(CMD_ASSET_QUERY, u, *[A[a] for a in assets])
        for m in markets:
            s[("o", u, m)] = c.call(CMD_ORDER_PENDING, u, M[m], 0, 100)["records"]
        s[("o", u)] = c.call(CMD_ORDER_PENDING, u, 0, 0, 100)    # every market
    for m in markets:
        d = c.call(CMD_DEPTH_QUERY, M[m], 50)
        s[("d", m)] = (d["asks"], d["bids"])     # not the version and time: they change on a restart
    return s


def test_basic(c, n, eng):
    assets = json.load(open(os.path.join(eng.workdir, "assets.json")))
    r = c.call(CMD_ASSET_LIST)
    check([(a["id"], a["name"]) for a in r] == [(a["id"], a["name"]) for a in assets], "asset.list")
    ids = {a["name"]: a["id"] for a in assets}
    r = c.call(CMD_MARKET_LIST)
    check([(m["id"], m["name"], m["stock_id"], m["money_id"]) for m in r] ==
          [(m["id"], m["name"], ids[m["stock"]], ids[m["money"]]) for m in eng.markets], "market.list")
    steps = {m["name"]: m["depth_steps"] for m in r}
    check(steps == {m["name"]: m.get("depth_steps", []) for m in eng.markets}, "depth_steps")
    check(steps["ETHBTC"] == [] and steps["ETHUSDT"] == ["0.05", "2", "50"], f"depth_steps: {steps['ETHUSDT']}")
    load_ids(c)

    # deposits, and the same business id twice
    check(c.call(CMD_ASSET_UPDATE, 1, A["USDT"], "deposit", 1, "100000", {"tx": "a"}) == "success", "deposit")
    c.call(CMD_ASSET_UPDATE, 2, A["BTC"], "deposit", 2, "10", None)
    try:
        c.call(CMD_ASSET_UPDATE, 1, A["USDT"], "deposit", 1, "100000", None)
        check(False, "a repeated business id must be refused")
    except RpcError as e:
        check(e.code == 14, "repeat update code")
    # too many decimals, an unknown asset, a withdrawal of more than there is
    for params, code in (((1, A["USDT"], "deposit", 9, "1.000000001", None), 1),
                         ((1, 999, "deposit", 9, "1", None), 1),
                         ((1, A["USDT"], "withdraw", 9, "-100001", None), 10)):
        try:
            c.call(CMD_ASSET_UPDATE, *params)
            check(False, f"must be refused: {params}")
        except RpcError as e:
            check(e.code == code, f"code {e.code} for {params}, {code} expected")
    check(avail(c, 1, "USDT") == D("100000"), "balance after deposit")

    # an amount is at most 10^18 in the scale of its asset: 10 billion USDT
    # (8 decimals), and not a unit more
    check(c.call(CMD_ASSET_UPDATE, 30, A["USDT"], "deposit", 30, "10000000000", None) == "success", "10^18")
    try:
        c.call(CMD_ASSET_UPDATE, 30, A["USDT"], "deposit", 31, "10000000000.00000001", None)
        check(False, "past 10^18 must be refused")
    except RpcError as e:
        check(e.code == 1, f"past 10^18: code {e.code}")

    # a bid of user 1: 1 BTC at 50000, frozen 50000 USDT
    o1 = c.call(CMD_ORDER_PUT_LIMIT, 1, M["BTCUSDT"], BID, "1", "50000", "test")
    b = balances(c, 1, "USDT")["USDT"]
    check(b["available"] == D("50000") and b["frozen"] == D("50000"), f"frozen of the bid {b}")
    check(D(o1["left"]) == 1, "left of a new order")

    # an ask of user 2: 0.4 BTC at 49000 takes it at 50000 (the maker's price)
    o2 = c.call(CMD_ORDER_PUT_LIMIT, 2, M["BTCUSDT"], ASK, "0.4", "49000", "test")
    check(D(o2["left"]) == 0 and D(o2["filled_money"]) == D("20000"), f"taker filled {o2}")
    # taker user 2 pays 0.2% of 20000 in USDT; maker user 1 pays 0.1% in USDT
    check(D(o2["money_fee"]) == D("40"), f"taker fee {o2['money_fee']}")
    b1, b2 = balances(c, 1, "USDT", "BTC"), balances(c, 2, "USDT", "BTC")
    check(b1["USDT"]["available"] == D("49980") and b1["USDT"]["frozen"] == D("30000"), f"user 1 USDT {b1}")
    check(b1["BTC"]["available"] == D("0.4"), f"user 1 BTC {b1}")
    check(b2["BTC"]["available"] == D("9.6") and b2["USDT"]["available"] == D("19960"), f"user 2 {b2}")
    check(avail(c, 0, "USDT") == D("60"), "fees of the system user")

    # the book, a pending order, its detail, the market
    settle(n)
    d = c.call(CMD_DEPTH_QUERY, M["BTCUSDT"], 10)
    check(d["bids"] == [["50000.00", "0.600000"]] and d["asks"] == [], f"depth {d}")
    p = c.call(CMD_ORDER_PENDING, 1, M["BTCUSDT"], 0, 10)
    check(p["total"] == 1 and p["records"][0]["id"] == o1["id"], "pending")
    check(c.call(CMD_ORDER_PENDING_DETAIL, M["BTCUSDT"], o1["id"])["left"] == "0.600000", "detail")
    s = c.call(CMD_MARKET_STATUS, M["BTCUSDT"])
    check(s["last"] == "50000.00" and s["bid"] == "50000.00" and s["ask"] is None, f"status {s}")

    test_depth(c, n)
    test_notify(c, n)
    test_market(c)
    test_max(c)
    test_pending_all(c)
    test_order_book(c)

    # cancel: by another user no, by the owner yes, the frozen money comes back
    try:
        c.call(CMD_ORDER_CANCEL, 2, M["BTCUSDT"], o1["id"])
        check(False, "cancel by another user")
    except RpcError as e:
        check(e.code == 13, "user not match")
    c.call(CMD_ORDER_CANCEL, 1, M["BTCUSDT"], o1["id"])
    b = balances(c, 1, "USDT")["USDT"]
    check(b["available"] == D("79980") and b["frozen"] == 0, f"after cancel {b}")

    # the bid fee from the stock when the money is not enough: user 3 has
    # just the 0.1 * 50000 it freezes
    c.call(CMD_ASSET_UPDATE, 3, A["USDT"], "deposit", 3, "5000", None)
    c.call(CMD_ORDER_PUT_LIMIT, 2, M["BTCUSDT"], ASK, "0.1", "50000", "test")
    o3 = c.call(CMD_ORDER_PUT_LIMIT, 3, M["BTCUSDT"], BID, "0.1", "50000", "test")
    check(D(o3["stock_fee"]) == D("0.0002") and D(o3["money_fee"]) == 0, f"fee in stock {o3}")
    b = balances(c, 3, "BTC", "USDT")
    check(b["BTC"]["available"] == D("0.0998") and b["USDT"]["available"] == 0, f"user 3 {b}")

    # BTCUSDT and ETHUSDT share the writer of the group "major", the others
    # share 2 after it, in turn
    listing = {l.split()[1]: l.split() for l in eng.cli("market").splitlines() if l.strip()}
    check(listing["BTCUSDT"][3:6] == ["writer", "0", "major"], f"writer of BTCUSDT {listing['BTCUSDT']}")
    check(listing["ETHUSDT"][3:6] == ["writer", "0", "major"], f"writer of ETHUSDT {listing['ETHUSDT']}")
    check(listing["ETHBTC"][3:6] == ["writer", "1", "shared"], f"writer of ETHBTC {listing['ETHBTC']}")
    check(listing["USDCUSDT"][3:6] == ["writer", "2", "shared"], f"writer of USDCUSDT {listing['USDCUSDT']}")
    check(listing["BNBUSDT"][3:6] == ["writer", "1", "shared"], f"writer of BNBUSDT {listing['BNBUSDT']}")

    # a market suspended refuses orders
    eng.cli("market suspend ETHUSDT")
    time.sleep(0.1)
    try:
        c.call(CMD_ORDER_PUT_LIMIT, 2, M["ETHUSDT"], ASK, "1", "3000", "test")
        check(False, "a suspended market takes an order")
    except RpcError as e:
        check(e.code == 15, "market suspended")
    eng.cli(f"market resume {M['ETHUSDT']}")      # the cli takes a name or an id
    o = c.call(CMD_ORDER_PUT_LIMIT, 2, M["ETHUSDT"], BID, "0.001", "1000", "test")
    check(o["market_id"] == M["ETHUSDT"] and o["market"] == "ETHUSDT", f"market of an order {o}")
    c.call(CMD_ORDER_CANCEL, 2, M["ETHUSDT"], o["id"])


FINISHED = {}     # an order cancelled in test_finished, to look for after a restart


def test_finished(c):
    """order.pending_detail finds an order of the book, and one that finished
    lately, filled or cancelled, with finished set"""
    btc = M["BTCUSDT"]
    c.call(CMD_ASSET_UPDATE, 60, A["USDT"], "deposit", 6000, "2000", None)
    c.call(CMD_ASSET_UPDATE, 61, A["BTC"], "deposit", 6100, "1", None)

    # in the book, then cancelled: still found, as it ended
    low = c.call(CMD_ORDER_PUT_LIMIT, 60, btc, BID, "0.001", "1", "test")
    d = c.call(CMD_ORDER_PENDING_DETAIL, btc, low["id"])
    check(d["id"] == low["id"] and d["finished"] is False, f"an order in the book {d}")
    c.call(CMD_ORDER_CANCEL, 60, btc, low["id"])
    d = c.call(CMD_ORDER_PENDING_DETAIL, btc, low["id"])
    check(d is not None and d["finished"] is True and D(d["left"]) == D("0.001") and D(d["frozen"]) == 0,
          f"an order cancelled just now {d}")
    FINISHED["cancelled"] = low["id"]

    # filled at once, never in the book: found too
    ask = c.call(CMD_ORDER_PUT_LIMIT, 61, btc, ASK, "0.001", "1000000", "test")
    bid = c.call(CMD_ORDER_PUT_LIMIT, 60, btc, BID, "0.001", "1000000", "test")
    check(D(bid["left"]) == 0, f"a bid that takes it all {bid}")
    d = c.call(CMD_ORDER_PENDING_DETAIL, btc, bid["id"])
    check(d is not None and d["finished"] is True and D(d["left"]) == 0, f"an order filled at once {d}")
    if c.call(CMD_ORDER_PENDING_DETAIL, btc, ask["id"])["finished"] is False:
        c.call(CMD_ORDER_CANCEL, 61, btc, ask["id"])

    check(c.call(CMD_ORDER_PENDING_DETAIL, btc, 10 ** 15) is None, "an order that never was")


def test_depth(c, n):
    """the version of the depth, levels merged by an interval, a side cut
    at depth_max_orders; the orders are cancelled after"""
    btc = M["BTCUSDT"]
    d = c.call(CMD_DEPTH_QUERY, btc, 10)
    check(d["version"] > 0 and d["time"] > 0, f"version and time of the depth {d}")
    u = c.call(CMD_DEPTH_QUERY, btc, 10, None, d["version"])
    check(u == {"version": d["version"], "time": u["time"], "unchanged": True}, f"depth unchanged {u}")

    c.call(CMD_ASSET_UPDATE, 9, A["USDT"], "deposit", 90, "10000000", None)
    c.call(CMD_ASSET_UPDATE, 9, A["BTC"], "deposit", 91, "10", None)
    ids = []
    for side, amount, price in ((ASK, "0.1", "50100.10"), (ASK, "0.2", "50100.90"), (ASK, "0.3", "50101.50"),
                                (BID, "0.1", "49000.10"), (BID, "0.2", "49000.90"), (BID, "0.3", "48999.50")):
        ids.append(c.call(CMD_ORDER_PUT_LIMIT, 9, btc, side, amount, price, "test")["id"])
    settle(n)
    d2 = c.call(CMD_DEPTH_QUERY, btc, 10, None, d["version"])
    check(d2["version"] != d["version"] and "unchanged" not in d2, "the version moves with the book")
    m = c.call(CMD_DEPTH_QUERY, btc, 10, "1")
    check(m["asks"] == [["50101.00", "0.300000"], ["50102.00", "0.300000"]], f"asks merged {m['asks']}")
    check(m["bids"] == [["50000.00", "0.600000"], ["49000.00", "0.300000"], ["48999.00", "0.300000"]],
          f"bids merged {m['bids']}")
    m = c.call(CMD_DEPTH_QUERY, btc, 2, "100")
    check(m["bids"] == [["50000.00", "0.600000"], ["49000.00", "0.300000"]], f"bids by 100, 2 levels {m['bids']}")  # 48999.50 goes to 48900

    # a side of more than depth_max_orders (100) orders: a level that may be
    # cut is left out
    for i in range(120):
        ids.append(c.call(CMD_ORDER_PUT_LIMIT, 9, btc, BID, "0.001", "40000", "test")["id"])
    settle(n)
    b = c.call(CMD_DEPTH_QUERY, btc, 10)["bids"]
    check([p for p, _ in b] == ["50000.00", "49000.90", "49000.10", "48999.50"], f"the cut level is left out {b}")

    # the best level alone has more: it is there, with the amount of the first 100 orders
    for i in range(120):
        ids.append(c.call(CMD_ORDER_PUT_LIMIT, 9, btc, BID, "0.001", "50050", "test")["id"])
    settle(n)
    b = c.call(CMD_DEPTH_QUERY, btc, 10)["bids"]
    check(b == [["50050.00", "0.100000"]], f"the best level is never left out {b}")
    b = c.call(CMD_DEPTH_QUERY, btc, 10, "100")["bids"]
    check(b == [["50000.00", "0.100000"]], f"the best level merged {b}")
    for oid in ids:
        c.call(CMD_ORDER_CANCEL, 9, btc, oid)
    settle(n)
    check(c.call(CMD_DEPTH_QUERY, btc, 10)["bids"] == [["50000.00", "0.600000"]], "depth after the cancels")


def test_market(c):
    """market orders: none on an empty side; a bid spends money over two
    levels and gets back what pays for no unit; an ask takes what there is
    and gets back the rest; never in the book, nothing left frozen"""
    eth = M["ETHUSDT"]
    c.call(CMD_ASSET_UPDATE, 20, A["ETH"], "deposit", 2000, "10", None)
    c.call(CMD_ASSET_UPDATE, 21, A["USDT"], "deposit", 2001, "100000", None)
    c.call(CMD_ASSET_UPDATE, 22, A["ETH"], "deposit", 2002, "5", None)
    try:
        c.call(CMD_ORDER_PUT_MARKET, 22, eth, ASK, "1")
        check(False, "a market ask on an empty side")
    except RpcError as e:
        check(e.code == 16, f"no liquidity: code {e.code}")

    def settled(user, o):
        b = balances(c, user, "ETH", "USDT")
        check(b["ETH"]["frozen"] == 0 and b["USDT"]["frozen"] == 0, f"nothing frozen after a market order {b}")
        return b

    # a bid of 4500 USDT: 1 ETH at 3000, then 1500 / 3010 = 0.49833 ETH at 3010
    a1 = c.call(CMD_ORDER_PUT_LIMIT, 20, eth, ASK, "1", "3000", "test")
    a2 = c.call(CMD_ORDER_PUT_LIMIT, 20, eth, ASK, "1", "3010", "test")
    o = c.call(CMD_ORDER_PUT_MARKET, 21, eth, BID, "4500", "test")
    check(o["type"] == 2 and D(o["amount"]) == D("4500"), f"a market bid {o}")
    check(D(o["price"]) == D("3150"), f"its price is the protection: 3000 + 5% {o}")
    check(D(o["filled_stock"]) == D("1.49833") and D(o["filled_money"]) == D("4499.9733"), f"what it took {o}")
    check(D(o["left"]) == D("0.0267") and D(o["frozen"]) == 0, f"the money it did not spend {o}")
    b = settled(21, o)
    check(b["USDT"]["available"] == D("100000") - D(o["filled_money"]) - D(o["money_fee"]), f"USDT of the bidder {b}")
    check(b["ETH"]["available"] == D(o["filled_stock"]) - D(o["stock_fee"]), f"ETH of the bidder {b}")
    check(c.call(CMD_ORDER_PENDING, 21, eth, 0, 10)["total"] == 0, "a market order is never in the book")
    left = c.call(CMD_ORDER_PENDING_DETAIL, eth, a2["id"])
    check(D(left["left"]) == D("0.50167"), f"the second ask after it {left}")

    # too little money for one unit at the best price: no trade
    small = c.call(CMD_ORDER_PUT_MARKET, 21, eth, BID, "0.01", "test")
    check(D(small["filled_stock"]) == 0 and D(small["left"]) == D("0.01"), f"a bid that buys nothing {small}")
    check(settled(21, small)["USDT"] == b["USDT"], "nothing spent")

    # an ask of 5 ETH into bids of 0.8 ETH: 0.8 sold, 4.2 back
    c.call(CMD_ORDER_CANCEL, 20, eth, a2["id"])
    c.call(CMD_ORDER_PUT_LIMIT, 21, eth, BID, "0.5", "2990", "test")
    c.call(CMD_ORDER_PUT_LIMIT, 21, eth, BID, "0.3", "2980", "test")
    s = c.call(CMD_ORDER_PUT_MARKET, 22, eth, ASK, "5", "test")
    check(D(s["filled_stock"]) == D("0.8") and D(s["filled_money"]) == D("2389"), f"a market ask {s}")
    check(D(s["price"]) == D("2840.5"), f"its protection: 2990 - 5% {s}")
    check(D(s["left"]) == D("4.2"), f"what it did not sell {s}")
    b = settled(22, s)
    check(b["ETH"]["available"] == D("4.2"), f"ETH of the seller {b}")
    check(b["USDT"]["available"] == D(s["filled_money"]) - D(s["money_fee"]), f"USDT of the seller {b}")
    check(c.call(CMD_ORDER_PENDING, 21, eth, 0, 10)["total"] == 0, "the bids are taken")

    # the protection, 5% by default: a bid takes 3000 and 3100, not 3200
    asks = [c.call(CMD_ORDER_PUT_LIMIT, 20, eth, ASK, "1", p, "test")["id"] for p in ("3000", "3100", "3200")]
    o = c.call(CMD_ORDER_PUT_MARKET, 21, eth, BID, "10000", "test")
    check(D(o["price"]) == D("3150") and D(o["filled_stock"]) == D("2") and D(o["filled_money"]) == D("6100"),
          f"a bid stops at the protection {o}")
    check(D(o["left"]) == D("3900"), f"the money past it is given back {o}")
    settled(21, o)
    check(c.call(CMD_ORDER_PENDING_DETAIL, eth, asks[2])["left"] == "1.00000", "the ask past it is still there")
    c.call(CMD_ORDER_CANCEL, 20, eth, asks[2])

    # and an ask takes 3000 and 2900, not 2800
    bids = [c.call(CMD_ORDER_PUT_LIMIT, 21, eth, BID, "0.1", p, "test")["id"] for p in ("3000", "2900", "2800")]
    s = c.call(CMD_ORDER_PUT_MARKET, 22, eth, ASK, "1", "test")
    check(D(s["price"]) == D("2850") and D(s["filled_stock"]) == D("0.2") and D(s["left"]) == D("0.8"),
          f"an ask stops at the protection {s}")
    settled(22, s)
    check(c.call(CMD_ORDER_PENDING_DETAIL, eth, bids[2])["left"] == "0.10000", "the bid past it is still there")
    c.call(CMD_ORDER_CANCEL, 21, eth, bids[2])


def test_max(c):
    """a taker adds up no more than 10^18 either: an ask that trades at the
    prices of bids above its own takes in more money than it was checked
    for, and stops once the next trade would pass the bound"""
    btc = M["BTCUSDT"]
    for i in range(2):
        c.call(CMD_ASSET_UPDATE, 41, A["USDT"], "deposit", 4100 + i, "10000000000", None)
    c.call(CMD_ASSET_UPDATE, 40, A["BTC"], "deposit", 4000, "200000", None)
    bids = [c.call(CMD_ORDER_PUT_LIMIT, 41, btc, BID, "100000", "100000", "test")["id"] for _ in range(2)]
    o = c.call(CMD_ORDER_PUT_LIMIT, 40, btc, ASK, "200000", "1", "test")
    check(D(o["filled_money"]) == D("10000000000") and D(o["left"]) == D("100000"), f"one trade, then the bound {o}")
    check(D(o["frozen"]) == 0 and c.call(CMD_ORDER_PENDING, 40, btc, 0, 10)["total"] == 0,
          f"stopped: not in the book, the rest given back {o}")
    check(balances(c, 40, "BTC")["BTC"]["available"] == D("100000"), "the BTC it did not sell")
    check(c.call(CMD_ORDER_PENDING_DETAIL, btc, bids[1])["left"] == "100000.000000", "the second bid is there")
    c.call(CMD_ORDER_CANCEL, 41, btc, bids[1])


def test_pending_all(c):
    """order.pending with market 0: the orders of a user in every market,
    newest first; a market leaves the list with the last order there"""
    c.call(CMD_ASSET_UPDATE, 50, A["USDT"], "deposit", 50, "10000", None)
    puts = [("BTCUSDT", "0.001", "1000"), ("ETHUSDT", "0.01", "100"),
            ("BTCUSDT", "0.001", "1001"), ("BNBUSDT", "0.01", "10")]
    ids = [c.call(CMD_ORDER_PUT_LIMIT, 50, M[m], BID, a, p, "test")["id"] for m, a, p in puts]
    p = c.call(CMD_ORDER_PENDING, 50, 0, 0, 10)
    check(p["total"] == 4 and [o["id"] for o in p["records"]] == ids[::-1], f"pending of every market {p}")
    check([o["market"] for o in p["records"]] == ["BNBUSDT", "BTCUSDT", "ETHUSDT", "BTCUSDT"], "their markets")
    p = c.call(CMD_ORDER_PENDING, 50, 0, 1, 2)
    check(p["total"] == 4 and [o["id"] for o in p["records"]] == [ids[2], ids[1]], f"a page of them {p}")
    p = c.call(CMD_ORDER_PENDING, 50, 0, 4, 10)
    check(p["total"] == 4 and p["records"] == [], f"past the end {p}")

    # the last order in ETHUSDT goes: so does the market
    c.call(CMD_ORDER_CANCEL, 50, M["ETHUSDT"], ids[1])
    p = c.call(CMD_ORDER_PENDING, 50, 0, 0, 10)
    check([o["id"] for o in p["records"]] == [ids[3], ids[2], ids[0]], f"after a cancel {p}")
    for (m, _, _), i in zip(puts, ids):
        if i != ids[1]:
            c.call(CMD_ORDER_CANCEL, 50, M[m], i)
    p = c.call(CMD_ORDER_PENDING, 50, 0, 0, 10)
    check(p["total"] == 0 and p["records"] == [], f"none left {p}")
    check(c.call(CMD_ORDER_PENDING, 51, 0, 0, 10)["total"] == 0, "a user that never had orders")
    try:
        c.call(CMD_ORDER_PENDING, 50, 999, 0, 10)
        check(False, "an unknown market")
    except RpcError as e:
        check(e.code == 1, f"unknown market: code {e.code}")


def test_order_book(c):
    """order.book: every order of a side, the best price first; page by page, also when the last order of a page is
    gone, or others have come before it"""
    bnb = M["BNBUSDT"]
    c.call(CMD_ASSET_UPDATE, 70, A["USDT"], "deposit", 70, "10000", None)
    c.call(CMD_ASSET_UPDATE, 71, A["BNB"], "deposit", 71, "100", None)
    check(c.call(CMD_ORDER_BOOK, bnb, BID, 10) == {"total": 0, "records": []}, "an empty side")
    orders = {ASK: [], BID: []}
    for i in range(40):
        side = ASK if i % 2 else BID
        price = 700 + i * 7 % 5 if side == ASK else 600 - i * 7 % 5
        orders[side].append(c.call(CMD_ORDER_PUT_LIMIT, 71 if side == ASK else 70, bnb, side, "0.1", str(price), "book"))
    for side, sign in ((ASK, 1), (BID, -1)):
        want = sorted(orders[side], key=lambda o: (D(o["price"]) * sign, o["id"]))
        got = c.call(CMD_ORDER_BOOK, bnb, side, 100)
        check(got == {"total": 20, "records": want}, f"side {side}: {[(o['price'], o['id']) for o in got['records']]}")
        pages, last = [], []
        while True:
            page = c.call(CMD_ORDER_BOOK, bnb, side, 7, *last)["records"]
            pages += page
            if len(page) < 7:
                break
            last = [page[-1]["price"], page[-1]["id"]]
        check(pages == want, f"side {side}: {len(pages)} orders by pages")
        third = want[8]["price"]
        check(c.call(CMD_ORDER_BOOK, bnb, side, 100, third)["records"] == [o for o in want if D(o["price"]) * sign >= D(third) * sign],
              f"side {side}: from a price on")
        # the last order of a page is cancelled before the next is asked for
        c.call(CMD_ORDER_CANCEL, want[6]["user"], bnb, want[6]["id"])
        got = c.call(CMD_ORDER_BOOK, bnb, side, 3, want[6]["price"], want[6]["id"])
        check(got == {"total": 19, "records": want[7:10]}, f"side {side}: after an order that is gone")
        check(c.call(CMD_ORDER_BOOK, bnb, side, 5, want[-1]["price"], want[-1]["id"])["records"] == [], "after the last")
        for o in want[:6] + want[7:]:
            c.call(CMD_ORDER_CANCEL, o["user"], bnb, o["id"])
    for params in ((999, ASK, 10), (bnb, 3, 10), (bnb, ASK, 0), (bnb, ASK, 101), (bnb, ASK), (bnb, ASK, 10, 700),
                   (bnb, ASK, 10, "0"), (bnb, ASK, 10, "-1"), (bnb, ASK, 10, None, 5), (bnb, ASK, 10, "700", "x")):
        try:
            c.call(CMD_ORDER_BOOK, *params)
            check(False, f"not refused: {params}")
        except RpcError as e:
            check(e.code == 1, f"{params}: code {e.code}")


def check_pending_all(c, users):
    """the orders of every market of a user are those of each market, merged
    by id, newest first"""
    for u in users:
        merged = []
        total = 0
        for m in M.values():
            p = c.call(CMD_ORDER_PENDING, u, m, 0, 100)
            merged += p["records"]
            total += p["total"]
        merged.sort(key=lambda o: o["id"], reverse=True)
        p = c.call(CMD_ORDER_PENDING, u, 0, 0, 100)
        check(p["total"] == total and p["records"] == merged[:100], f"pending of every market of user {u}")


def test_notify(c, n):
    """a change of a book is told once, in the next interval, with the
    version the depth then has; nothing is told while nothing changes"""
    eth = M["ETHUSDT"]
    settle(n)
    check(n.push(10 * INTERVAL) is None, "a push while no book changed")
    o = c.call(CMD_ORDER_PUT_LIMIT, 9, eth, BID, "0.01", "2000", "test")
    told = settle(n)
    check(len(told) == 1 and told[0][0] == eth, f"one push for ETHUSDT {told}")
    if len(told) == 1:
        d = c.call(CMD_DEPTH_QUERY, eth, 10)
        check(d["version"] == told[0][1] and d["time"] == told[0][2], f"the depth told {told[0]}, {d}")
        check(len(d["bids"]) == 1 and d["bids"][0][0] == "2000.00", f"the bid in the depth told {d}")
    c.call(CMD_ORDER_CANCEL, 9, eth, o["id"])
    settle(n)


def test_random(c, users, rounds):
    """random orders on two markets; the totals of every asset must stay"""
    import random
    rnd = random.Random(7)
    for u in users:
        c.call(CMD_ASSET_UPDATE, u, A["USDT"], "deposit", 1000 + u, "1000000", None)
        c.call(CMD_ASSET_UPDATE, u, A["BTC"], "deposit", 2000 + u, "100", None)
        c.call(CMD_ASSET_UPDATE, u, A["SHIB"], "deposit", 3000 + u, "100000000000", None)
    ids = []
    for i in range(rounds):
        u = rnd.choice(users)
        if rnd.random() < 0.15 and ids:
            m, oid, owner = ids.pop(rnd.randrange(len(ids)))
            try:
                c.call(CMD_ORDER_CANCEL, owner, M[m], oid)
            except RpcError as e:
                check(e.code == 12, "cancel of a gone order")
            continue
        if rnd.random() < 0.7:
            m, price = "BTCUSDT", str(D(rnd.randint(49000, 51000)) + D(rnd.randint(0, 99)) / 100)
            amount = str(D(rnd.randint(100, 300000)) / 1000000)
        else:
            m, price = "SHIBUSDT", str(D(rnd.randint(1000, 1100)) / 100000000)
            amount = str(rnd.randint(10000, 5000000))
        try:
            o = c.call(CMD_ORDER_PUT_LIMIT, u, M[m], rnd.choice((ASK, BID)), amount, price, "rnd")
            if D(o["left"]) > 0:
                ids.append((m, o["id"], u))
        except RpcError as e:
            check(e.code == 10, f"order refused with {e.code}")


def binlog_range(path):
    """the first and last sequence numbers of a binlog file, from the heads of
    its segments: | size u32 | crc32 u32 | first u64 | last u64 | count u32 |
    the counters of order, trade and balance ids u64 |"""
    data = open(path, "rb").read()
    first = None
    last = None
    pos = 0
    while pos + 52 <= len(data):
        size, crc, seg_first, seg_last, count = struct.unpack_from("<IIQQI", data, pos)
        if first is None:
            first = seg_first
        last = seg_last
        pos += 52 + size
    return first, last


def snap_index(path):
    """the sequence number a snapshot file is of, from its head:
    | "MESNAP01" | index u64 | ..."""
    head = open(path, "rb").read(16)
    check(head[:8] == b"MESNAP01", f"the head of {path}")
    return struct.unpack_from("<Q", head, 8)[0]


def check_snapshot_split(work):
    """the newest snapshot S goes on with the binlog file S + 1, and no file
    has records on both sides of S; a snapshot is named by its time"""
    snapdir = os.path.join(work, "data", "snapshot")
    snaps = [f for f in os.listdir(snapdir) if f.endswith(".snap")]
    check(snaps, "a snapshot was written")
    if not snaps:
        return
    for f in snaps:
        check(re.fullmatch(r"\d{8}-\d{6}\.snap", f) is not None, f"the name of a snapshot: {f}")
    s = max(snap_index(os.path.join(snapdir, f)) for f in snaps)
    binlog = os.path.join(work, "data", "binlog")
    files = sorted(os.listdir(binlog))
    check(f"{s + 1:020d}.bin" in files, f"binlog file {s + 1} after snapshot {s}: {files}")
    for f in files:
        first, last = binlog_range(os.path.join(binlog, f))
        if first is None:
            continue
        check(last <= s or first > s, f"binlog file {f} holds records {first} to {last}, across snapshot {s}")


def check_summary(work, expected):
    """the summary of the newest snapshot: written next to it, the frozen
    balances what the orders hold, and the totals of the assets as the
    users have them"""
    snapdir = os.path.join(work, "data", "snapshot")
    path = None
    for _ in range(50):         # the child writes it after the snapshot
        names = [f for f in os.listdir(snapdir) if f.endswith(".summary.json")]
        if names:
            # the newest: of the highest sequence number, not the last name
            paths = [os.path.join(snapdir, f) for f in names]
            path = max(paths, key=lambda p: json.load(open(p))["index"])
            break
        time.sleep(0.1)
    check(path is not None, "a summary was written")
    if path is None:
        return
    summary = json.load(open(path))
    check(summary["frozen_matches"], f"frozen balances match the orders: {path}")
    by_name = {a["name"]: a for a in summary["assets"]}
    for name, total in expected.items():
        a = by_name[name]
        check(D(a["frozen"]) == D(a["order_frozen"]), f"{name}: frozen {a['frozen']}, orders hold {a['order_frozen']}")
        check(D(a["available"]) + D(a["frozen"]) == D(a["total"]), f"{name}: total {a['total']}")
        check(D(a["total"]) == total, f"{name}: total {a['total']} in the summary, {total} of the users")
    # the markets: their orders are all of them, what they hold is the
    # order_frozen of the assets, and no book is crossed
    markets = summary["markets"]
    check(sum(m["asks"] + m["bids"] for m in markets) == summary["orders"], "the orders of the markets")
    held = {}
    for m in markets:
        stock, money = MARKET_ASSETS[m["name"]]
        held[stock] = held.get(stock, 0) + D(m["ask_frozen"])
        held[money] = held.get(money, 0) + D(m["bid_frozen"])
        check((m["asks"] == 0) == (m["best_ask"] is None) and (m["bids"] == 0) == (m["best_bid"] is None),
              f"{m['name']}: a best price if it has orders")
        if m["best_ask"] is not None and m["best_bid"] is not None:
            check(D(m["best_ask"]) > D(m["best_bid"]), f"{m['name']}: the book is not crossed")
    for name, a in by_name.items():
        check(held.get(name, 0) == D(a["order_frozen"]), f"{name}: the markets hold {held.get(name, 0)}")
    snap = os.path.basename(path)[:-len(".summary.json")] + ".snap"
    check(os.path.exists(os.path.join(snapdir, snap)), f"{snap} next to its summary")
    if os.path.exists(os.path.join(snapdir, snap)):
        check(snap_index(os.path.join(snapdir, snap)) == summary["index"], f"{snap} and its summary are of one index")


def totals(c, users):
    t = {}
    for u in users + [0]:
        for a, b in balances(c, u, "BTC", "USDT", "SHIB").items():
            t[a] = t.get(a, 0) + b["available"] + b["frozen"]
    return t


# the fields of each output file, short names (matchengine/README.md)
MESSAGE_FIELDS = {
    "orders": {"i", "mi", "m", "u", "tp", "s", "ct", "mt", "p", "q", "l", "fs", "fm", "mf", "sf", "src"},
    "trades": {"i", "t", "mi", "m", "ts", "p", "q", "mn", "ao", "au", "af", "afi", "afa", "bo", "bu", "bf", "bfi", "bfa"},
    "balances": {"i", "t", "u", "ai", "a", "b", "bi", "c", "bl"},     # and d, of most
}


def check_messages(eng):
    """every message of the output has the fields of its kind, and the key
    that keeps its order: the market of a trade, the user of an order or a
    balance change"""
    if KAFKA == "off":
        print("the output is not checked: ME_TEST_KAFKA=off")
        return
    messages = eng.messages()
    lines = {kind: [obj for key, obj in messages[kind]] for kind in MESSAGE_FIELDS}
    check(all(key == str(obj["mi"]) for key, obj in messages["trades"]), "the key of a trade is its market")
    check(all(key == str(obj["u"]) for key, obj in messages["orders"]), "the key of an order is its user")
    check(all(key == str(obj["u"]) for key, obj in messages["balances"]), "the key of a balance change is its user")
    trade_ids = {}
    for key, obj in messages["trades"]:
        trade_ids.setdefault(obj["mi"], []).append(obj["i"])
    check(all(ids == sorted(ids) for ids in trade_ids.values()), "the trades of a market in the order of their ids")
    for kind, fields in MESSAGE_FIELDS.items():
        check(len(lines[kind]) > 0, f"no lines in {kind}")
        for line in lines[kind]:
            keys = set(line) - {"d"} if kind == "balances" else set(line)
            if keys != fields:
                check(False, f"fields of a line in {kind}: {sorted(line)}")
                break
    check(all(D(o["fs"]) > 0 for o in lines["orders"]), "an order in the output that was not filled")
    ids = [b["i"] for b in lines["balances"]]
    check(len(set(ids)) == len(ids) and min(ids) > 0, "balance ids are not all different")
    trade_detail = [b["d"] for b in lines["balances"] if b["b"] in ("trade", "fee")]
    check(trade_detail and all(set(d) == {"mi", "m", "o"} for d in trade_detail), "detail of a trade")
    # the business id: of asset.update, the caller's id; of a trade or its fee, the trade id
    # the lines of a user and an asset add up, in the order of their ids,
    # from 0: each bl is the one before plus its c (bl is the total)
    chains = {}
    for b in sorted(lines["balances"], key=lambda b: b["i"]):
        key = (b["u"], b["ai"])
        before = chains.get(key, D(0))
        if before + D(b["c"]) != D(b["bl"]):
            check(False, f"the lines of user {b['u']}, {b['a']} do not add up at {b['i']}: {before} + {b['c']} != {b['bl']}")
            break
        chains[key] = D(b["bl"])
    # a line of a trade or its fee: bi is a trade of its market, its user and order on one side
    trades = {t["i"]: t for t in lines["trades"]}
    for b in lines["balances"]:
        if b["b"] not in ("trade", "fee"):
            continue
        t = trades.get(b["bi"])
        sides = t and ((t["au"], t["ao"]), (t["bu"], t["bo"]))
        if t is None or t["mi"] != b["d"]["mi"] or (b["u"], b["d"]["o"]) not in sides:
            check(False, f"bi of a line of a trade is not its trade: {b}, {t}")
            break
    first = [b for b in lines["balances"] if b["u"] == 1 and b["b"] == "deposit" and b.get("bi") == 1]
    check(len(first) == 1 and first[0].get("d") == {"tx": "a"}, f"the deposit of user 1, business id 1: {first}")
    check(any(b["u"] == 60 and b.get("bi") == 6000 for b in lines["balances"]), "the deposit of user 60, business id 6000")


def test_balance_notify(binary):
    """the balances that changed, on the notify port: frozen and unfrozen too,
    each once in an interval, and none that did not"""
    work = tempfile.mkdtemp(prefix="me_test_")
    eng = Engine(binary, work)
    eng.cfg["balance_notify_interval_ms"] = 100
    eng.save()
    eng.start()
    c, n = Client("127.0.0.1", PORT), Client("127.0.0.1", NOTIFY_PORT)
    load_ids(c)
    btc, usdt, market = A["BTC"], A["USDT"], M["BTCUSDT"]

    def told(seconds=0.35):
        out, end = [], time.time() + seconds
        while time.time() < end:
            p = n.push(end - time.time())
            if p and p[0] == CMD_ASSET_NOTIFY:
                out += p[1]
        return sorted(out)

    def expect(what, *changes):
        got = told()
        check(got == sorted(map(list, changes)), f"told after {what}: {got}")
    told()
    c.call(CMD_ASSET_UPDATE, 1, usdt, "deposit", 1, "100000")
    c.call(CMD_ASSET_UPDATE, 2, btc, "deposit", 1, "10")
    expect("two deposits", (1, usdt), (2, btc))
    expect("nothing")
    order = c.call(CMD_ORDER_PUT_LIMIT, 1, market, BID, "1", "20000")
    expect("an order: frozen", (1, usdt))
    c.call(CMD_ORDER_PUT_LIMIT, 2, market, ASK, "0.5", "20000")
    expect("a trade", (1, usdt), (1, btc), (2, usdt), (2, btc))
    c.call(CMD_ORDER_CANCEL, 1, market, order["id"])
    expect("a cancel: unfrozen", (1, usdt))
    try:
        c.call(CMD_ORDER_PUT_LIMIT, 3, market, BID, "1", "20000")
    except RpcError:
        pass
    expect("an order refused")
    # many changes of few balances between two pushes: each once in a push
    for i in range(300):
        c.call(CMD_ASSET_UPDATE, 5, usdt, "deposit", 10 + i, "1")
    got = told()
    check(got and all(g == [5, usdt] for g in got) and len(got) < 100, f"300 deposits: told {len(got)} times")
    # a balance that is gone, all of it
    c.call(CMD_ASSET_UPDATE, 5, usdt, "withdraw", 1, "-300")
    expect("a balance that is empty now", (5, usdt))
    # many users: every one of them is told, once
    got = []
    for user in range(1000, 3500):
        c.call(CMD_ASSET_UPDATE, user, usdt, "deposit", 1, "1")
        if user % 100 == 0:
            got += told(0.01)           # it sends the heartbeats too
    got += told()
    check(sorted(got) == [[user, usdt] for user in range(1000, 3500)], f"{len(got)} balances told, not 2500")
    for x in (c, n):
        x.close()
    eng.stop()
    shutil.rmtree(work)


def test_bad_writer_group(binary):
    """a writer group name past 11 characters: the engine refuses to start"""
    work = tempfile.mkdtemp(prefix="me_test_bad_")
    eng = Engine(binary, work)
    eng.markets[0]["writer"] = "twelve_chars"
    eng.save()
    r = subprocess.run([binary, os.path.join(work, "config.json")], stderr=subprocess.PIPE, text=True, timeout=30)
    check(r.returncode != 0 and "writer \"twelve_chars\" is empty or longer than 11" in r.stderr,
          f"a long writer group: exit {r.returncode}, {r.stderr.strip()}")
    shutil.rmtree(work)


def test_bad_depth_steps(binary):
    """steps to merge the depth by that are wrong: the engine refuses to start"""
    work = tempfile.mkdtemp(prefix="me_test_bad_")
    eng = Engine(binary, work)
    for steps, why in (("0.1", "an array of 7 strings"), ([str(i) for i in range(1, 9)], "an array of 7 strings"),
                       ([1], "item 0 is not a string"), (["0.001"], "at most 2 decimals"), (["x"], "is not a number"),
                       (["0.01"], "not above"), (["1", "1"], "not above"), (["10", "1"], "not above"), (["-1"], "not above")):
        eng.markets[0]["depth_steps"] = steps
        eng.save()
        r = subprocess.run([binary, os.path.join(work, "config.json")], stderr=subprocess.PIPE, text=True, timeout=30)
        check(r.returncode != 0 and "BTCUSDT: depth_steps" in r.stderr and why in r.stderr,
              f"depth_steps {steps}: exit {r.returncode}, {r.stderr.strip()}")
    shutil.rmtree(work)


def test_kafka_queue_limit(binary):
    """a limit of the queue of librdkafka in kafka.config: the engine sets
    them, and refuses to start"""
    work = tempfile.mkdtemp(prefix="me_test_bad_")
    eng = Engine(binary, work)
    eng.cfg["kafka"]["config"]["queue.buffering.max.messages"] = "1000"
    eng.save()
    r = subprocess.run([binary, os.path.join(work, "config.json")], stderr=subprocess.PIPE, text=True, timeout=30)
    check(r.returncode != 0 and "kafka.config.queue.buffering.max.messages: set by the engine" in r.stderr,
          f"a limit of the queue of Kafka: exit {r.returncode}, {r.stderr.strip()}")
    shutil.rmtree(work)


def main():
    binary = os.path.abspath(sys.argv[1])
    work = tempfile.mkdtemp(prefix="me_test_")
    test_bad_writer_group(binary)
    test_bad_depth_steps(binary)
    test_balance_notify(binary)
    test_kafka_queue_limit(binary)
    eng = Engine(binary, work)
    next(m for m in eng.markets if m["name"] == "ETHUSDT")["depth_steps"] = ["0.05", "2", "50"]
    del next(m for m in eng.markets if m["name"] == "ETHBTC")["depth_steps"]
    eng.save()
    eng.start()
    c = Client("127.0.0.1", PORT)
    n = Client("127.0.0.1", NOTIFY_PORT)
    test_basic(c, n, eng)
    test_finished(c)
    n.close()

    users = list(range(100, 110))
    test_random(c, users, 3000)
    check_pending_all(c, users)
    t = totals(c, [1, 2, 3, 20, 21, 22, 40, 41, 60, 61] + users)   # 20 to 22: test_market; 40, 41: test_max; 60, 61: test_finished
    want = {"BTC": D(100) * len(users) + D(10) + D(200000) + D(1),
            "USDT": D(1000000) * len(users) + D(105000) + D(100000) + D(20000000000) + D(2000),
            "SHIB": D(100000000000) * len(users)}
    for a in want:
        check(t[a] == want[a], f"total of {a}: {t[a]}, {want[a]} expected")
    all_users = [0, 1, 2, 3, 20, 21, 22, 40, 41] + users
    markets = ["BTCUSDT", "ETHUSDT", "SHIBUSDT"]
    before = state(c, all_users, ["BTC", "USDT", "SHIB"], markets)
    c.close()

    # 1. stopped in order, started again, with other writers: the state does
    # not depend on which thread did what
    eng.stop()
    eng.writers({"ETHUSDT": "eth", "SHIBUSDT": "shib", "BTCUSDT": "shib"}, 3)
    eng.start()
    c = Client("127.0.0.1", PORT)
    check(state(c, all_users, ["BTC", "USDT", "SHIB"], markets) == before, "state after SIGTERM and start")
    check_pending_all(c, all_users)
    check(c.call(CMD_ORDER_PENDING_DETAIL, M["BTCUSDT"], FINISHED["cancelled"]) is None,
          "the finished orders are not kept through a restart")

    # 2. a snapshot, more orders, killed: what was written comes back
    expected = totals(c, list(range(1, 1000)))      # every user of the tests is below 1000
    print(eng.cli("snapshot").strip())
    test_random(c, list(range(200, 205)), 1000)
    time.sleep(0.5)       # the binlog of all of it is written (flush every 20 ms)
    all_users += list(range(200, 205))
    before = state(c, all_users, ["BTC", "USDT", "SHIB"], markets)
    c.close()
    eng.wait_output()
    eng.stop(signal.SIGKILL)
    eng.start()
    c = Client("127.0.0.1", PORT)
    check(state(c, all_users, ["BTC", "USDT", "SHIB"], markets) == before, "state after SIGKILL and start")
    check_pending_all(c, all_users)
    check_snapshot_split(work)
    check_summary(work, expected)
    print(eng.cli("status").strip())
    c.close()

    # 3. killed in a write: a record cut short at the end of the last file
    # is cut off, and the state comes back
    eng.wait_output()
    eng.stop(signal.SIGKILL)
    binlog = os.path.join(work, "data", "binlog")
    last = os.path.join(binlog, sorted(os.listdir(binlog))[-1])
    size = os.path.getsize(last)
    with open(last, "ab") as f:
        f.write(b"\x40\x00\x00\x00torn")
    eng.start()
    c = Client("127.0.0.1", PORT)
    check(state(c, all_users, ["BTC", "USDT", "SHIB"], markets) == before, "state after a torn record")
    check(os.path.getsize(last) == size, f"the torn record is cut off: {os.path.getsize(last)}, {size} expected")
    c.close()
    eng.stop()

    check_messages(eng)
    print(f"{failures} failures" if failures else "matchengine tests ok", f"({work})")
    if not failures:
            shutil.rmtree(work)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
