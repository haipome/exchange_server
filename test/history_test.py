"""Test of the history writer and reader: the matching engine, Kafka, the
writer, a MySQL of its own, the reader and accesshttp, all of them real.

    python3 history_test.py <matchengine> <historywriter> <historyreader> <accesshttp> <me_bench>

What the history says is compared with the replies of the engine; then,
with the writer killed and MySQL restarted under load, with every message in
Kafka. Needs a Kafka (as me_test.py), mysqld and mysql, and the Python
packages pymysql and confluent_kafka.
"""
import json
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from decimal import Decimal as D

import pymysql

import me_test as T
import ah_test as H
from me_client import ASK, BID

MYSQL_PORT, READER_PORT = 17306, 17416
ERR_ARGUMENT, ERR_UNAVAILABLE = 1, 3
check = T.check
HERE = os.path.dirname(os.path.abspath(__file__))


class Mysql:
    def __init__(self, workdir):
        self.dir = os.path.join(workdir, "mysql")
        self.args = ["mysqld", "--no-defaults", "--user=root", f"--datadir={self.dir}", f"--port={MYSQL_PORT}",
                     f"--socket={workdir}/mysql.sock", "--mysqlx=OFF", "--bind-address=127.0.0.1", "--skip-log-bin",
                     f"--log-error={workdir}/mysql.log"]
        self.proc = None
        subprocess.run(self.args + ["--initialize-insecure"], check=True)
        self.start()
        db = pymysql.connect(host="127.0.0.1", port=MYSQL_PORT, user="root")
        cursor = db.cursor()
        cursor.execute("CREATE DATABASE history")
        cursor.execute("CREATE USER history@'127.0.0.1' IDENTIFIED BY 'history'")
        cursor.execute("GRANT SELECT, INSERT, UPDATE ON history.* TO history@'127.0.0.1'")
        with open(os.path.join(HERE, "..", "historywriter", "schema.sql")) as schema:
            subprocess.run(["mysql", "--no-defaults", "-h127.0.0.1", f"-P{MYSQL_PORT}", "-uroot", "history"], stdin=schema,
                           check=True)

    def start(self):
        self.proc = subprocess.Popen(self.args)
        for _ in range(600):
            try:
                pymysql.connect(host="127.0.0.1", port=MYSQL_PORT, user="root").close()
                return
            except pymysql.err.OperationalError:
                time.sleep(0.05)
        raise RuntimeError("mysqld did not start")

    def stop(self):
        self.proc.terminate()
        self.proc.wait(60)

    def rows(self, sql):
        db = pymysql.connect(host="127.0.0.1", port=MYSQL_PORT, user="root", database="history")
        cursor = db.cursor()
        cursor.execute(sql)
        rows = cursor.fetchall()
        db.close()
        return rows


