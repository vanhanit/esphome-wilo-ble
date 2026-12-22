"""Behaviour of the module after a Bluetooth connection: credits, PIN and data. No Bluetooth in here."""

from __future__ import annotations

import secrets
from collections import Counter, deque
from dataclasses import dataclass
from typing import Callable

from . import protocol as p
from .pump import Pump

PIN_NEEDED, PIN_ACCEPTED, PIN_REJECTED, PIN_BLOCKED = 0x02, 0x04, 0x05, 0x06
MAX_WRONG_PINS = 5
CREDITS = 24
FLOW_CONTROL_OFF = 0xFF


@dataclass
class Faults:
    """Ways in which a real module might behave worse than the captures. All off by default."""

    #: Leave multi-reads with more IDs than this unanswered.
    max_multi_read: int | None = None
    #: Lose every Nth answer to a request.
    lose_every: int | None = None
    #: Do not answer the session messages of the handshake.
    no_session_replies: bool = False
    #: After every Nth answer to a request, report no credits for a while.
    pause_every: int | None = None


class Report:
    """What the client did that docs/PROTOCOL.md does not predict. Kept over several connections."""

    def __init__(self) -> None:
        self.differences: Counter[str] = Counter()
        self.unknown_reads: Counter[str] = Counter()
        self.reads: Counter[str] = Counter()
        self.writes: list[str] = []


class PinPolicy:
    """The PIN belongs to the module and outlives a connection."""

    def __init__(self, static_pin: int | None = None) -> None:
        self.static_pin = static_pin
        self.wrong = 0
        self.current = static_pin

    @property
    def blocked(self) -> bool:
        return self.wrong > MAX_WRONG_PINS

    def renew(self) -> int:
        self.current = self.static_pin if self.static_pin is not None else secrets.randbelow(10000)
        return self.current

    def check(self, pin: int) -> bool:
        if not self.blocked and pin == self.current:
            self.wrong = 0
            return True
        self.wrong += 1
        return False


