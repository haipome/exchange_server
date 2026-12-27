"""Functional test of accesshttp, with a matching engine behind it.

    python3 ah_test.py <matchengine> <accesshttp>

Every method through HTTP, the errors of the engine and of accesshttp, many
requests at once, the engine frozen (a timeout), killed with a request on
its way, away, and back. No Kafka is needed.
"""
import glob
import http.client
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

if __name__ == "__main__":
    os.environ["ME_TEST_KAFKA"] = "off"
import me_test as T
from me_client import ASK, BID

HTTP_PORT = 17380
TIMEOUT = 2             # accesshttp's, for the engine
ERR_ARGUMENT, ERR_UNAVAILABLE, ERR_NO_METHOD, ERR_TIMEOUT, ERR_NO_BALANCE = 1, 3, 4, 5, 10
A, M = {}, {}            # name -> id of the assets and the markets
check = T.check


class Http:
    """a connection to accesshttp, kept open"""
    def __init__(self):
        self.conn = http.client.HTTPConnection("127.0.0.1", HTTP_PORT, timeout=20)
        self.id = 0

    def raw(self, method, body):
        self.conn.request(method, "/", body)
        rsp = self.conn.getresponse()
        return rsp.status, rsp.read()

    def call(self, method, *params):
        """(error code or 0, result) of a JSON-RPC request"""
        self.id += 1
        status, body = self.raw("POST", json.dumps({"id": self.id, "method": method, "params": params}))
        reply = json.loads(body)
        check(status == 200 and set(reply) == {"error", "result", "id"}, f"{method}: HTTP {status}, {body}")
        check(reply["id"] == self.id, f"{method}: id {reply['id']}, {self.id} sent")
        if reply["error"] is None:
            return 0, reply["result"]
        check(reply["result"] is None and reply["error"]["message"], f"{method}: {body}")
        return reply["error"]["code"], None


class Access:
    def __init__(self, binary, workdir, history_port=17416, kline_port=17516):
        """the ports of a history reader and a K-line reader, or of nothing"""
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "accesshttp", "config.json")
        cfg = json.load(open(path))
        cfg["log"]["path"] = os.path.join(workdir, "ah_log", "ah")
        cfg["log"]["levels"] = "fatal, error, warn, info, debug, trace"
        cfg["svr"]["bind"] = f"tcp@127.0.0.1:{HTTP_PORT}"
        engine = cfg["services"]["matchengine"]
        engine["addr"] = f"tcp@127.0.0.1:{T.PORT}"
        engine["reconnect_timeout"] = 0.2
        engine["timeout"] = TIMEOUT
        cfg["services"]["historyreader"]["addr"] = f"tcp@127.0.0.1:{history_port}"
        cfg["services"]["klinereader"]["addr"] = f"tcp@127.0.0.1:{kline_port}"
        self.config = os.path.join(workdir, "accesshttp.json")
        json.dump(cfg, open(self.config, "w"))
        self.proc = subprocess.Popen([binary, self.config])
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=1).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("accesshttp did not start")

    def stop(self):
        self.proc.send_signal(signal.SIGTERM)
        code = self.proc.wait(20)
        check(code == 0, f"accesshttp: exit code {code} after SIGTERM")


def wait_engine():
    """until a call reaches the engine on every thread of accesshttp"""
    deadline = time.time() + 20
    while time.time() < deadline:
        # the connections go to the 4 threads in turn
        if all(Http().call("market.status", M["BTCUSDT"])[0] == 0 for _ in range(4)):
            return
        time.sleep(0.1)
    check(False, "accesshttp is not connected to the engine")


