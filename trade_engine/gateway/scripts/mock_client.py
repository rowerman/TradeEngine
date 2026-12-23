#!/usr/bin/env python3
"""TradeEngine 外部二进制客户端及可复用协议实现。"""

from __future__ import annotations

import argparse
import json
import socket
import struct
import sys
import time
import zlib
from dataclasses import asdict, dataclass
from typing import Any


ORDER_MAGIC = 0x4F52
MARKET_MAGIC = 0x4D44
PROTOCOL_VERSION = 1
HEADER_BYTES = 24
MAX_FRAME_BYTES = 128

ORDER_MESSAGE_LENGTHS = {
    1: 56,  # Logon
    2: 16,  # Heartbeat
    3: 16,  # TestRequest
    4: 32,  # ResendRequest
    5: 64,  # NewOrder
    6: 32,  # CancelOrder
    7: 88,  # ExecReport
    8: 48,  # Reject
}

MARKET_MESSAGE_LENGTHS = {
    1: 32,  # SnapshotBegin
    2: 48,  # SnapshotLevel
    3: 32,  # SnapshotEnd
    4: 40,  # LevelDelta
    5: 48,  # Trade
    6: 16,  # Heartbeat
}

MARKET_REQUEST_MAGIC = b"MDQ1"
MARKET_REQUEST_BYTES = 32
SIDE_BUY = 0
SIDE_SELL = 1
ORDER_TYPE_LIMIT = 0
ORDER_TYPE_MARKET = 1
EXEC_ACK = 1
EXEC_FILL = 2
EXEC_CANCELED = 3


class ProtocolError(RuntimeError):
    """协议帧或业务响应不符合预期。"""


@dataclass(frozen=True)
class Message:
    sequence: int
    kind: str
    fields: dict[str, Any]
    flags: int = 0


def fixed_text(value: str, size: int) -> bytes:
    raw = value.encode("ascii")
    if len(raw) > size:
        raise ValueError(f"文本长度不能超过 {size} 字节")
    return raw.ljust(size, b"\x00")


def encode_frame(
    magic: int, message_type: int, sequence: int, payload: bytes
) -> bytes:
    header = struct.pack(
        ">HBBHHQII",
        magic,
        PROTOCOL_VERSION,
        message_type,
        0,
        len(payload),
        sequence,
        0,
        0,
    )
    frame = bytearray(header + payload)
    checksum = zlib.crc32(frame) & 0xFFFFFFFF
    struct.pack_into(">I", frame, 16, checksum)
    return bytes(frame)


def decode_frame(
    data: bytes, magic: int, lengths: dict[int, int]
) -> tuple[int, int, bytes]:
    if len(data) < HEADER_BYTES:
        raise ProtocolError("帧头不完整")
    (
        actual_magic,
        version,
        message_type,
        _flags,
        payload_size,
        sequence,
        checksum,
        reserved,
    ) = struct.unpack_from(">HBBHHQII", data, 0)
    if actual_magic != magic:
        raise ProtocolError(f"Magic 不匹配: {actual_magic:#x}")
    if version != PROTOCOL_VERSION:
        raise ProtocolError(f"不支持的协议版本: {version}")
    if reserved != 0:
        raise ProtocolError("帧头保留字段非零")
    expected = lengths.get(message_type)
    if expected is None:
        raise ProtocolError(f"未知消息类型: {message_type}")
    if payload_size != expected:
        raise ProtocolError(
            f"负载长度错误: {payload_size}, 期望 {expected}"
        )
    frame_size = HEADER_BYTES + payload_size
    if len(data) != frame_size:
        raise ProtocolError("完整帧长度与帧头不一致")
    checked = bytearray(data)
    checked[16:20] = b"\x00\x00\x00\x00"
    actual_checksum = zlib.crc32(checked) & 0xFFFFFFFF
    if checksum != actual_checksum:
        raise ProtocolError("CRC32 不匹配")
    return message_type, sequence, data[HEADER_BYTES:]


def split_frame(
    data: bytes, magic: int, lengths: dict[int, int]
) -> tuple[bytes, bytes]:
    if len(data) < HEADER_BYTES:
        raise ProtocolError("帧头不完整")
    actual_magic, version, message_type, _, payload_size, _, _, reserved = (
        struct.unpack_from(">HBBHHQII", data, 0)
    )
    if actual_magic != magic or version != PROTOCOL_VERSION or reserved != 0:
        raise ProtocolError("帧头字段非法")
    expected = lengths.get(message_type)
    if expected is None or payload_size != expected:
        raise ProtocolError("消息类型或负载长度非法")
    size = HEADER_BYTES + payload_size
    if len(data) < size:
        raise BufferError("半包")
    return data[:size], data[size:]


