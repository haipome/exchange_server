"""Test of accessws: the matching engine, Kafka, Redis, the K-line writer and
reader, accesshttp and accessws, all of them real.

    python3 ws_test.py <matchengine> <klinewriter> <klinereader> <accesshttp> <accessws> <me_bench>

Clients come and go under load, build the depth from the updates, and gather
the trades and the tickers. In the end each has to have what the engine, Kafka
and the K-line reader have. Needs a Kafka (as me_test.py), redis-server, and
the Python packages websockets, redis and confluent_kafka.
"""
import json
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from decimal import Decimal as D

from websockets.exceptions import ConnectionClosed
from websockets.sync.client import connect

import me_test as T
import ah_test as H
import kline_test as K
from history_test import Program, make_topics, wait_for
from me_client import ASK, BID

WS_PORT = 17581
LEVELS = (5, 10, 20)    # depth_levels: fewer than the shipped, so that levels go in and out
ERR_ARGUMENT, ERR_NO_METHOD, ERR_TOO_MANY = 1, 4, 9
check = T.check


class Client(threading.Thread):
    """a client: what it has got, by topic"""
    def __init__(self, compress=True):
        super().__init__(daemon=True)
        self.ws = connect(f"ws://127.0.0.1:{WS_PORT}/", compression="deflate" if compress else None, max_size=None)
        self.id, self.replies, self.wrong = 0, {}, []
        self.depth, self.fulls, self.updates = {}, {}, 0    # (market, levels, step) -> [version, asks, bids]
        self.trades, self.tickers = {}, {}
        self.closed = None
        self.start()

    def run(self):
        try:
            for text in self.ws:
                self.on_message(json.loads(text))
        except ConnectionClosed as e:
            self.closed = e
        self.closed = self.closed or True

    def on_message(self, m):
        if "method" not in m:
            self.replies[m["id"]] = m
        elif m["method"] == "depth.update":
            self.on_depth(*m["params"])
        elif m["method"] == "trades.update":
            self.trades.setdefault(m["params"][0], []).extend(m["params"][1])
        else:
            self.tickers.update({t["market_id"]: t for t in m["params"][0]})

    def on_depth(self, market, levels, step, d):
        key = (market, levels, step)
        if d["full"]:
            self.fulls[key] = self.fulls.get(key, 0) + 1
            self.depth[key] = [d["version"], dict(map(tuple, d["asks"])), dict(map(tuple, d["bids"]))]
            return
        self.updates += 1
        if key not in self.depth or self.depth[key][0] != d["prev_version"]:
            self.wrong.append(f"{key}: an update of {d['prev_version']}, not of {self.depth.get(key, [None])[0]}")
            return
        self.depth[key][0] = d["version"]
        for side, levels in ((1, d["asks"]), (2, d["bids"])):
            for price, amount in levels:
                if amount == "0":
                    if self.depth[key][side].pop(price, None) is None:
                        self.wrong.append(f"{key}: {price} is gone, and was not there")
                else:
                    self.depth[key][side][price] = amount

    def book(self, key):
        """as order.depth has it"""
        _, asks, bids = self.depth[key]
        return {"asks": sorted(map(list, asks.items()), key=lambda l: D(l[0])),
                "bids": sorted(map(list, bids.items()), key=lambda l: -D(l[0]))}

    def call(self, method, *params):
        self.id += 1
        self.ws.send(json.dumps({"id": self.id, "method": method, "params": params}))
        reply = wait_for(f"the reply of {method}", lambda: self.replies.get(self.id), 10)
        return reply["error"]["code"] if reply["error"] else reply["result"]

    def subscribe(self, method, *params):
        check(self.call(method + ".subscribe", *params) == "success", f"{method} {params}")


def same_depth(h, client, key):
    """what a client has made of the updates, against the engine, once nothing changes"""
    market, levels, step = key

    def same():
        real = h.call("order.depth", market, levels, step)[1]
        return key in client.depth and client.book(key) == {"asks": real["asks"], "bids": real["bids"]}
    wait_for(f"the depth {key} of the engine", same, 5)