def test_methods(h):
    err, assets = h.call("asset.list")
    check(err == 0 and {a["name"] for a in assets} >= {"BTC", "USDT"}, f"asset.list: {err}, {assets}")
    err, markets = h.call("market.list")
    check(err == 0 and "BTCUSDT" in {m["name"] for m in markets}, f"market.list: {err}")
    check(h.call("market.status", M["BTCUSDT"])[0] == 0, "market.status")

    check(h.call("asset.update", 1, A["USDT"], "deposit", 1, "100000", {"tx": "\u9999\u6e2f \"a\""}) == (0, "success"), "deposit")
    check(h.call("asset.update", 2, A["BTC"], "deposit", 2, "10") == (0, "success"), "deposit")
    check(h.call("asset.update", 1, A["USDT"], "deposit", 1, "100000")[0] == 14, "a deposit twice")

    err, order = h.call("order.put_limit", 1, M["BTCUSDT"], BID, "1", "20000", "ah_test")
    check(err == 0 and order["source"] == "ah_test", f"order.put_limit: {err}, {order}")
    err, depth = h.call("depth.query", M["BTCUSDT"], 10)
    check(err == 0, f"depth.query: {err}")
    err, pending = h.call("order.pending", 1, M["BTCUSDT"], 0, 10)
    check(err == 0 and [o["id"] for o in pending["records"]] == [order["id"]], f"order.pending: {err}, {pending}")
    err, book = h.call("order.book", M["BTCUSDT"], BID, 10)
    check(err == 0 and [(o["id"], o["user"]) for o in book["records"]] == [(order["id"], 1)], f"order.book: {err}, {book}")
    err, detail = h.call("order.pending_detail", M["BTCUSDT"], order["id"])
    check(err == 0 and detail["id"] == order["id"], f"order.pending_detail: {err}, {detail}")
    err, taker = h.call("order.put_market", 2, M["BTCUSDT"], ASK, "0.4")
    check(err == 0 and float(taker["filled_stock"]) == 0.4, f"order.put_market: {err}, {taker}")
    err, cancelled = h.call("order.cancel", 1, M["BTCUSDT"], order["id"])
    check(err == 0 and float(cancelled["left"]) == 0.6, f"order.cancel: {err}, {cancelled}")
    err, balance = h.call("asset.query", 1, A["BTC"], A["USDT"])
    check(err == 0 and "BTC" in json.dumps(balance), f"asset.query: {err}, {balance}")


def test_errors(h):
    # of the engine, passed on
    check(h.call("order.put_limit", 1, M["BTCUSDT"], 9, "1", "20000")[0] == ERR_ARGUMENT, "a wrong side")
    check(h.call("order.put_limit", 77, M["BTCUSDT"], BID, "1", "20000")[0] == ERR_NO_BALANCE, "no balance")
    # of accesshttp
    check(h.call("order.nothing")[0] == ERR_NO_METHOD, "a method that is not there")
    big = 2 ** 64 - 1
    status, body = h.raw("POST", json.dumps({"id": big, "method": "market.list", "params": []}))
    check(status == 200 and json.loads(body)["id"] == big, "the biggest id")
    for bad in ("", "{", "[]", "1", '{"id": 1}', '{"id": "1", "method": "market.list", "params": []}',
                '{"id": -1, "method": "market.list", "params": []}', '{"id": 1, "method": 5, "params": []}',
                '{"id": 1, "method": "market.list", "params": {}}', '{"id": 1, "method": "market.list"}'):
        check(h.raw("POST", bad)[0] == 400, f"not refused: {bad}")
    check(h.raw("GET", None) == (200, b"ok\n"), "GET")
    check(h.raw("PUT", "x")[0] == 405, "PUT")


def test_many(threads=16, calls=300):
    """many clients at once: each gets the reply to its own request"""
    wrong = []

    def run(n):
        h = Http()
        h.id = n * 1_000_000
        user = 1000 + n
        for i in range(calls):
            err, result = h.call("asset.update", user, A["USDT"], "deposit", i + 1, "1")
            if err != 0:
                wrong.append((user, i, err))
        err, result = h.call("asset.query", user, A["USDT"])
        if err != 0 or f'"{calls}.' not in json.dumps(result):
            wrong.append((user, err, result))

    runs = [threading.Thread(target=run, args=(n,)) for n in range(threads)]
    for r in runs:
        r.start()
    for r in runs:
        r.join()
    check(not wrong, f"{len(wrong)} wrong of many at once: {wrong[:3]}")


def freeze(proc):
    """SIGSTOP, and wait until every thread has stopped: until then one may still answer"""
    proc.send_signal(signal.SIGSTOP)
    for path in glob.glob(f"/proc/{proc.pid}/task/*/stat"):
        while open(path).read().rsplit(")", 1)[1].split()[0] != "T":
            time.sleep(0.001)


def test_engine_away(eng, h):
    # frozen: no reply in time
    freeze(eng.proc)
    start = time.time()
    err, _ = h.call("market.list")
    took = time.time() - start
    check(err == ERR_TIMEOUT and TIMEOUT - 0.5 < took < TIMEOUT + 1.5, f"frozen: error {err} after {took:.1f} s")

    # killed with a request on its way: answered at once, not after the timeout
    got = []
    waiting = threading.Thread(target=lambda: got.append((h.call("market.list")[0], time.time())))
    waiting.start()
    time.sleep(0.5)
    eng.proc.kill()
    killed = time.time()
    eng.proc.wait()
    waiting.join()
    check(got[0][0] == ERR_TIMEOUT and got[0][1] - killed < 1, f"killed: error {got[0][0]} after {got[0][1] - killed:.1f} s")

    # away: refused at once, the request not sent
    start = time.time()
    check(h.call("market.list")[0] == ERR_UNAVAILABLE and time.time() - start < 1, "the engine is away")

    # back: connected again by itself
    eng.start()
    wait_engine()
    err, balance = h.call("asset.query", 1, A["USDT"])
    check(err == 0, f"the engine is back: {err}")