def decode_order_message(frame: bytes) -> Message:
    message_type, sequence, payload = decode_frame(
        frame, ORDER_MAGIC, ORDER_MESSAGE_LENGTHS
    )
    if message_type == 2:
        session_id, timestamp_ns = struct.unpack(">QQ", payload)
        return Message(
            sequence,
            "heartbeat",
            {
                "session_id": session_id,
                "timestamp_ns": timestamp_ns,
            },
        )
    if message_type == 7:
        values = struct.unpack(">QQQQQqqqqqIBBBx", payload)
        exec_types = {EXEC_ACK: "ack", EXEC_FILL: "fill", EXEC_CANCELED: "canceled"}
        return Message(
            sequence,
            "exec_report",
            {
                "order_id": values[0],
                "request_id": values[1],
                "trade_id": values[2],
                "timestamp_ns": values[3],
                "account_id": values[4],
                "price": values[5],
                "qty": values[6],
                "exec_price": values[7],
                "exec_qty": values[8],
                "leaves_qty": values[9],
                "symbol_id": values[10],
                "side": "buy" if values[11] == SIDE_BUY else "sell",
                "order_type": (
                    "limit" if values[12] == ORDER_TYPE_LIMIT else "market"
                ),
                "exec_type": exec_types.get(values[13], f"unknown-{values[13]}"),
            },
        )
    if message_type == 8:
        values = struct.unpack(">QQQqqIBBBx", payload)
        return Message(
            sequence,
            "reject",
            {
                "request_id": values[0],
                "order_id": values[1],
                "timestamp_ns": values[2],
                "price": values[3],
                "qty": values[4],
                "symbol_id": values[5],
                "side": "buy" if values[6] == SIDE_BUY else "sell",
                "cmd_type": "new" if values[7] == 0 else "cancel",
                "reason": values[8],
            },
        )
    raise ProtocolError(f"客户端不处理服务端消息类型 {message_type}")


def decode_market_message(frame: bytes) -> Message:
    message_type, sequence, payload = decode_frame(
        frame, MARKET_MAGIC, MARKET_MESSAGE_LENGTHS
    )
    if message_type == 1:
        timestamp_ns, snapshot_id, last_seq, symbol_id, total_levels = (
            struct.unpack(">QQQII", payload)
        )
        return Message(
            sequence,
            "snapshot_begin",
            {
                "timestamp_ns": timestamp_ns,
                "snapshot_id": snapshot_id,
                "last_incremental_sequence": last_seq,
                "symbol_id": symbol_id,
                "total_levels": total_levels,
            },
        )
    if message_type == 2:
        values = struct.unpack(">QQqqII I BB2x".replace(" ", ""), payload)
        return Message(
            sequence,
            "snapshot_level",
            {
                "timestamp_ns": values[0],
                "snapshot_id": values[1],
                "price": values[2],
                "qty": values[3],
                "symbol_id": values[4],
                "order_count": values[5],
                "side": "buy" if values[7] == SIDE_BUY else "sell",
                "flags": values[8],
            },
        )
    if message_type == 3:
        timestamp_ns, snapshot_id, symbol_id, level_count, crc, _ = struct.unpack(
            ">QQIIII", payload
        )
        return Message(
            sequence,
            "snapshot_end",
            {
                "timestamp_ns": timestamp_ns,
                "snapshot_id": snapshot_id,
                "symbol_id": symbol_id,
                "level_count": level_count,
                "levels_crc32": crc,
            },
        )
    if message_type == 4:
        values = struct.unpack(">qqqIIIBB2x", payload)
        return Message(
            sequence,
            "level_delta",
            {
                "timestamp_ns": values[0],
                "price": values[1],
                "qty": values[2],
                "symbol_id": values[3],
                "order_count": values[4],
                "side": "buy" if values[6] == SIDE_BUY else "sell",
                "flags": values[7],
            },
        )
    if message_type == 5:
        values = struct.unpack(">QQqqIIBB2xI", payload)
        return Message(
            sequence,
            "trade",
            {
                "timestamp_ns": values[0],
                "trade_id": values[1],
                "price": values[2],
                "qty": values[3],
                "symbol_id": values[4],
                "side": "buy" if values[6] == SIDE_BUY else "sell",
                "flags": values[7],
            },
        )
    if message_type == 6:
        timestamp_ns, _ = struct.unpack(">QQ", payload)
        return Message(sequence, "market_heartbeat", {"timestamp_ns": timestamp_ns})
    raise ProtocolError(f"未知行情消息类型 {message_type}")


