"""A small rpc client of matchengine, for the tests and by hand.

    from me_client import Client
    c = Client("127.0.0.1", 7316)
    c.call(CMD_ASSET_UPDATE, 1, "USDT", "deposit", 1, "1000", None)
"""
import json
import socket
import struct
import time

CMD_ASSET_LIST = 101
CMD_ASSET_QUERY = 103
CMD_ASSET_UPDATE = 104
CMD_ORDER_PUT_LIMIT = 201
CMD_ORDER_PUT_MARKET = 202
CMD_ORDER_CANCEL = 203
CMD_ORDER_BOOK = 204
CMD_DEPTH_QUERY = 205
CMD_ORDER_PENDING = 206
CMD_ORDER_PENDING_DETAIL = 207
CMD_DEPTH_NOTIFY = 208          # pushed on the depth_notify port
CMD_ASSET_NOTIFY = 209        # there too
CMD_MARKET_LIST = 301
CMD_MARKET_STATUS = 303
CMD_TICKER_NOTIFY = 505         # pushed by klinewriter, on its ticker_notify port

ASK, BID = 1, 2

HEAD = struct.Struct("<IIHHIIIQII")   # 40 bytes, see utils/ut_rpc_pkg.h
MAGIC = 0x70656562                  # "beep"
REQUEST, REPLY, PUSH = 0, 1, 2


CHECKSUM_K = 0xA0761D6478BD642F


def fold(a, b):
    product = a * b
    return (product ^ product >> 64) & 0xFFFFFFFFFFFFFFFF


def checksum(sum, data):
    """that of a packet, rpc_checksum of utils/ut_rpc_pkg.h: sum is that of the bytes before"""
    h = (sum << 32 | len(data)) ^ CHECKSUM_K
    for i in range(0, len(data), 16):
        a = int.from_bytes(data[i:i + 8], "little")
        b = int.from_bytes(data[i + 8:i + 16], "little")
        h ^= fold(h ^ a, b ^ CHECKSUM_K)
    h = fold(h, CHECKSUM_K)
    return (h ^ h >> 32) & 0xFFFFFFFF


class RpcError(Exception):
    def __init__(self, code, message):
        super().__init__(f"{code} {message}")
        self.code = code


class Client:
    def __init__(self, host="127.0.0.1", port=7316, timeout=10):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.timeout = timeout
        self.seq = 0
        self.buf = b""
        self.last_heartbeat = time.monotonic()

    def close(self):
        self.sock.close()

    def _send(self, command, body):
        self.seq += 1
        head = HEAD.pack(MAGIC, command, REQUEST, 0, 0, 0, self.seq, self.seq, len(body), 0)
        sum = checksum(0, head)
        if body:
            sum = checksum(sum, body)
        head = HEAD.pack(MAGIC, command, REQUEST, 0, 0, sum or 1, self.seq, self.seq, len(body), 0)
        self.sock.sendall(head + body)
        return self.seq

    def _recv(self):
        while True:
            if len(self.buf) >= HEAD.size:
                f = HEAD.unpack_from(self.buf)
                size = HEAD.size + f[2 + 1] + f[8]
                if len(self.buf) >= size:
                    pkg, self.buf = self.buf[:size], self.buf[size:]
                    return f, pkg[HEAD.size + f[3]:]
            data = self.sock.recv(1 << 16)
            if not data:
                raise ConnectionError("closed")
            self.buf += data

    def send(self, command, *params):
        """send a request, without waiting: returns its sequence"""
        # the server closes a connection without heartbeats
        if time.monotonic() - self.last_heartbeat > 1:
            self.heartbeat()
            self.last_heartbeat = time.monotonic()
        return self._send(command, json.dumps(list(params)).encode())

    def reply(self):
        """the next reply: (sequence, error or None, result)"""
        while True:
            f, body = self._recv()
            if f[1] == 0:       # a heartbeat
                continue
            r = json.loads(body)
            return f[6], r["error"], r["result"]

    def call(self, command, *params):
        seq = self.send(command, *params)
        while True:
            s, err, result = self.reply()
            if s != seq:
                continue
            if err:
                raise RpcError(err["code"], err["message"])
            return result

    def heartbeat(self):
        self._send(0, b"")

    def push(self, timeout):
        """the next push: (command, body as JSON), or None if none came
        within timeout seconds. Heartbeats go out meanwhile"""
        end = time.monotonic() + timeout
        while True:
            if time.monotonic() - self.last_heartbeat > 1:
                self.heartbeat()
                self.last_heartbeat = time.monotonic()
            left = end - time.monotonic()
            if left <= 0:
                return None
            self.sock.settimeout(min(left, 1))
            try:
                f, body = self._recv()
            except socket.timeout:
                continue
            finally:
                self.sock.settimeout(self.timeout)
            if f[2] == PUSH:
                return f[1], json.loads(body)
