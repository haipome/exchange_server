"""Crash tests of matchengine: kill -9 under load, and a torn binlog.

Each trial runs me_bench against matchengine, kills matchengine with
SIGKILL in the middle of it, and starts it again; every other trial also
cuts some bytes off the end of the last binlog file, as a crash in the
middle of a write would leave it. After the restart the state must be the
one of a moment between requests:

- the total of every asset is what the users were given (fees go to the
  system user, so trades move assets, they never make or lose any);
- the frozen amount of every user and asset is that of its orders;
- what was replied to is there: a client of its own puts orders far from
  the market and cancels some during the load, and every order and cancel
  it had a reply for is found so after the restart. Not in the trials that
  cut the binlog: cutting takes away what was written and replied to,
  which a crash of the process does not do;
- no id is given twice: the counters of order, trade and balance ids
  after the restart are at least the highest id in the output files
  (again not when the binlog is cut).

    python3 me_crash_test.py ../matchengine/matchengine ./me_bench [trials]
"""
import json
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
from decimal import Decimal as D

import me_test as T
from me_client import *

USERS = 2000
# what me_bench gives every user, see coin_templates in me_bench.c
GIVEN = {"USDT": D("100000000"), "BTC": D("10000"), "ETH": D("100000"), "BCH": D("1000000"), "LTC": D("1000000")}
# the markets of me_bench -m 4: the stock is the name without USDT
MARKETS = ["BTCUSDT", "ETHUSDT", "BCHUSDT", "LTCUSDT"]


def run_bench(bench):
    """me_bench under load; returns once the users are funded"""
    # its output line by line: "users funded" is to be seen as it is printed
    cmd = ["stdbuf", "-oL", bench, "-p", str(T.PORT), "-u", str(USERS), "-m", "4", "-d", "200", "-c", "8", "-w", "50",
           "-s", "60"]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    for line in proc.stdout:
        if "funded" in line:
            return proc
    raise RuntimeError("me_bench did not fund its users")


def cut_binlog(work, rnd):
    """cut 1 to 4096 bytes off the last binlog file"""
    binlog = os.path.join(work, "data", "binlog")
    last = os.path.join(binlog, sorted(os.listdir(binlog))[-1])
    size = os.path.getsize(last)
    if size < 2:
        return 0
    n = rnd.randint(1, min(4096, size - 1))
    os.truncate(last, size - n)
    return n


def balances_frozen_and_totals(c):
    """the total of every asset, and the frozen amount of every user and asset"""
    totals = {a: D(0) for a in GIVEN}
    frozen = {}
    for user in range(0, USERS + 1):
        for asset, b in c.call(CMD_ASSET_QUERY, user).items():
            if asset not in totals:
                continue
            totals[asset] += D(b["available"]) + D(b["frozen"])
            if D(b["frozen"]) != 0:
                frozen[(user, asset)] = D(b["frozen"])
    return totals, frozen


def orders_frozen(c):
    """the frozen amount of the orders of every user, by asset"""
    frozen = {}
    for user in range(1, USERS + 1):
        for m in MARKETS:
            offset = 0
            while True:
                r = c.call(CMD_ORDER_PENDING, user, T.M[m], offset, 100)
                for o in r["records"]:
                    asset = m[:-4] if o["side"] == T.ASK else "USDT"
                    frozen[(user, asset)] = frozen.get((user, asset), D(0)) + D(o["frozen"])
                offset += 100
                if offset >= r["total"]:
                    break
    return frozen


ACK_USER = 900000         # not one of the users of me_bench


def put_and_cancel(stop, done):
    """bids far below the market, a third of them cancelled, until the
    engine is gone: the ids of the orders and cancels that had a reply"""
    try:
        c = Client("127.0.0.1", T.PORT)
        T.load_ids(c)
        c.call(CMD_ASSET_UPDATE, ACK_USER, T.A["USDT"], "deposit", random.getrandbits(48), "1000000", None)
        while not stop.is_set():
            o = c.call(CMD_ORDER_PUT_LIMIT, ACK_USER, T.M["BTCUSDT"], T.BID, "0.001", "100", "ack")
            done["put"].append(o["id"])
            if len(done["put"]) % 3 == 0:
                oid = done["put"][-2]
                # sent: done or not, unknown until its reply comes
                done["cancel_sent"].append(oid)
                c.call(CMD_ORDER_CANCEL, ACK_USER, T.M["BTCUSDT"], oid)
                done["cancel"].append(oid)
    except (OSError, ConnectionError, RpcError):
        pass            # the engine was killed: what had no reply is not known