def encode_market_request(
    request_type: int, symbol_id: int = 0, from_seq: int = 0, to_seq: int = 0
) -> bytes:
    return struct.pack(
        ">4sBBH I I Q Q".replace(" ", ""),
        MARKET_REQUEST_MAGIC,
        PROTOCOL_VERSION,
        request_type,
        0,
        symbol_id,
        0,
        from_seq,
        to_seq,
    )


def _recv_exact(sock: socket.socket, size: int) -> bytes:
    chunks = bytearray()
    while len(chunks) < size:
        chunk = sock.recv(size - len(chunks))
        if not chunk:
            raise ProtocolError("连接提前关闭")
        chunks.extend(chunk)
    return bytes(chunks)


class OrderClient:
    """单连接同步报盘客户端。"""

    def __init__(
        self,
        host: str,
        port: int,
        session_id: int,
        username: str,
        password: str,
        timeout: float = 5.0,
    ) -> None:
        self.host = host
        self.port = port
        self.session_id = session_id
        self.username = username
        self.password = password
        self.timeout = timeout
        self.sock: socket.socket | None = None
        self.input_sequence = 1
        self.pending = bytearray()

    def connect(self) -> None:
        self.sock = socket.create_connection(
            (self.host, self.port), timeout=self.timeout
        )
        self.sock.settimeout(self.timeout)

    def close(self) -> None:
        if self.sock is not None:
            self.sock.close()
            self.sock = None

    def _send(self, message_type: int, payload: bytes) -> int:
        if self.sock is None:
            self.connect()
        assert self.sock is not None
        sequence = self.input_sequence
        self.input_sequence += 1
        frame = encode_frame(ORDER_MAGIC, message_type, sequence, payload)
        self.sock.sendall(frame)
        return sequence

    def logon(self, heartbeat_interval_ms: int = 1000) -> None:
        payload = struct.pack(
            ">QQII16s16s",
            self.session_id,
            time.time_ns(),
            heartbeat_interval_ms,
            0,
            fixed_text(self.username, 16),
            fixed_text(self.password, 16),
        )
        self._send(1, payload)
        reply = self.read_message()
        if reply.kind != "heartbeat" or reply.fields["session_id"] != self.session_id:
            raise ProtocolError("登录未收到会话心跳确认")

    def submit_limit(
        self,
        *,
        request_id: int,
        account_id: int,
        symbol_id: int,
        side: str,
        price: int,
        qty: int,
        client_order_id: str,
    ) -> None:
        side_value = SIDE_BUY if side == "buy" else SIDE_SELL
        payload = struct.pack(
            ">QQQqq16sIBB2x",
            request_id,
            account_id,
            time.time_ns(),
            price,
            qty,
            fixed_text(client_order_id, 16),
            symbol_id,
            side_value,
            ORDER_TYPE_LIMIT,
        )
        self._send(5, payload)

    def submit_market(
        self,
        *,
        request_id: int,
        account_id: int,
        symbol_id: int,
        side: str,
        qty: int,
        client_order_id: str,
    ) -> None:
        side_value = SIDE_BUY if side == "buy" else SIDE_SELL
        payload = struct.pack(
            ">QQQqq16sIBB2x",
            request_id,
            account_id,
            time.time_ns(),
            0,
            qty,
            fixed_text(client_order_id, 16),
            symbol_id,
            side_value,
            ORDER_TYPE_MARKET,
        )
        self._send(5, payload)

    def read_message(self, timeout: float | None = None) -> Message:
        if self.sock is None:
            raise ProtocolError("报盘连接尚未建立")
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        while True:
            if len(self.pending) >= HEADER_BYTES:
                try:
                    frame, remainder = split_frame(
                        bytes(self.pending), ORDER_MAGIC, ORDER_MESSAGE_LENGTHS
                    )
                    self.pending = bytearray(remainder)
                    return decode_order_message(frame)
                except BufferError:
                    pass
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("等待报盘响应超时")
            self.sock.settimeout(remaining)
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ProtocolError("报盘连接已关闭")
            self.pending.extend(chunk)

    def wait_exec(
        self,
        request_id: int,
        exec_types: set[str],
        timeout: float | None = None,
    ) -> list[Message]:
        reports: list[Message] = []
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"等待请求 {request_id} 的回报超时")
            message = self.read_message(remaining)
            reports.append(message)
            if message.kind == "reject" and message.fields["request_id"] == request_id:
                raise ProtocolError(
                    f"请求 {request_id} 被拒绝，原因 {message.fields['reason']}"
                )
            if (
                message.kind == "exec_report"
                and message.fields["request_id"] == request_id
                and message.fields["exec_type"] in exec_types
            ):
                return reports