class Session:
    """One connection. `send` gets the bytes of one notification on characteristic 0003."""

    def __init__(
        self,
        pump: Pump,
        pin: PinPolicy,
        send: Callable[[bytes], None],
        log: Callable[[str], None] = lambda text: None,
        report: Report | None = None,
        use_credits: bool = True,
        max_frame: Callable[[], int] = lambda: 244,
        faults: Faults | None = None,
        pause: Callable[[], None] = lambda: None,
    ) -> None:
        self.pump, self.pin, self._send, self.log = pump, pin, send, log
        self.faults = faults or Faults()
        self._pause = pause
        self.paused = False
        self._answers = 0
        self.report = report or Report()
        self.use_credits = use_credits
        self.max_frame = max_frame
        self.credits = 0
        self.authenticated = False
        self._queue: deque[bytes] = deque()
        self._assembler = p.Assembler()

    # ---- flow control

    def on_credits(self, data: bytes) -> None:
        if len(data) != 1:
            self._difference(f"credit write of {len(data)} bytes")
            return
        if data[0] == FLOW_CONTROL_OFF:
            self.log("client turned flow control off")
            self.use_credits = False
        elif data[0] == 0:
            self.credits = 0
        else:
            self.credits += data[0]
        self._flush()

    def _flush(self) -> None:
        while self._queue and (self.credits > 0 or not self.use_credits):
            if self.use_credits:
                self.credits -= 1
            self._send(self._queue.popleft())
        if self._queue:
            self.log(f"no credits left, {len(self._queue)} notification(s) waiting")

    def _transmit(self, channel: int, payload: bytes) -> None:
        self._queue.extend(p.encode_frames(channel, payload, self.max_frame()))
        self._flush()

    # ---- incoming data

    def on_data(self, data: bytes) -> None:
        try:
            message = self._assembler.feed(data)
            if message is None:
                return
            channel, payload = message
            if channel == p.CHANNEL_SESSION:
                self._on_session(payload)
            elif channel == p.CHANNEL_AUTH:
                self._on_auth(payload)
            else:
                self._on_request(payload)
        except p.ProtocolError as err:
            self._difference(f"{err}: {data.hex(' ')}")

    def _on_session(self, payload: bytes) -> None:
        # Answers captured in the forum. Their meaning is unknown.
        answers = {b"\x01": "02b400", b"\x03": "040000", b"\x05": "0613"}
        answer = answers.get(payload)
        if answer is None:
            self._difference(f"unknown session message {payload.hex(' ')}")
            return
        if not self.faults.no_session_replies:
            self._transmit(p.CHANNEL_SESSION, bytes.fromhex(answer))

    def _on_auth(self, payload: bytes) -> None:
        if payload == b"\x01":
            if self.pin.blocked:
                self.log("PUMP DISPLAY: blocked after too many wrong PINs")
                self._transmit(p.CHANNEL_AUTH, bytes([PIN_BLOCKED]))
                return
            self._show_pin()
            # The meaning of the second byte is unknown; 05 is what the capture has.
            self._transmit(p.CHANNEL_AUTH, bytes([PIN_NEEDED, 0x05]))
        elif len(payload) == 3 and payload[0] == 0x03:
            self._on_pin(int.from_bytes(payload[1:], "little"))
        else:
            self._difference(f"unknown authentication message {payload.hex(' ')}")

    def _on_pin(self, pin: int) -> None:
        if self.pin.check(pin):
            self.log(f"PIN {pin:04d} accepted")
            self.authenticated = True
            self._transmit(p.CHANNEL_AUTH, bytes([PIN_ACCEPTED]))
        elif self.pin.blocked:
            self.log(f"PIN {pin:04d} is wrong. The pump is now blocked; restart the simulator to unblock it")
            self._transmit(p.CHANNEL_AUTH, bytes([PIN_BLOCKED]))
        else:
            self.log(f"PIN {pin:04d} is wrong")
            self._transmit(p.CHANNEL_AUTH, bytes([PIN_REJECTED]))
            self._show_pin()

    def _show_pin(self) -> None:
        self.log(f"PUMP DISPLAY: PIN {self.pin.renew():04d}")

    def _on_request(self, payload: bytes) -> None:
        request = p.parse_request(payload)
        if self.paused:
            self._difference("request while the module reported no credits")
        for difference in request.differences:
            self._difference(f"{request.describe()}: {difference}")
        if not self.authenticated:
            self._difference("request before the PIN was accepted")
            self._answer(request, p.UNAUTHORIZED)
            return
        body = None
        if request.payload:
            body, used = p.cbor_decode(request.payload)
            if used != len(request.payload):
                self._difference(f"{request.describe()}: extra bytes after the CBOR value")
        self._reload_pump()
        if request.code == p.PUT and request.data_point == p.MULTI_READ:
            self._multi_read(request, body)
        elif request.code == p.GET:
            self._read(request, body)
        elif request.code == p.PUT:
            self._write(request, body)
        else:
            self._answer(request, p.NOT_ALLOWED)

    def _read(self, request: p.Request, body) -> None:
        if body != request.data_point:
            self._difference(f"{request.describe()}: read payload is {body!r}, expected the data point ID")
        key = self.pump.key(request.data_point, request.index)
        value = self._lookup(key)
        if value is None:
            self._answer(request, p.NOT_FOUND)
            return
        self._answer(request, p.CONTENT, p.cbor_encode(value))

    def _multi_read(self, request: p.Request, body) -> None:
        if not isinstance(body, list) or not all(isinstance(i, int) and 0 <= i <= 0xFFFF for i in body):
            self._difference(f"{request.describe()}: multi-read payload is {body!r}, expected a list of IDs")
            self._answer(request, p.BAD_REQUEST)
            return
        limit = self.faults.max_multi_read
        if limit is not None and len(body) > limit:
            # Like a module whose buffer is too small: the request is dropped without an answer.
            self.log(f"multi-read of {len(body)} IDs ignored (limit {limit})")
            return
        values = {i: self._lookup(self.pump.key(i)) for i in body}
        values = {i: value for i, value in values.items() if value is not None}
        self._answer(request, p.CHANGED, p.cbor_encode(values))

    def _write(self, request: p.Request, body) -> None:
        key = self.pump.key(request.data_point, request.index)
        self.log(f"write {key} ({self.pump.name(key)}) = {body!r}")
        self.report.writes.append(f"{key} ({self.pump.name(key)}) = {request.payload.hex(' ')}")
        self._answer(request, p.CHANGED if self.pump.write(key, body) else p.NOT_FOUND)

    def _lookup(self, key: str):
        value = self.pump.read(key)
        if value is None:
            self.log(f"data point {key} is not in {self.pump.path.name}")
            self.report.unknown_reads[key] += 1
        else:
            self.report.reads[key] += 1
        return value

    def _answer(self, request: p.Request, code: int, payload: bytes = b"") -> None:
        self._answers += 1
        if self.faults.lose_every and self._answers % self.faults.lose_every == 0:
            self.log(f"losing the answer to {request.describe()}")
        else:
            self._transmit(p.CHANNEL_DATA, p.encode_response(request, code, payload))
        if self.faults.pause_every and self._answers % self.faults.pause_every == 0:
            self._pause()

    def _reload_pump(self) -> None:
        try:
            if self.pump.reload():
                self.log(f"{self.pump.path.name} loaded again")
        except (OSError, ValueError, TypeError, KeyError) as err:
            self.log(f"keeping the old values, {self.pump.path.name} has an error: {err}")

    def _difference(self, text: str) -> None:
        self.log(f"DIFFERENCE: {text}")
        self.report.differences[text] += 1
