"""A small rpc client of matchengine, for the tests and by hand.

    from me_client import Client
    c = Client("127.0.0.1", 7316)
    c.call(CMD_ASSET_UPDATE, 1, "USDT", "deposit", 1, "1000", None)
"""
import json
import socket
import struct
import time
import zlib

CMD_ASSET_LIST = 101
CMD_ASSET_QUERY = 103
CMD_ASSET_UPDATE = 104
CMD_ASSET_LOCK = 106
CMD_ASSET_UNLOCK = 107
CMD_ORDER_PUT_LIMIT = 201
CMD_ORDER_CANCEL = 203
CMD_ORDER_DEPTH = 205
CMD_ORDER_PENDING = 206
CMD_ORDER_PENDING_DETAIL = 207
CMD_MARKET_LIST = 301
CMD_MARKET_STATUS = 303

ASK, BID = 1, 2

HEAD = struct.Struct("<IIHHIIIQII")   # 40 bytes, see utils/ut_rpc.h
MAGIC = 0x6D637072
REQUEST, REPLY = 0, 1


class RpcError(Exception):
    def __init__(self, code, message):
        super().__init__(f"{code} {message}")
        self.code = code


class Client:
    def __init__(self, host="127.0.0.1", port=7316, timeout=10):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.seq = 0
        self.buf = b""
        self.last_heartbeat = time.monotonic()

    def close(self):
        self.sock.close()

    def _send(self, command, body):
        self.seq += 1
        head = HEAD.pack(MAGIC, command, REQUEST, 0, 0, 0, self.seq, self.seq, len(body), 0)
        crc = zlib.crc32(head + body) & 0xFFFFFFFF
        head = HEAD.pack(MAGIC, command, REQUEST, 0, 0, crc, self.seq, self.seq, len(body), 0)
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