class MarketDataClient:
    """订阅 UDP 行情并用 TCP 快照/补包维持本地 L2 盘口。"""

    def __init__(
        self,
        *,
        group: str,
        port: int,
        interface: str,
        tcp_host: str,
        tcp_port: int,
        timeout: float = 5.0,
    ) -> None:
        self.group = group
        self.port = port
        self.interface = interface
        self.tcp_host = tcp_host
        self.tcp_port = tcp_port
        self.timeout = timeout
        self.sock: socket.socket | None = None
        self.last_sequence = 0
        self.bids: dict[int, int] = {}
        self.asks: dict[int, int] = {}
        self.last_trade_price: int | None = None
        self.last_trade_sequence = 0
        self._pending: dict[int, Message] = {}

    def start(self, symbol_id: int) -> Message:
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("", self.port))
        membership = socket.inet_aton(self.group) + socket.inet_aton(self.interface)
        self.sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, membership)

        snapshot = self.request_snapshot(symbol_id)
        begin = snapshot[0]
        if begin.kind != "snapshot_begin":
            raise ProtocolError("快照响应缺少 SnapshotBegin")
        snapshot_id = begin.fields["snapshot_id"]
        self.bids.clear()
        self.asks.clear()
        for message in snapshot[1:-1]:
            if (
                message.kind != "snapshot_level"
                or message.fields["snapshot_id"] != snapshot_id
            ):
                raise ProtocolError("快照档位不匹配")
            self._apply_level(
                message.fields["side"],
                message.fields["price"],
                message.fields["qty"],
            )
        if snapshot[-1].kind != "snapshot_end":
            raise ProtocolError("快照响应缺少 SnapshotEnd")
        self.last_sequence = begin.fields["last_incremental_sequence"]
        self._pending = {
            sequence: message
            for sequence, message in self._pending.items()
            if sequence > self.last_sequence
        }
        return begin

    def close(self) -> None:
        if self.sock is not None:
            self.sock.close()
            self.sock = None

    def _tcp_frames(self, request: bytes) -> list[Message]:
        with socket.create_connection(
            (self.tcp_host, self.tcp_port), timeout=self.timeout
        ) as sock:
            sock.settimeout(self.timeout)
            sock.sendall(request)
            pending = bytearray()
            messages: list[Message] = []
            while True:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                pending.extend(chunk)
                while len(pending) >= HEADER_BYTES:
                    try:
                        frame, remainder = split_frame(
                            bytes(pending), MARKET_MAGIC, MARKET_MESSAGE_LENGTHS
                        )
                    except BufferError:
                        break
                    pending = bytearray(remainder)
                    messages.append(decode_market_message(frame))
            if pending:
                raise ProtocolError("TCP 行情响应存在截断帧")
            return messages

    def request_snapshot(self, symbol_id: int) -> list[Message]:
        return self._tcp_frames(
            encode_market_request(1, symbol_id=symbol_id)
        )

    def request_gap(self, from_seq: int, to_seq: int) -> list[Message]:
        return self._tcp_frames(
            encode_market_request(2, from_seq=from_seq, to_seq=to_seq)
        )

    def _apply_level(self, side: str, price: int, qty: int) -> None:
        book = self.bids if side == "buy" else self.asks
        if qty == 0:
            book.pop(price, None)
        else:
            book[price] = qty

    def _apply_ordered(self, message: Message) -> bool:
        if message.sequence <= self.last_sequence:
            return False
        fields = message.fields
        if message.kind == "level_delta":
            self._apply_level(fields["side"], fields["price"], fields["qty"])
        elif message.kind == "trade":
            self.last_trade_price = fields["price"]
            self.last_trade_sequence = message.sequence
        elif message.kind != "market_heartbeat":
            return False
        self.last_sequence = message.sequence
        return True

    def _drain_ready(self) -> list[Message]:
        applied: list[Message] = []
        while self.last_sequence + 1 in self._pending:
            message = self._pending.pop(self.last_sequence + 1)
            if self._apply_ordered(message):
                applied.append(message)
        return applied

    def poll(self, timeout: float = 1.0) -> list[Message]:
        if self.sock is None:
            raise ProtocolError("行情连接尚未启动")
        self.sock.settimeout(timeout)
        try:
            datagram, _ = self.sock.recvfrom(256)
        except socket.timeout:
            return self._drain_ready()
        message = decode_market_message(datagram)
        if message.sequence <= self.last_sequence:
            return self._drain_ready()

        if message.sequence > self.last_sequence + 1:
            repaired = self.request_gap(
                self.last_sequence + 1, message.sequence - 1
            )
            for item in repaired:
                if item.sequence > self.last_sequence:
                    self._pending[item.sequence] = item

        self._pending[message.sequence] = message
        return self._drain_ready()

    def best_bid(self) -> int | None:
        return max(self.bids) if self.bids else None

    def best_ask(self) -> int | None:
        return min(self.asks) if self.asks else None