def bench(binary, seconds):
    return subprocess.Popen([binary, "-p", str(T.PORT), "-c", "2", "-s", str(seconds), "-x", "20", "-m", "2", "-u", "300", "-r", "4000",
                             "-d", "200"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def test_requests(h, btc, eth, steps):
    c = Client()
    check(c.call("server.ping") == "pong", "ping")
    for method, *params in (("depth.subscribe", btc, 10, "7"), ("depth.subscribe", btc, 10), ("depth.subscribe", 9999, 10, "0"),
                            ("depth.subscribe", str(btc), 10, "0"), ("depth.subscribe", btc, 15, "0"), ("depth.subscribe", btc, "10", "0"), ("trades.subscribe",), ("trades.subscribe", 9999),
                            ("ticker.subscribe", 9999), ("depth.unsubscribe", btc, 10, "7")):
        check(c.call(method, *params) == ERR_ARGUMENT, f"not refused: {method} {params}")
    check(c.call("nothing.subscribe", 1) == ERR_NO_METHOD, "a method that is not there")
    check(c.call("depth.unsubscribe", btc, 10, "0") == "success", "off a topic it is not on")
    c.ws.send('{"method": "server.ping", "params": []}')
    wait_for("a reply with no id", lambda: c.replies.get(None))
    # 5 topics at most in this test
    for i, step in enumerate(steps[:5]):
        c.subscribe("depth", btc, 10, step)
    check(len(steps) >= 5 and c.call("trades.subscribe", btc) == ERR_TOO_MANY, "more topics than one may have")
    check(c.call("depth.unsubscribe", btc, 10, steps[0]) == "success" and c.call("trades.subscribe", btc) == "success", "one for another")
    # several markets by one request: all of them, or none
    c = Client()
    for method in ("trades", "ticker"):
        check(c.call(f"{method}.subscribe", btc, eth, 9999) == ERR_ARGUMENT, f"{method}: a market of three that is not there")
        c.subscribe(method, btc, eth)
        c.subscribe(method, btc, eth)                   # again: it is on them already
        check(c.call(f"{method}.unsubscribe", btc) == "success", "off one of two")
    # it is on two topics now, and may be on 5
    check(c.call("trades.subscribe", *range(2, 7)) == ERR_TOO_MANY, "too many by one request")
    c.subscribe("trades", 2, 3, 4, 5)
    check(c.call("server.ping") == "pong", "ping")
    c.ws.close()
    for bad, code in (("{", 1007), (b"{}", 1003), ("[" * 5000, 1009)):
        c = Client()
        c.ws.send(bad)
        wait_for("the close", lambda: c.closed, 5)
        check(c.closed is not True and c.closed.rcvd.code == code, f"closed with {c.closed}, not {code}")


def test_load(h, eng, bench_bin, btc, eth, steps, rnd):
    """clients come and go while orders are placed and cancelled"""
    clients, leavers = [], []
    first = Client()
    first.subscribe("trades", btc)
    first.subscribe("ticker")
    wait_for("the consumer of the trades", lambda: trades_flow(h, first, btc), 20)
    load = bench(bench_bin, 8)
    for n in range(24):
        c = Client(compress=n % 3 != 0)
        for key in rnd.sample([(btc, n, s) for n in LEVELS for s in steps] + [(eth, 5, "0"), (eth, 20, "0"), (eth, 10, "1")], 3):
            c.subscribe("depth", *key)
        clients.append(c)
        gone = Client()
        gone.subscribe("depth", btc, rnd.choice(LEVELS), rnd.choice(steps))
        if n % 2:
            gone.call("depth.unsubscribe", btc, 10, "0")
        leavers.append(gone)
        if n >= 4:
            leavers.pop(0).ws.close()
        time.sleep(0.2)
    # bars from a query, and the trades after its last_id
    bars = h.call("kline.query", btc, "1M", 0, 1)[1]
    load.wait(60)
    eng.wait_output()
    time.sleep(1)
    updates = sum(c.updates for c in clients)
    # the topics of all numbers of levels are from one query: what they have in common is the same
    c = Client()
    for levels in LEVELS:
        c.subscribe("depth", btc, levels, "0.1")
        wait_for("the depth", lambda: (btc, levels, "0.1") in c.depth)
        check(len(c.depth[(btc, levels, "0.1")][1]) == levels, f"{len(c.depth[(btc, levels, '0.1')][1])} asks, not {levels}")
    c.ws.close()
    for c in clients:
        for key in c.depth:
            same_depth(h, c, key)
        check(not c.wrong, f"{len(c.wrong)} updates do not follow: {c.wrong[:2]}")
        check(len(c.depth) == 3, f"depths: {c.fulls}")
    check(updates > 1000, f"only {updates} updates")

    # every trade, once, in order
    want = [m for _, m in eng.messages()["trades"] if m["mi"] == btc and m["i"] >= first.trades[btc][0]["id"]]
    want.sort(key=lambda m: m["i"])
    got = [(t["id"], t["time"], t["side"], t["price"], t["amount"]) for t in first.trades[btc]]
    check(got == [(m["i"], m["t"], m["ts"], m["p"], m["q"]) for m in want], f"{len(got)} trades, {len(want)} in Kafka")
    check(len(got) > 500, f"only {len(got)} trades")
    bar = K.numbers(bars["bars"][-1])
    for t in first.trades[btc]:
        if t["id"] > bars["last_id"]:
            price, amount = D(t["price"]), D(t["amount"])
            K.add_bar(bar_tail := bar[1:], [price, price, price, price, amount, 0, 1])
            bar[1:] = bar_tail
    real = K.numbers(h.call("kline.query", btc, "1M", 0, 1)[1]["bars"][-1])
    check(bar[:6] + bar[7:] == real[:6] + real[7:], f"the bar of a client {bar}, not {real}")
    wait_for("the tickers", lambda: first.tickers == {t["market_id"]: t for t in h.call("kline.tickers")[1]}, 5)
    # some markets by one request: those, and no other
    some = Client()
    some.subscribe("ticker", btc, eth)
    wait_for("two tickers", lambda: len(some.tickers) == 2, 5)
    check(some.tickers == {m: first.tickers[m] for m in (btc, eth)}, f"the tickers of two markets: {some.tickers}")
    some.ws.close()
    print(f"{updates} updates of the depth, {len(got)} trades")
    for c in clients[4:] + leavers:
        c.ws.close()
    return first, clients[:4]


def trades_flow(h, client, market):
    """a trade that a client sees: the consumer is there a few seconds after the start"""
    h.call("order.put_limit", 1, market, ASK, "0.001", "20000")
    h.call("order.put_limit", 2, market, BID, "0.001", "20000")
    time.sleep(0.3)
    return client.trades.get(market)


def test_forget(h, btc):
    """nobody on a topic: it is forgotten; and who comes again has a new full one, and what is new"""
    key = (btc, 10, "10")
    c = Client()
    c.subscribe("depth", *key)
    wait_for("the depth", lambda: key in c.depth)
    c.call("depth.unsubscribe", *key)
    time.sleep(0.5)
    before = c.depth[key][0]
    h.call("order.put_limit", 1, btc, ASK, "0.5", "20777")
    time.sleep(0.5)
    check(c.depth[key][0] == before and c.updates == 0, "an update after the end of the subscription")
    c.subscribe("depth", *key)
    wait_for("the depth again", lambda: c.fulls[key] == 2)
    same_depth(h, c, key)
    # on it already: a subscribe has the whole of it again
    c.subscribe("depth", *key)
    wait_for("the whole depth", lambda: c.fulls[key] == 3)
    c.ws.close()


def test_restart(h, eng, clients, bench_bin):
    """the engine killed and started again: the clients notice nothing but a pause"""
    eng.wait_output()
    eng.proc.kill()
    eng.proc.wait()
    time.sleep(0.5)
    eng.start()
    H.wait_engine()
    bench(bench_bin, 2).wait(30)
    time.sleep(1)
    for c in clients:
        for key in c.depth:
            same_depth(h, c, key)
        check(not c.wrong and not c.closed, f"after the restart of the engine: {c.wrong[:2]}, {c.closed}")


def test_slow(ws, bench_bin, btc, steps, others):
    """a client that does not read is closed, the others go on"""
    slow = socket.create_connection(("127.0.0.1", WS_PORT))
    slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    slow.sendall(b"GET / HTTP/1.1\r\nHost: a\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                 b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")
    for step in steps[:4]:
        text = json.dumps({"id": 1, "method": "depth.subscribe", "params": [btc, 20, step]}).encode()
        slow.sendall(bytes([0x81, 0x80 | len(text), 0, 0, 0, 0]) + text)
    before = [c.updates for c in others]
    bench(bench_bin, 5).wait(30)
    # the log, not the socket: what the kernels have between them comes first, and can take long
    name = "127.0.0.1:%d: no send buf" % slow.getsockname()[1]
    wait_for("the end of a client that does not read", lambda: name in ws.log_text(), 5)
    slow.close()
    check(all(c.updates > b for c, b in zip(others, before)) and not any(c.closed for c in others), "the others")


def main():
    engine_bin, kw_bin, kr_bin, http_bin, ws_bin, bench_bin = (os.path.abspath(p) for p in sys.argv[1:7])
    work = tempfile.mkdtemp(prefix="ws_test_")
    rnd = random.Random()
    eng = T.Engine(engine_bin, work)
    eng.markets[0]["depth_steps"] = steps = ["0.1", "0.5", "1", "10", "100"]
    steps = ["0"] + steps
    eng.cfg["depth_max_orders"] = 1000
    eng.cfg["binlog_file_size"] = 1 << 26
    eng.save()
    A = {a["name"]: a["id"] for a in json.load(open(os.path.join(work, "assets.json")))}
    M = {m["name"]: m["id"] for m in eng.markets}

    def kw_cfg(cfg):
        cfg["kafka"].update(brokers=T.KAFKA, group=f"ws_test.{os.getpid()}", topic=eng.topics["trades"])
        cfg["redis"]["port"] = K.REDIS_PORT
        cfg["flush_interval"] = 0.2

    def kr_cfg(cfg):
        cfg["redis"]["port"] = K.REDIS_PORT
        cfg["svr"]["bind"] = f"tcp@127.0.0.1:{K.READER_PORT}"

    def ws_cfg(cfg):
        cfg["svr"].update(bind=f"tcp@127.0.0.1:{WS_PORT}", buf_limit=8, write_mem=8192)
        cfg["matchengine"].update(addr=f"tcp@127.0.0.1:{T.PORT}", reconnect_timeout=0.2)
        cfg["depth_notify"].update(addr=f"tcp@127.0.0.1:{T.NOTIFY_PORT}", reconnect_timeout=0.2)
        cfg["klinereader"]["addr"] = f"tcp@127.0.0.1:{K.READER_PORT}"
        cfg["kafka"].update(brokers=T.KAFKA, topic=eng.topics["trades"])
        cfg["depth_levels"], cfg["ticker_interval"], cfg["max_subscriptions"] = list(LEVELS), 0.3, 5
    kw, kr, ws = Program(kw_bin, work, kw_cfg), Program(kr_bin, work, kr_cfg), Program(ws_bin, work, ws_cfg)
    server = access = None
    try:
        make_topics(eng.topics.values())
        server = K.Redis(work)
        for program in (kw, kr, ws):        # before the engine: accessws waits for it
            program.start()
        time.sleep(0.5)
        eng.start()
        access = H.Access(http_bin, work, kline_port=K.READER_PORT)
        H.M.update(M)
        H.wait_engine()
        h = H.Http()
        btc, eth = M["BTCUSDT"], M["ETHUSDT"]
        for user in (1, 2):
            h.call("asset.update", user, A["BTC"], "deposit", 1, "100")
            h.call("asset.update", user, A["USDT"], "deposit", 1, "10000000")

        def listening():
            try:
                socket.create_connection(("127.0.0.1", WS_PORT), timeout=1).close()
                return True
            except OSError:
                return False
        wait_for("accessws", listening)
        test_requests(h, btc, eth, steps)
        first, clients = test_load(h, eng, bench_bin, btc, eth, steps, rnd)
        test_forget(h, btc)
        test_restart(h, eng, clients, bench_bin)
        test_slow(ws, bench_bin, btc, steps, clients)
        check(not first.closed, "the client of the trades is closed")
        for program in (ws, kr, kw, access, eng):
            program.stop()
    finally:
        # an exception of the test leaves no process behind
        for program in (eng, kw, kr, ws, access, server):
            if program and program.proc and program.proc.poll() is None:
                program.proc.kill()
                program.proc.wait()
    eng.drop_topics()
    print(f"{T.failures} failures ({work})" if T.failures else "ws tests ok")
    if not T.failures:
        shutil.rmtree(work)
    sys.exit(1 if T.failures else 0)


if __name__ == "__main__":
    main()