class Program:
    """a writer or a reader, with a config made from the shipped one"""
    def __init__(self, binary, workdir, change):
        name = os.path.basename(binary)
        self.name, self.binary = name, binary
        cfg = json.load(open(os.path.join(HERE, "..", name, "config.json")))
        self.log = os.path.join(workdir, name)
        cfg["log"]["path"] = os.path.join(self.log, "log")
        cfg["log"]["levels"] = "fatal, error, warn, info, debug, trace"
        change(cfg)
        self.proc = None
        self.config = os.path.join(workdir, name + ".json")
        json.dump(cfg, open(self.config, "w"))

    def start(self):
        self.proc = subprocess.Popen([self.binary, self.config])

    def kill(self):
        self.proc.kill()
        self.proc.wait()

    def stop(self):
        self.proc.terminate()
        code = self.proc.wait(30)
        check(code == 0, f"{self.name}: exit code {code} after SIGTERM")

    def cpu(self):
        """seconds of it that it has used"""
        fields = open(f"/proc/{self.proc.pid}/stat").read().rsplit(")", 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")

    def log_text(self):
        return "".join(open(os.path.join(self.log, f), errors="replace").read() for f in os.listdir(self.log))


def wait_for(what, get, seconds=30):
    deadline = time.time() + seconds
    while time.time() < deadline:
        value = get()
        if value:
            return value
        time.sleep(0.1)
    check(False, f"not in time: {what}")
    return None


def same(got, want, what):
    """the fields of got that are in want too: numbers as numbers"""
    for key, value in want.items():
        if key not in got:
            check(False, f"{what}: no {key}")
        elif key in ("price", "amount", "filled_stock", "filled_money", "money_fee", "stock_fee", "money", "change", "balance"):
            check(D(got[key]) == D(value), f"{what}: {key} is {got[key]}, not {value}")
            check("." not in got[key] or not got[key].endswith("0"), f"{what}: {key} is {got[key]}, with zeros at the end")
        elif key in ("time", "ctime", "mtime"):
            check(abs(got[key] - value) < 1e-6, f"{what}: {key} is {got[key]}, not {value}")       # stored in microseconds
        else:
            check(got[key] == value, f"{what}: {key} is {got[key]!r}, not {value!r}")


def page_through(h, method, *params, limit):
    """every record, page after page of limit"""
    records, before = [], 0
    while True:
        err, page = h.call(method, *params, before, limit)
        check(err == 0 and limit <= len(page["records"]) + (page["next"] == 0) * limit, f"{method}: a short page, {err}")
        check(len(page["records"]) <= limit + 1, f"{method}: a page of {len(page['records'])}, limit {limit}")
        records += page["records"]
        before = page["next"]
        if before == 0:
            return records


def test_queries(h, A, M):
    """what the history says of a few orders, against what the engine said"""
    btc, eth = M["BTCUSDT"], M["ETHUSDT"]
    note = {"tx": "it's \"?\" \\ ; -- /*", "名": "香港 \U0001F600", "n": 1.50, "deep": [None, True, {}]}
    business = "存款 ?'\\"
    h.call("asset.update", 1, A["USDT"], business, 7, "1000000", note)
    h.call("asset.update", 1, A["BTC"], "deposit", 1, "100")
    h.call("asset.update", 1, A["USDT"], "withdraw", 1, "-0.5", "text")
    h.call("asset.update", 2, A["BTC"], "deposit", 1, "100")
    h.call("asset.update", 2, A["USDT"], "deposit", 1, "1000000")

    # user 1 rests, user 2 takes: filled; filled in part, then cancelled; a market order
    maker = h.call("order.put_limit", 1, btc, BID, "1", "20000", "来源 '?")[1]
    taker = h.call("order.put_limit", 2, btc, ASK, "0.4", "20000", "api")[1]
    market = h.call("order.put_market", 2, btc, ASK, "0.1", "web")[1]
    cancelled = h.call("order.cancel", 1, btc, maker["id"])[1]
    # a market order for more than there is: the rest is returned
    h.call("order.put_limit", 1, btc, ASK, "0.2", "21000")
    returned = h.call("order.put_market", 2, btc, BID, "50000")[1]
    # user 1 with itself, 5 trades of two rows each
    for _ in range(5):
        h.call("order.put_limit", 1, eth, ASK, "0.01", "1000")
        h.call("asset.update", 1, A["ETH"], "deposit", 1, "10")
        h.call("order.put_limit", 1, eth, ASK, "0.01", "1000")
        own = h.call("order.put_limit", 1, eth, BID, "0.01", "1000")[1]

    wait_for("the last order", lambda: h.call("order.finished_detail", 1, own["id"])[1])
    wait_for("its trade", lambda: h.call("trade.query_order", 1, own["id"], 0, 10)[1]["records"])

    # orders: finish is 1 filled, 2 cancelled, 3 returned
    for user, order, finish in ((1, cancelled, 2), (2, taker, 1), (2, market, 1), (2, returned, 3)):
        got = h.call("order.finished_detail", user, order["id"])[1]
        want = {k: order[k] for k in ("id", "market_id", "type", "side", "ctime", "mtime", "price", "amount", "filled_stock",
                                      "filled_money", "money_fee", "stock_fee", "source")}
        want["finish"] = finish
        same(got, want, f"order {order['id']}")
    check(h.call("order.finished_detail", 2, maker["id"]) == (0, None), "an order of another user")
    ids = [r["id"] for r in h.call("order.finished", 2, 0, 0, 0, 0, 0, 10)[1]["records"]]
    check(ids == [returned["id"], market["id"], taker["id"]], f"the orders of user 2: {ids}")
    ids = [r["id"] for r in h.call("order.finished", 2, btc, BID, 0, 0, 0, 10)[1]["records"]]
    check(ids == [returned["id"]], f"the bids of user 2: {ids}")
    check(h.call("order.finished", 2, eth, 0, 0, 0, 0, 10) == (0, {"records": [], "next": 0}), "a market with no order")

    # trades: of an order, both sides
    trades = h.call("trade.query_order", 1, maker["id"], 0, 10)[1]["records"]
    check(len(trades) == 2, f"{len(trades)} trades of the maker")
    same(trades[1], {"market_id": btc, "side": BID, "role": 1, "order_id": maker["id"], "price": "20000", "amount": "0.4",
                     "money": "8000"}, "the trade of the maker")
    same(h.call("trade.query_order", 2, taker["id"], 0, 10)[1]["records"][0],
         {"id": trades[1]["id"], "time": trades[1]["time"], "side": ASK, "role": 2, "order_id": taker["id"]}, "of the taker")
    check(not any("other" in key for key in trades[0]), "the other side is shown")

    # pages: of any size, the same rows; no row of a trade of a user with itself is lost
    everything = h.call("trade.query_user", 1, 0, 0, 0, 0, 0, 100)[1]
    own_trades = [r for r in everything["records"] if r["market_id"] == eth]
    check(len(own_trades) == 10 and len({r["id"] for r in own_trades}) == 5, f"{len(own_trades)} rows of 5 own trades")
    for limit in (1, 2, 3, 7):
        for method in ("order.finished", "trade.query_user"):
            whole = h.call(method, 1, 0, 0, 0, 0, 0, 100)[1]["records"]
            check(page_through(h, method, 1, 0, 0, 0, 0, limit=limit) == whole, f"{method} in pages of {limit}")
        whole = h.call("asset.history", 1, 0, "", 0, 0, 0, 100)[1]["records"]
        check(page_through(h, "asset.history", 1, 0, "", 0, 0, limit=limit) == whole, f"balances in pages of {limit}")

    # balances: the strings of the requests as they were given
    found = h.call("asset.history", 1, 0, business, 0, 0, 0, 10)[1]["records"]
    check(len(found) == 1, f"{len(found)} rows of the business {business}")
    same(found[0], {"asset_id": A["USDT"], "business": business, "business_id": 7, "change": "1000000", "balance": "1000000",
                    "detail": note}, "the deposit")
    check(h.call("asset.history", 1, A["USDT"], "withdraw", 0, 0, 0, 10)[1]["records"][0]["detail"] == "text", "a detail of text")
    check(h.call("asset.history", 1, A["BTC"], "deposit", 0, 0, 0, 10)[1]["records"][0]["detail"] is None, "no detail")
    fees = h.call("asset.history", 2, 0, "trade", 0, 0, 0, 100)[1]["records"]
    check(fees and all(r["detail"]["o"] for r in fees), "the detail of a trade")


def test_errors(h):
    for method, *params in (("order.finished", 1, 0, 0, 0, 0, 0), ("order.finished", 1, 0, 3, 0, 0, 0, 10),
                            ("order.finished", 1, 0, 0, 0, 0, 0, 0), ("order.finished", 1, 0, 0, 0, 0, 0, 101),
                            ("order.finished", -1, 0, 0, 0, 0, 0, 10), ("trade.query_user", 1, "x", 0, 0, 0, 0, 10),
                            ("trade.query_user", 1, 0, 0, -1, 0, 0, 10), ("trade.query_user", 1, 0, 0, 0, "1", 0, 10),
                            ("order.finished_detail", 1, 0), ("order.finished_detail",), ("trade.query_order", 1, 5, 0),
                            ("asset.history", 1, 0, 5, 0, 0, 0, 10), ("asset.history", 1, 0, "b" * 32, 0, 0, 0, 10)):
        check(h.call(method, *params)[0] == ERR_ARGUMENT, f"not refused: {method} {params}")


def test_times(eng, h):
    """ranges of time, against the same rows picked out here: messages made up,
    of a few days to come, with ids after those of the engine"""
    from confluent_kafka import Producer
    producer, rnd = Producer(T.kafka_client()), random.Random(5)
    user, count, first_id = 7000, 1500, 10 ** 12
    now = int(time.time()) + 86400
    times = []
    for _ in range(count):
        # crowded minutes, and hours with nothing
        now += rnd.choice((0.001, 0.02, 0.5, 7, 7, 7, 59, 61, 4000 if rnd.random() < 0.1 else 1))
        times.append(round(now + rnd.uniform(0, 0.005), 6))         # ids a little out of the order of time
    rows = [(first_id + i, t) for i, t in enumerate(times)]
    order = {"u": user, "mi": 1, "tp": 1, "s": 1, "mt": now + 9e5, "p": "1", "q": "1", "l": "0", "fs": "1", "fm": "1", "mf": "0",
             "sf": "0", "src": ""}
    trade = {"mi": 1, "ts": 1, "p": "1", "q": "1", "mn": "1", "ao": 1, "au": user, "af": "0", "afi": 1, "bo": 2, "bu": user + 1,
             "bf": "0", "bfi": 1}
    balance = {"u": user, "ai": 1, "b": "test", "bi": 1, "c": "1"}
    # orders end in another order than they began in, some long after
    for i, t in sorted(rows, key=lambda row: row[1] + rnd.choice((0, 5, 90, 50000))):
        producer.produce(T.TOPICS["orders"], json.dumps({**order, "i": i, "ct": t}), partition=1)
    for i, t in rows:
        producer.produce(T.TOPICS["trades"], json.dumps({**trade, "i": i, "t": t}), partition=i // 50 % T.PARTITIONS)
        producer.produce(T.TOPICS["balances"], json.dumps({**balance, "i": i, "t": t, "bl": str(i - first_id + 1)}),
                         partition=i % T.PARTITIONS)
    producer.flush()
    for method, *params in (("order.finished", user, 0, 0), ("trade.query_user", user, 0, 0), ("trade.query_user", user, 1, 1),
                            ("asset.history", user, 1, ""), ("asset.history", user, 0, "test")):
        wait_for(f"{method} of the times", lambda: len(page_through(h, method, *params, 0, 0, limit=100)) == count)
        wrong = 0
        for n in range(60):
            start, end = sorted((rnd.choice(times) + rnd.choice((0, -0.5, 30)), rnd.choice(times) + rnd.choice((0, 1e-6, 30))))
            if n % 3 == 0:
                end = start + rnd.choice((0.01, 1, 60, 300))        # a narrow one
            if n % 10 == 1:
                start = 0
            if n % 10 == 2:
                end = 0
            got = [r["id"] for r in page_through(h, method, *params, start, end, limit=100)]
            wrong += got != [i for i, t in reversed(rows) if t >= round(start, 6) and (end == 0 or t < round(end, 6))]
        check(wrong == 0, f"{method} {params}: {wrong} of 60 ranges of time are wrong")


def compare(eng, mysql):
    """every message in Kafka is in the tables, once, and nothing else"""
    messages = eng.messages()
    want = {"order_history": len(messages["orders"]), "trade_history": 2 * len(messages["trades"]),
            "balance_history": len(messages["balances"])}

    def count():
        return {table: mysql.rows(f"SELECT COUNT(*) FROM {table}")[0][0] for table in want}
    wait_for("every row", lambda: count() == want, 60)
    check(count() == want, f"rows: {count()}, not {want}")

    orders = {(u, i): (s, fm) for u, i, s, fm in mysql.rows("SELECT user_id, order_id, side, filled_money FROM order_history")}
    wrong = sum(orders.get((m["u"], m["i"])) != (m["s"], D(m["fm"])) for _, m in messages["orders"])
    check(wrong == 0, f"{wrong} orders are missing or wrong")
    trades = {(u, i, s): (o, r, f) for u, i, s, o, r, f in
              mysql.rows("SELECT user_id, trade_id, side, order_id, role, fee FROM trade_history")}
    wrong = 0
    for _, m in messages["trades"]:
        for side, own in ((ASK, "a"), (BID, "b")):
            role = 2 if m["ts"] == side else 1
            wrong += trades.get((m[own + "u"], m["i"], side)) != (m[own + "o"], role, D(m[own + "f"]))
    check(wrong == 0, f"{wrong} rows of trades are missing or wrong")

    # the rows of a user and an asset add up
    last, wrong = {}, 0
    for user, asset, change, balance in mysql.rows(
            "SELECT user_id, asset_id, `change`, balance FROM balance_history ORDER BY balance_id"):
        wrong += last.get((user, asset), 0) + change != balance
        last[(user, asset)] = balance
    check(wrong == 0, f"{wrong} balance changes do not follow the one before")
    print(f"rows: {want}")


def test_load(eng, writer, reader, mysql, h, bench):
    """the writer killed, and MySQL stopped for a while, under load"""
    load = subprocess.Popen([bench, "-p", str(T.PORT), "-c", "4", "-s", "9", "-x", "50", "-m", "2", "-u", "300", "-r", "3000"],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for _ in range(3):
        time.sleep(1.3)
        writer.kill()
        writer.start()
    time.sleep(1)
    mysql.stop()
    check(h.call("order.finished", 1, 0, 0, 0, 0, 0, 10)[0] == ERR_UNAVAILABLE, "MySQL is away")
    # the log is written out a moment later
    wait_for("the log of the refused queries", lambda: "queries refused: MySQL is away" in reader.log_text(), 2)
    time.sleep(1.2)
    before = writer.cpu()
    time.sleep(1)
    check(writer.cpu() - before < 0.3, f"{writer.cpu() - before:.2f} s of cpu in a second without MySQL")
    mysql.start()
    out, _ = load.communicate(timeout=60)
    check(load.returncode == 0, f"me_bench: {out}")
    eng.wait_output()
    compare(eng, mysql)
    wait_for("the reader back", lambda: h.call("order.finished", 1, 0, 0, 0, 0, 0, 10)[0] == 0)


def test_restart(writer, h, A):
    """stopped in good order: what it has read is written, and nothing is read twice"""
    user = 5000         # not one of me_bench
    for i in range(20):
        h.call("asset.update", user, A["USDT"], "deposit", 100 + i, "1")
    time.sleep(0.3)
    writer.stop()
    writer.start()
    wait_for("the deposits", lambda: len(h.call("asset.history", user, 0, "", 0, 0, 0, 100)[1]["records"]) == 20)


def test_read_only(mysql, writer, h, A):
    """MySQL is a replica now: the writer ends, to look up the primary at its next start, and nothing is lost"""
    mysql.rows("SET GLOBAL super_read_only = 1")
    h.call("asset.update", 5001, A["USDT"], "deposit", 1, "1")
    code = writer.proc.wait(20)
    check(code == 1 and "no longer the primary" in writer.log_text(), f"exit code {code} when MySQL is read only")
    mysql.rows("SET GLOBAL super_read_only = 0")
    mysql.rows("SET GLOBAL read_only = 0")
    writer.start()
    wait_for("the deposit", lambda: len(h.call("asset.history", 5001, 0, "", 0, 0, 0, 10)[1]["records"]) == 1)


def test_bad_message(eng, writer, h, A):
    """not a message of the engine: the writer says which, and ends"""
    from confluent_kafka import Producer
    producer = Producer(T.kafka_client())
    producer.produce(T.TOPICS["balances"], b'{"i": 1, "u": 1, "c": "1) , (1"}', partition=1)
    producer.flush()
    code = writer.proc.wait(30)
    check(code == 1, f"exit code {code} after a bad message")
    check("partition 1, offset" in writer.log_text() and "not a message of the engine" in writer.log_text(), "the log of it")


def main():
    engine_bin, writer_bin, reader_bin, access_bin, bench = (os.path.abspath(p) for p in sys.argv[1:6])
    work = tempfile.mkdtemp(prefix="history_test_")
    eng = T.Engine(engine_bin, work)
    A = {a["name"]: a["id"] for a in json.load(open(os.path.join(work, "assets.json")))}
    M = {m["name"]: m["id"] for m in eng.markets}

    group = f"history_test.{os.getpid()}.{int(time.time())}"

    def writer_cfg(cfg):
        cfg["mysql"]["port"] = MYSQL_PORT
        cfg["kafka"].update(brokers=T.KAFKA, group=group,
                            config={"session.timeout.ms": "6000"})      # a writer that is killed is missed sooner
        # small: a table is full, and Kafka is not read on, while MySQL is away
        cfg["batch_size"], cfg["batch_max"] = 50000, 200000

    def reader_cfg(cfg):
        cfg["mysql"]["port"] = MYSQL_PORT
        cfg["svr"]["bind"] = f"tcp@127.0.0.1:{READER_PORT}"
    writer, reader = Program(writer_bin, work, writer_cfg), Program(reader_bin, work, reader_cfg)
    mysql = access = None
    try:
        T.kafka_group(group, eng.since)
        mysql = Mysql(work)
        eng.start()
        writer.start()
        reader.start()
        access = H.Access(access_bin, work, READER_PORT)
        H.M.update(M)
        H.wait_engine()
        h = H.Http()
        wait_for("the reader", lambda: h.call("order.finished", 1, 0, 0, 0, 0, 0, 10)[0] == 0)
        test_queries(h, A, M)
        test_errors(h)
        test_times(eng, h)
        test_load(eng, writer, reader, mysql, h, bench)
        test_restart(writer, h, A)
        test_read_only(mysql, writer, h, A)
        test_bad_message(eng, writer, h, A)
        check("Kafka is not read on" in writer.log_text() and "Kafka is read again" in writer.log_text(), "no table was full")
        reader.stop()
        access.stop()
        eng.stop()
    finally:
        # an exception of the test leaves no process behind
        for program in (eng, writer, reader, access, mysql):
            if program and program.proc and program.proc.poll() is None:
                program.proc.kill()
                program.proc.wait()
    print(f"{T.failures} failures ({work})" if T.failures else "history tests ok")
    if not T.failures:
        shutil.rmtree(work)
    sys.exit(1 if T.failures else 0)


if __name__ == "__main__":
    main()