def run_order_command(args: argparse.Namespace) -> dict[str, Any]:
    client = OrderClient(
        args.host,
        args.port,
        args.session_id,
        args.username,
        args.password,
        args.timeout,
    )
    try:
        client.logon()
        if args.order_type == "market":
            client.submit_market(
                request_id=args.request_id,
                account_id=args.account_id,
                symbol_id=args.symbol_id,
                side=args.side,
                qty=args.qty,
                client_order_id=args.client_order_id,
            )
        else:
            client.submit_limit(
                request_id=args.request_id,
                account_id=args.account_id,
                symbol_id=args.symbol_id,
                side=args.side,
                price=args.price,
                qty=args.qty,
                client_order_id=args.client_order_id,
            )
        expected = {"ack"} if args.wait == "ack" else {"fill"}
        reports = client.wait_exec(args.request_id, expected)
        return {
            "status": "ok",
            "session_id": args.session_id,
            "request_id": args.request_id,
            "reports": [asdict(message) for message in reports],
        }
    finally:
        client.close()


def self_test() -> None:
    logon = struct.pack(
        ">QQII16s16s",
        7,
        100,
        1000,
        0,
        fixed_text("trader", 16),
        fixed_text("secret", 16),
    )
    frame = encode_frame(ORDER_MAGIC, 1, 1, logon)
    message_type, sequence, payload = decode_frame(
        frame, ORDER_MAGIC, ORDER_MESSAGE_LENGTHS
    )
    assert message_type == 1 and sequence == 1 and payload == logon

    report = struct.pack(
        ">QQQQQqqqqqIBBBx",
        11,
        22,
        33,
        44,
        55,
        1000,
        10,
        1000,
        10,
        0,
        7,
        SIDE_BUY,
        ORDER_TYPE_LIMIT,
        EXEC_FILL,
    )
    decoded = decode_order_message(
        encode_frame(ORDER_MAGIC, 7, 3, report)
    )
    assert decoded.kind == "exec_report"
    assert decoded.fields["exec_type"] == "fill"
    assert decoded.fields["exec_qty"] == 10

    market = struct.pack(
        ">qqqIIIBB2x",
        100,
        1000,
        5,
        7,
        4,
        0,
        SIDE_BUY,
        0,
    )
    level = decode_market_message(
        encode_frame(MARKET_MAGIC, 4, 9, market)
    )
    assert level.kind == "level_delta"
    assert level.fields["symbol_id"] == 7
    assert len(encode_market_request(1, symbol_id=7)) == MARKET_REQUEST_BYTES


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="TradeEngine 外部模拟客户端")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=0)
    parser.add_argument("--session-id", type=int, default=1)
    parser.add_argument("--username", default="trader")
    parser.add_argument("--password", default="secret")
    parser.add_argument("--account-id", type=int, default=1)
    parser.add_argument("--symbol-id", type=int, default=1)
    parser.add_argument("--side", choices=("buy", "sell"), default="buy")
    parser.add_argument("--order-type", choices=("limit", "market"), default="limit")
    parser.add_argument("--price", type=int, default=0)
    parser.add_argument("--qty", type=int, default=1)
    parser.add_argument("--request-id", type=int, default=int(time.time_ns()))
    parser.add_argument("--client-order-id", default="mock-order")
    parser.add_argument("--wait", choices=("ack", "fill"), default="ack")
    parser.add_argument("--timeout", type=float, default=5.0)
    return parser


def main() -> int:
    args = build_parser().parse_args()
    if args.self_test:
        self_test()
        print(json.dumps({"status": "ok", "self_test": True}))
        return 0
    if args.port <= 0:
        raise SystemExit("--port 必须大于 0")
    try:
        result = run_order_command(args)
    except Exception as error:
        print(json.dumps({"status": "error", "error": str(error)}), file=sys.stderr)
        return 1
    print(json.dumps(result, separators=(",", ":")))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
