"""Test of accessws: the matching engine, Kafka, Redis, the K-line writer and
reader, accesshttp and accessws, all of them real.

    python3 ws_test.py <matchengine> <klinewriter> <klinereader> <accesshttp> <accessws> <me_bench>

Clients come and go under load, build the depth from the updates, and gather
the trades and the tickers, and those of a user its balances, orders and
trades. In the end each has to have what the engine, Kafka and the K-line reader
have. The web site that checks tokens is made up here. Needs a Kafka (as me_test.py), redis-server, and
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
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from websockets.exceptions import ConnectionClosed
from websockets.sync.client import connect

import me_test as T
import ah_test as H
import kline_test as K
from history_test import Program, wait_for
from me_client import ASK, BID

WS_PORT, SITE_PORT = 17581, 17582
LEVELS = (5, 10, 20)    # depth_levels: fewer than the shipped, so that levels go in and out
ERR_ARGUMENT, ERR_UNAVAILABLE, ERR_NO_METHOD, ERR_TIMEOUT = 1, 3, 4, 5
ERR_AUTH_REQUIRED, ERR_AUTH_FAILED, ERR_BUSY, ERR_TOO_MANY = 6, 7, 8, 9
AUTH_TIMEOUT = 1
FULL_INTERVAL = 2       # depth_full_interval
check = T.check


class Site(BaseHTTPRequestHandler):
    """the web site: the token "user 7" is of user 7"""
    protocol_version = "HTTP/1.1"
    asked = []

    def do_GET(self):
        token = self.headers["Authorization"]
        self.asked.append((self.path, token))
        body = {"code": 1, "message": "no such token", "data": {}}
        if token.startswith("user "):
            body = {"code": 0, "message": "", "data": {"user_id": int(token[5:])}}
        if token.startswith("slow"):
            time.sleep(AUTH_TIMEOUT + 1)
        text = b"<html>" if token == "junk" else json.dumps(body).encode()
        try:
            self.send_response(500 if token == "junk" else 200)
            self.send_header("Content-Length", str(len(text)))
            self.end_headers()
            self.wfile.write(text)
        except OSError:
            pass            # it did not wait

    def log_message(self, *args):
        pass


class Client(threading.Thread):
    """a client: what it has got, by topic"""
    def __init__(self, compress=True):
        super().__init__(daemon=True)
        self.ws = connect(f"ws://127.0.0.1:{WS_PORT}/", compression="deflate" if compress else None, max_size=None)
        self.id, self.replies, self.wrong = 0, {}, []
        self.depth, self.fulls, self.updates = {}, {}, 0    # (market, levels, step) -> [version, asks, bids]
        self.trades, self.tickers = {}, {}
        self.balances, self.orders, self.own_trades = {}, [], []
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
        elif m["method"] == "depth.notify":
            self.on_depth(*m["params"])
        elif m["method"] == "trade.notify":
            self.trades.setdefault(m["params"][0], []).extend(m["params"][1])
        elif m["method"] == "asset.notify":
            self.balances.update({b["asset"]: b for b in m["params"]})
        elif m["method"] == "order.notify":
            self.orders += m["params"]
        elif m["method"] == "trade.notify_user":
            self.own_trades += m["params"]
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
        """as depth.query has it"""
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


class UserClient(Client):
    """a client of a user, on all it can have"""
    def __init__(self, user):
        super().__init__()
        self.user = user
        check(self.call("server.auth", f"user {user}") == "success", f"auth of user {user}")
        for method in ("asset.subscribe", "order.subscribe", "trade.subscribe_user"):
            check(self.call(method) == "success", method)


def same_user(h, messages, client, since):
    """what a client of a user has got, against the engine and what is in Kafka. since: the events that came before it was there"""
    user = client.user

    def same():
        real = h.call("asset.query", user)[1]
        return all(client.balances.get(name) == {"asset_id": b["id"], "asset": name, "available": b["available"],
                                                 "frozen": b["frozen"]} for name, b in real.items() if name in ("BTC", "USDT"))
    wait_for(f"the balances of user {user}", same, 5)
    want = [m for _, m in messages["orders"] if m["u"] == user][since["orders"].get(user, 0):]
    got = [(o["id"], o["market_id"], o["type"], o["side"], o["ctime"], o["mtime"], o["price"], o["amount"], o["filled_stock"],
            o["filled_money"], o["money_fee"], o["stock_fee"], o["source"]) for o in client.orders]
    check(sorted(got) == sorted((m["i"], m["mi"], m["tp"], m["s"], m["ct"], m["mt"], m["p"], m["q"], m["fs"], m["fm"], m["mf"],
                                 m["sf"], m["src"]) for m in want), f"user {user}: {len(got)} orders, {len(want)} in Kafka")
    lefts = {m["i"]: D(m["l"]) for m in want}
    check(all(o["finish"] == (1 if lefts[o["id"]] == 0 else 2) for o in client.orders if o["type"] == 1), "how the orders ended")
    want = []
    for m in [m for _, m in messages["trades"] if user in (m["au"], m["bu"])]:
        for side, own in ((ASK, "a"), (BID, "b")):
            if m[own + "u"] == user:
                want.append((m["i"], m["t"], m["mi"], side, 2 if m["ts"] == side else 1, m[own + "o"], m["p"], m["q"], m["mn"],
                             m[own + "f"], m[own + "fi"]))
    want = sorted(want)[since["trades"].get(user, 0):]
    got = sorted((t["id"], t["time"], t["market_id"], t["side"], t["role"], t["order_id"], t["price"], t["amount"], t["money"],
                  t["fee"], t["fee_asset_id"]) for t in client.own_trades)
    check(got == want, f"user {user}: {len(got)} trades, {len(want)} in Kafka")
    return len(client.orders), len(got)


def count_events(eng):
    """how many events each user has"""
    out, messages = {"orders": {}, "trades": {}}, eng.messages()
    for _, m in messages["orders"]:
        out["orders"][m["u"]] = out["orders"].get(m["u"], 0) + 1
    for _, m in messages["trades"]:
        for user in (m["au"], m["bu"]):
            out["trades"][user] = out["trades"].get(user, 0) + 1
    return out


def test_auth(h, A):
    c = Client()
    for on, off in (("asset.subscribe", "asset.unsubscribe"), ("order.subscribe", "order.unsubscribe"),
                    ("trade.subscribe_user", "trade.unsubscribe_user")):
        check(c.call(on) == ERR_AUTH_REQUIRED, f"{on} of nobody")
        check(c.call(off) == "success", off)
    for token, code in (("wrong", ERR_AUTH_FAILED), ("junk", ERR_UNAVAILABLE), ("user 0", ERR_UNAVAILABLE),
                        ("user 99999999999", ERR_UNAVAILABLE), ("a\r\nX: b", ERR_ARGUMENT), ("", ERR_ARGUMENT), (5, ERR_ARGUMENT)):
        check(c.call("server.auth", token) == code, f"the token {token!r}")
    check(c.call("order.subscribe") == ERR_AUTH_REQUIRED, "after tokens that are not good")
    check(Site.asked[0] == ("/auth?a=1", "wrong"), f"the site was asked {Site.asked[0]}")
    # a site that does not answer: others go on, and one at a time for a connection
    c.ws.send(json.dumps({"id": 901, "method": "server.auth", "params": ["slow"]}))
    check(c.call("server.auth", "user 1") == ERR_BUSY, "two at a time")
    check(c.call("server.ping") == "pong", "a ping meanwhile")
    wait_for("the timeout", lambda: c.replies.get(901), 4)
    check(c.replies[901]["error"]["code"] == ERR_TIMEOUT, f"a slow site: {c.replies[901]}")
    # gone before the answer
    gone = Client()
    gone.ws.send(json.dumps({"id": 1, "method": "server.auth", "params": ["slow"]}))
    gone.ws.close()

    # a deposit comes to the user, and to all of its connections, and to no other
    one, two, other = UserClient(7001), UserClient(7001), UserClient(7002)
    h.call("asset.update", 7001, A["USDT"], "deposit", 1, "5.5")
    want = {"USDT": {"asset_id": A["USDT"], "asset": "USDT", "available": "5.50000000", "frozen": "0.00000000"}}
    wait_for("the deposit", lambda: one.balances == want and two.balances == want, 3)
    check(one.balances == want and two.balances == want, f"the deposit: {one.balances}, {two.balances}")
    # the connection is another user's now: nothing of the first comes any more
    check(one.call("server.auth", "user 7002") == "success", "another user")
    h.call("asset.update", 7001, A["USDT"], "deposit", 2, "1")
    one.subscribe("asset")
    two.call("asset.unsubscribe")
    h.call("asset.update", 7002, A["USDT"], "deposit", 1, "2")
    wait_for("the deposit of the other", lambda: other.balances and one.balances["USDT"]["available"] == "2.00000000", 3)
    h.call("asset.update", 7001, A["USDT"], "deposit", 3, "1")
    time.sleep(0.6)
    check(one.balances["USDT"]["available"] == other.balances["USDT"]["available"] == "2.00000000", "what is another user's")
    check(two.balances["USDT"]["available"] in ("5.50000000", "6.50000000"), f"after the end: {two.balances}")
    for client in (c, one, two, other):
        client.ws.close()


def same_depth(h, client, key):
    """what a client has made of the updates, against the engine, once nothing changes"""
    market, levels, step = key

    def same():
        real = h.call("depth.query", market, levels, step)[1]
        return key in client.depth and client.book(key) == {"asks": real["asks"], "bids": real["bids"]}
    wait_for(f"the depth {key} of the engine", same, 5)


def bench(binary, seconds):
    return subprocess.Popen([binary, "-p", str(T.PORT), "-c", "2", "-s", str(seconds), "-x", "20", "-m", "2", "-u", "300", "-r", "4000",
                             "-d", "200"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def test_requests(h, btc, eth, steps):
    c = Client()
    check(c.call("server.ping") == "pong", "ping")
    check(abs(c.call("server.time") - time.time()) < 0.5, "the time")
    for method, *params in (("depth.subscribe", btc, 10, "7"), ("depth.subscribe", btc, 10), ("depth.subscribe", 9999, 10, "0"),
                            ("depth.subscribe", str(btc), 10, "0"), ("depth.subscribe", btc, 15, "0"), ("depth.subscribe", btc, "10", "0"), ("trade.subscribe",), ("trade.subscribe", 9999),
                            ("ticker.subscribe", 9999), ("depth.unsubscribe", btc, 10, "7")):
        check(c.call(method, *params) == ERR_ARGUMENT, f"not refused: {method} {params}")
    check(c.call("nothing.subscribe", 1) == ERR_NO_METHOD, "a method that is not there")
    check(c.call("depth.unsubscribe", btc, 10, "0") == "success", "off a topic it is not on")
    c.ws.send('{"method": "server.ping", "params": []}')
    wait_for("a reply with no id", lambda: c.replies.get(None))
    check(c.call("trade.subscribe", *[btc] * 5) == "success", "a market five times is one topic")
    check(c.call("trade.subscribe", *[btc] * 6) == ERR_TOO_MANY, "more names than one may have topics")
    c.call("trade.unsubscribe", btc)
    # 5 topics at most in this test
    for i, step in enumerate(steps[:5]):
        c.subscribe("depth", btc, 10, step)
    check(len(steps) >= 5 and c.call("trade.subscribe", btc) == ERR_TOO_MANY, "more topics than one may have")
    check(c.call("depth.unsubscribe", btc, 10, steps[0]) == "success" and c.call("trade.subscribe", btc) == "success", "one for another")
    # several markets by one request: all of them, or none
    c = Client()
    for method in ("trade", "ticker"):
        check(c.call(f"{method}.subscribe", btc, eth, 9999) == ERR_ARGUMENT, f"{method}: a market of three that is not there")
        c.subscribe(method, btc, eth)
        c.subscribe(method, btc, eth)                   # again: it is on them already
        check(c.call(f"{method}.unsubscribe", btc) == "success", "off one of two")
    # it is on two topics now, and may be on 5
    check(c.call("trade.subscribe", *range(2, 7)) == ERR_TOO_MANY, "too many by one request")
    c.subscribe("trade", 2, 3, 4, 5)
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
    first.subscribe("trade", btc)
    first.subscribe("ticker")
    wait_for("the consumer of the trades", lambda: trades_flow(h, first, btc), 20)
    eng.wait_output()
    time.sleep(0.5)
    since = count_events(eng)
    users = [UserClient(user) for user in (1, 2, 3, 50, 50, 299)]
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
    messages = eng.messages()
    want = [m for _, m in messages["trades"] if m["mi"] == btc and m["i"] >= first.trades[btc][0]["id"]]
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
    wait_for("the tickers", lambda: first.tickers == {t["market_id"]: t for t in h.call("ticker.list")[1]}, 5)
    counts = [same_user(h, messages, user, since) for user in users]
    check(all(orders > 5 and trades > 5 for orders, trades in counts), f"too few orders and trades: {counts}")

    # some markets by one request: those, and no other
    some = Client()
    some.subscribe("ticker", btc, eth, btc, btc)
    wait_for("two tickers", lambda: len(some.tickers) == 2, 5)
    check(some.tickers == {m: first.tickers[m] for m in (btc, eth)}, f"the tickers of two markets: {some.tickers}")
    some.ws.close()
    print(f"{updates} updates of the depth, {len(got)} trades")
    for c in clients[4:] + leavers:
        c.ws.close()
    return first, clients[:4], users, since


def trades_flow(h, client, market):
    """a trade that a client sees: the consumer is there a few seconds after the start"""
    h.call("order.put_limit", 1, market, ASK, "0.001", "20000")
    h.call("order.put_limit", 2, market, BID, "0.001", "20000")
    time.sleep(0.3)
    return client.trades.get(market)


def test_full(h, btc):
    """the whole depth comes again after FULL_INTERVAL, with the next change: a mistake of the client is gone then"""
    c, key = Client(), (btc, LEVELS[-1], "0")
    c.subscribe("depth", *key)
    wait_for("the depth", lambda: key in c.depth)
    start, fulls, updates = time.time(), c.fulls[key], c.updates
    c.depth[key][1]["77777"] = "1"
    times, wrong_until = [], None
    price = c.book(key)["bids"][0][0]
    while time.time() - start < 2.6 * FULL_INTERVAL:
        # one level changes, so what has changed is always the shorter
        order = h.call("order.put_limit", 1, btc, BID, "0.001", price)[1]
        time.sleep(0.15)
        h.call("order.cancel", 1, btc, order["id"])
        time.sleep(0.15)
        if c.fulls[key] > fulls:
            fulls = c.fulls[key]
            times.append(time.time() - start)
        if wrong_until is None and "77777" not in c.depth[key][1]:
            wrong_until = time.time() - start
    # the first may come early: the topic was in use before
    gaps = [b - a for a, b in zip(times, times[1:])]
    check(gaps and all(FULL_INTERVAL - 0.4 < gap < FULL_INTERVAL + 1 for gap in gaps), f"the whole depth came after {times} s")
    check(wrong_until is not None and wrong_until < FULL_INTERVAL + 1, f"the mistake was there for {wrong_until} s")
    check(c.updates - updates > 5 and not c.wrong, f"{c.updates - updates} updates, wrong: {c.wrong[:1]}")
    same_depth(h, c, key)
    c.ws.close()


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


def test_restart(h, eng, clients, users, since, bench_bin):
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
    eng.wait_output()
    messages = eng.messages()
    for user in users:
        check(not user.closed, "a user is closed")
        same_user(h, messages, user, since)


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
    eng.cfg["balance_notify_interval_ms"] = 200
    eng.cfg["binlog_file_size"] = 1 << 26
    eng.save()
    A = {a["name"]: a["id"] for a in json.load(open(os.path.join(work, "assets.json")))}
    M = {m["name"]: m["id"] for m in eng.markets}

    group = f"ws_test.{os.getpid()}.{int(time.time())}"

    def kw_cfg(cfg):
        cfg["kafka"].update(brokers=T.KAFKA, group=group)
        cfg["redis"]["port"] = K.REDIS_PORT
        cfg["flush_interval"] = 0.2
        cfg["ticker_notify"]["bind"] = f"tcp@127.0.0.1:{K.NOTIFY_PORT}"

    def kr_cfg(cfg):
        cfg["redis"]["port"] = K.REDIS_PORT
        cfg["svr"]["bind"] = f"tcp@127.0.0.1:{K.READER_PORT}"

    def ws_cfg(cfg):
        cfg["svr"].update(bind=f"tcp@127.0.0.1:{WS_PORT}", buf_limit=8, write_mem=8192)
        cfg["matchengine"].update(addr=f"tcp@127.0.0.1:{T.PORT}", reconnect_timeout=0.2)
        cfg["depth_notify"].update(addr=f"tcp@127.0.0.1:{T.NOTIFY_PORT}", reconnect_timeout=0.2)
        cfg["ticker_notify"]["addr"] = f"tcp@127.0.0.1:{K.NOTIFY_PORT}"
        cfg["kafka"].update(brokers=T.KAFKA)
        cfg["auth_url"], cfg["auth_timeout"] = f"http://127.0.0.1:{SITE_PORT}/auth?a=1", AUTH_TIMEOUT
        cfg["depth_levels"], cfg["max_subscriptions"] = list(LEVELS), 5
        cfg["depth_full_interval"] = FULL_INTERVAL
    kw, kr, ws = Program(kw_bin, work, kw_cfg), Program(kr_bin, work, kr_cfg), Program(ws_bin, work, ws_cfg)
    server = access = None
    try:
        site = ThreadingHTTPServer(("127.0.0.1", SITE_PORT), Site)
        site.daemon_threads = True
        threading.Thread(target=site.serve_forever, daemon=True).start()
        T.kafka_group(group, eng.since)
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
        test_auth(h, A)
        log = ws.log_text()
        check("server.auth" in log and '["wrong"' not in log and '["user 7001"' not in log, "a token is in the log")
        first, clients, users, since = test_load(h, eng, bench_bin, btc, eth, steps, rnd)
        test_full(h, btc)
        test_forget(h, btc)
        test_restart(h, eng, clients, users, since, bench_bin)
        test_slow(ws, bench_bin, btc, steps, clients)
        check(not first.closed, "the client of the trades is closed")
        ws.stop()
        wait_for("the end of all clients", lambda: all(c.closed for c in clients + users), 5)
        codes = {c.ws.close_code for c in clients + users}
        check(codes == {1001}, f"the clients are told that the server goes: {codes}")
        for program in (kr, kw, access, eng):
            program.stop()
    finally:
        # an exception of the test leaves no process behind
        for program in (eng, kw, kr, ws, access, server):
            if program and program.proc and program.proc.poll() is None:
                program.proc.kill()
                program.proc.wait()
    print(f"{T.failures} failures ({work})" if T.failures else "ws tests ok")
    if not T.failures:
        shutil.rmtree(work)
    sys.exit(1 if T.failures else 0)


if __name__ == "__main__":
    main()