def check_replied(what, done):
    c = Client("127.0.0.1", T.PORT)
    pending = set()
    offset = 0
    while True:
        r = c.call(CMD_ORDER_PENDING, ACK_USER, T.M["BTCUSDT"], offset, 100)
        pending.update(o["id"] for o in r["records"])
        offset += 100
        if offset >= r["total"]:
            break
    c.close()
    cancelled = set(done["cancel"])
    asked = set(done["cancel_sent"])
    lost = [oid for oid in done["put"] if oid not in asked and oid not in pending]
    back = [oid for oid in cancelled if oid in pending]
    T.check(not lost, f"{what}: {len(lost)} of {len(done['put'])} orders replied to are gone: {lost[:5]}")
    T.check(not back, f"{what}: {len(back)} of {len(cancelled)} cancels replied to are undone: {back[:5]}")
    return len(done["put"]), len(cancelled)


def check_state(what):
    c = Client("127.0.0.1", T.PORT)
    T.load_ids(c)
    totals, frozen = balances_frozen_and_totals(c)
    for asset, total in totals.items():
        T.check(total == GIVEN[asset] * USERS, f"{what}: total of {asset} is {total}, {GIVEN[asset] * USERS} given")
    by_orders = orders_frozen(c)
    wrong = []
    for key in set(frozen) | set(by_orders):
        if frozen.get(key, D(0)) != by_orders.get(key, D(0)):
            wrong.append((key, frozen.get(key, D(0)), by_orders.get(key, D(0))))
    T.check(not wrong, f"{what}: frozen amounts not those of the orders (user, asset, frozen, of orders): {wrong[:5]}")
    c.close()


def output_ids(work):
    """the highest id of each kind of the output files: orders, trades and
    balance changes, each line with its id in "i"; a line cut by the kill
    is passed over"""
    folder = os.path.join(work, "data", "message")
    top = {"orders": 0, "trades": 0, "balances": 0}
    for f in os.listdir(folder):
        kind = f.split(".")[0]
        if kind not in top:
            continue
        for line in open(os.path.join(folder, f)):
            try:
                obj = json.loads(line)
            except ValueError:
                continue
            top[kind] = max(top[kind], obj["i"])
    return top


def check_counters(what, eng, top):
    """after the restart, the counters are no lower than the ids already
    given out: the next ones can't be given twice"""
    status = eng.cli("status")
    m = re.search(r"order id: (\d+), trade id: (\d+), balance id: (\d+)", status)
    T.check(m is not None, f"{what}: no counters in the status: {status}")
    if m is None:
        return
    counters = {"orders": int(m.group(1)), "trades": int(m.group(2)), "balances": int(m.group(3))}
    for kind, highest in top.items():
        T.check(counters[kind] >= highest, f"{what}: the counter of {kind} is {counters[kind]}, {highest} given out")


def main():
    binary = os.path.abspath(sys.argv[1])
    bench = os.path.abspath(sys.argv[2])
    trials = int(sys.argv[3]) if len(sys.argv) > 3 else 4
    rnd = random.Random(11)
    for trial in range(trials):
        work = tempfile.mkdtemp(prefix="me_crash_")
        eng = T.Engine(binary, work)
        eng.start()
        proc = run_bench(bench)
        stop = threading.Event()
        done = {"put": [], "cancel": [], "cancel_sent": []}
        acker = threading.Thread(target=put_and_cancel, args=(stop, done))
        acker.start()
        # some seconds of load, then kill
        T.time.sleep(rnd.uniform(1.0, 3.0))
        eng.stop(signal.SIGKILL)
        stop.set()
        acker.join()
        proc.kill()
        proc.wait()
        what = f"trial {trial}: killed under load"
        top = output_ids(work)
        cut = trial % 2 == 1
        if cut:
            n = cut_binlog(work, rnd)
            what += f", {n} bytes cut off the binlog"
        eng.start()
        check_state(what)
        if not cut:
            puts, cancels = check_replied(what, done)
            check_counters(what, eng, top)
            what += f", {puts} orders and {cancels} cancels replied to are there, no id lower than one given out"
        print(what + ": checked")
        eng.stop()
        if T.failures == 0:
            shutil.rmtree(work)
    print(f"{T.failures} failures" if T.failures else "crash tests ok")
    sys.exit(1 if T.failures else 0)


if __name__ == "__main__":
    main()