def send_request():
    s = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=10)
    body = b'{"id": 1, "method": "market.status", "params": [%d]}' % M["BTCUSDT"]
    s.sendall(b"POST / HTTP/1.1\r\nHost: a\r\nContent-Length: %d\r\n\r\n" % len(body) + body)
    return s


def test_stop(acc, eng):
    """SIGTERM with a request on its way: it is answered, and nobody else is served"""
    idle = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=10)
    freeze(eng.proc)
    with send_request() as s:
        time.sleep(0.2)
        acc.proc.send_signal(signal.SIGTERM)
        check(idle.recv(100) == b"", "a connection with no request is closed")
        try:
            socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=1).close()
            check(False, "a connection after SIGTERM")
        except ConnectionRefusedError:
            pass
        eng.proc.send_signal(signal.SIGCONT)
        reply = b"".join(iter(lambda: s.recv(1 << 16), b""))
        check(reply.startswith(b"HTTP/1.1 200") and b"Connection: close" in reply and b'"error":null' in reply,
              f"the answer to a request on its way: {reply}")
    check(acc.proc.wait(5) == 0, f"exit code {acc.proc.returncode} after SIGTERM")


def test_stop_waiting(acc, eng):
    """SIGTERM, and a service that does not answer: accesshttp does not wait for it for long"""
    freeze(eng.proc)
    with send_request() as s:
        time.sleep(0.2)
        start = time.time()
        acc.stop()
        check(0.9 < time.time() - start < TIMEOUT - 0.5, f"the stop took {time.time() - start:.1f} s")
        check(s.recv(100) == b"", "an answer from a stopped accesshttp")
    eng.proc.send_signal(signal.SIGCONT)


def test_log(workdir):
    """the log says when a connection to the engine is up, and when it is lost"""
    text = "".join(open(p).read() for p in glob.glob(os.path.join(workdir, "ah_log", "*")))
    connected = text.count("matchengine: connected to")
    lost = text.count(f"matchengine: connection to 127.0.0.1:{T.PORT} lost")
    # one of each of the 4 threads, lost when the engine was killed, and up again to the end
    check(lost >= 4 and connected == lost + 4, f"log: connected {connected} times, lost {lost}")


def test_bad_config(access, workdir):
    """a service that a method needs is not in the config, or no service is:
    accesshttp refuses to start"""
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "accesshttp", "config.json")
    for name, services in (("missing", {}), ("other", {"other": {"addr": "tcp@127.0.0.1:1", "max_pkg_size": 1000}})):
        cfg = json.load(open(path))
        cfg["log"]["path"] = os.path.join(workdir, "ah_bad", "ah")
        cfg["svr"]["bind"] = f"tcp@127.0.0.1:{HTTP_PORT}"
        cfg["services"] = services
        config = os.path.join(workdir, f"bad_{name}.json")
        json.dump(cfg, open(config, "w"))
        r = subprocess.run([access, config], stderr=subprocess.PIPE, timeout=20)
        check(r.returncode == 1, f"config with services {name}: exit {r.returncode}")


def run_tests(eng):
    wait_engine()
    h = Http()
    test_methods(h)
    test_errors(h)
    test_many()
    test_engine_away(eng, h)
    # a client that leaves without waiting for its reply
    for _ in range(50):
        s = socket.create_connection(("127.0.0.1", HTTP_PORT))
        body = b'{"id": 1, "method": "market.list", "params": []}'
        s.sendall(b"POST / HTTP/1.1\r\nHost: a\r\nContent-Length: %d\r\n\r\n" % len(body) + body)
        s.close()
    check(h.call("market.list")[0] == 0, "after clients that left")


def main():
    binary, access = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    work = tempfile.mkdtemp(prefix="ah_test_")
    eng = T.Engine(binary, work)
    A.update({a["name"]: a["id"] for a in json.load(open(os.path.join(work, "assets.json")))})
    M.update({m["name"]: m["id"] for m in eng.markets})
    acc = None
    try:
        test_bad_config(access, work)
        eng.start()
        acc = Access(access, work)
        run_tests(eng)
        test_stop(acc, eng)
        test_log(work)
        acc = Access(access, work)
        wait_engine()
        test_stop_waiting(acc, eng)
        eng.stop()
    finally:
        # an exception of the test leaves no process behind
        for proc in (eng.proc, acc and acc.proc):
            if proc and proc.poll() is None:
                proc.kill()
    print(f"{T.failures} failures ({work})" if T.failures else "accesshttp tests ok")
    if not T.failures:
        shutil.rmtree(work)
    sys.exit(1 if T.failures else 0)


if __name__ == "__main__":
    main()
