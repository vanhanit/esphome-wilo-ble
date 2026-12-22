"""Frames, CoAP and CBOR as described in docs/PROTOCOL.md. No Bluetooth in here."""

from __future__ import annotations

from dataclasses import dataclass, field

CHANNEL_SESSION = 0x01
CHANNEL_AUTH = 0x05
CHANNEL_DATA = 0x1F
CHANNELS = (CHANNEL_SESSION, CHANNEL_AUTH, CHANNEL_DATA)

SEGMENT_MIDDLE, SEGMENT_LAST, SEGMENT_FIRST, SEGMENT_COMPLETE = 0, 1, 2, 3

GET, PUT = 0x01, 0x03
CONTENT, CHANGED = 0x45, 0x44
BAD_REQUEST, UNAUTHORIZED, NOT_FOUND, NOT_ALLOWED = 0x80, 0x81, 0x84, 0x85

MULTI_READ = 0xF000

# Options of every answer. The app searches for these exact bytes in a multi-read answer.
RESPONSE_OPTIONS = bytes.fromhex("c13ce106e7002113ff")
REQUEST_OPTIONS = bytes.fromhex("113ce106e7132100ff")


class ProtocolError(ValueError):
    """The bytes do not fit what docs/PROTOCOL.md describes."""


# ---------------------------------------------------------------- frames


def encode_frames(channel: int, payload: bytes, max_frame: int = 244) -> list[bytes]:
    """Split a message into frames that each fit in one notification."""
    room = max_frame - 4
    parts = [payload[i : i + room] for i in range(0, len(payload), room)] or [b""]
    frames = []
    for i, part in enumerate(parts):
        if len(parts) == 1:
            segment = SEGMENT_COMPLETE
        elif i == 0:
            segment = SEGMENT_FIRST
        elif i == len(parts) - 1:
            segment = SEGMENT_LAST
        else:
            segment = SEGMENT_MIDDLE
        frames.append(bytes([channel, segment]) + len(part).to_bytes(2, "little") + part)
    return frames


class Assembler:
    """Joins the segments of incoming messages. Each write holds one whole segment."""

    def __init__(self) -> None:
        self._partial: tuple[int, bytes] | None = None

    def feed(self, data: bytes) -> tuple[int, bytes] | None:
        if len(data) < 4:
            raise ProtocolError("frame shorter than its header")
        channel, segment = data[0], data[1]
        length = int.from_bytes(data[2:4], "little")
        payload = data[4:]
        if channel not in CHANNELS:
            raise ProtocolError(f"unknown channel {channel:#04x}")
        if segment > 3:
            raise ProtocolError(f"unknown segment flags {segment:#04x}")
        if length != len(payload):
            raise ProtocolError(f"length field says {length}, got {len(payload)} bytes")
        if segment == SEGMENT_COMPLETE:
            return channel, payload
        if segment == SEGMENT_FIRST:
            self._partial = (channel, payload)
            return None
        if self._partial is None or self._partial[0] != channel:
            raise ProtocolError("segment without a first segment")
        self._partial = (channel, self._partial[1] + payload)
        if segment == SEGMENT_MIDDLE:
            return None
        message, self._partial = self._partial, None
        return message


# ---------------------------------------------------------------- CBOR


@dataclass(frozen=True)
class Raw:
    """CBOR bytes that are sent as they are."""

    data: bytes


def cbor_encode(value) -> bytes:
    if isinstance(value, Raw):
        return value.data
    if isinstance(value, bool):
        return b"\xf5" if value else b"\xf4"
    if value is None:
        return b"\xf6"
    if isinstance(value, int):
        return _cbor_head(0, value) if value >= 0 else _cbor_head(1, -1 - value)
    if isinstance(value, bytes):
        return _cbor_head(2, len(value)) + value
    if isinstance(value, str):
        data = value.encode()
        return _cbor_head(3, len(data)) + data
    if isinstance(value, (list, tuple)):
        return _cbor_head(4, len(value)) + b"".join(map(cbor_encode, value))
    if isinstance(value, dict):
        items = (cbor_encode(k) + cbor_encode(v) for k, v in value.items())
        return _cbor_head(5, len(value)) + b"".join(items)
    raise TypeError(f"cannot encode {type(value).__name__}")


def _cbor_head(major: int, number: int) -> bytes:
    if number < 24:
        return bytes([major << 5 | number])
    for info, size in ((24, 1), (25, 2), (26, 4), (27, 8)):
        if number < 1 << (8 * size):
            return bytes([major << 5 | info]) + number.to_bytes(size, "big")
    raise ValueError("number too large")


def cbor_decode(data: bytes):
    """Decode one item. Returns (value, bytes used). Floats and tags are returned as Raw."""
    return _cbor_item(data, 0, 0)


def _cbor_item(data: bytes, pos: int, depth: int):
    start = pos
    if pos >= len(data) or depth > 8:
        raise ProtocolError("truncated or too deeply nested CBOR")
    major, info = data[pos] >> 5, data[pos] & 0x1F
    pos += 1
    if info < 24:
        number = info
    elif info <= 27:
        size = 1 << (info - 24)
        if pos + size > len(data):
            raise ProtocolError("truncated CBOR")
        number = int.from_bytes(data[pos : pos + size], "big")
        pos += size
    else:
        raise ProtocolError("unsupported CBOR length")
    if major == 0:
        return number, pos
    if major == 1:
        return -1 - number, pos
    if major in (2, 3):
        if pos + number > len(data):
            raise ProtocolError("truncated CBOR string")
        raw = data[pos : pos + number]
        pos += number
        if major == 2:
            return raw, pos
        try:
            return raw.decode(), pos
        except UnicodeDecodeError as err:
            raise ProtocolError("CBOR text is not UTF-8") from err
    if major == 4:
        items = []
        for _ in range(number):
            item, pos = _cbor_item(data, pos, depth + 1)
            items.append(item)
        return items, pos
    if major == 5:
        pairs = {}
        for _ in range(number):
            key, pos = _cbor_item(data, pos, depth + 1)
            if not isinstance(key, (int, str, bytes)):
                raise ProtocolError("unsupported CBOR map key")
            pairs[key], pos = _cbor_item(data, pos, depth + 1)
        return pairs, pos
    if major == 6:
        _, pos = _cbor_item(data, pos, depth + 1)
        return Raw(data[start:pos]), pos
    if info == 20:
        return False, pos
    if info == 21:
        return True, pos
    if info == 22:
        return None, pos
    return Raw(data[start:pos]), pos


# ---------------------------------------------------------------- CoAP


@dataclass
class Request:
    code: int
    message_id: int
    token: bytes
    path: list[str]
    options: dict[int, bytes]
    payload: bytes
    differences: list[str] = field(default_factory=list)

    @property
    def data_point(self) -> int:
        return int.from_bytes(self.token[:2], "big")

    @property
    def index(self) -> int | None:
        return int.from_bytes(self.token[2:], "big") if len(self.token) > 2 else None

    def describe(self) -> str:
        method = {GET: "GET", PUT: "PUT"}.get(self.code, f"code {self.code:#04x}")
        return f"{method} /{'/'.join(self.path)} id={self.message_id:04x} token={self.token.hex()}"


def parse_request(data: bytes) -> Request:
    """Parse a request and note everything that differs from docs/PROTOCOL.md."""
    if len(data) < 4 or data[0] >> 6 != 1:
        raise ProtocolError("not a CoAP message")
    token_length = data[0] & 0x0F
    if token_length > 8 or len(data) < 4 + token_length:
        raise ProtocolError("bad CoAP token length")
    token = data[4 : 4 + token_length]
    pos, number = 4 + token_length, 0
    path: list[str] = []
    options: dict[int, bytes] = {}
    while pos < len(data) and data[pos] != 0xFF:
        head = data[pos]
        delta, pos = _option_field(data, pos + 1, head >> 4)
        length, pos = _option_field(data, pos, head & 0x0F)
        if pos + length > len(data):
            raise ProtocolError("CoAP option longer than the message")
        number += delta
        value = data[pos : pos + length]
        pos += length
        if number == 11:
            path.append(value.decode("ascii", "replace"))
        else:
            options[number] = value
    request = Request(
        data[1], int.from_bytes(data[2:4], "big"), token, path, options, data[pos + 1 :]
    )
    note = request.differences.append
    if data[0] >> 4 != 4:
        note(f"message type {data[0] >> 4 & 3}, expected confirmable")
    if token_length < 2:
        raise ProtocolError("token is shorter than a data point ID")
    if request.code not in (GET, PUT):
        note(f"unknown method {request.code:#04x}")
    # Wilo-Assistant 4.16 writes the ID in uppercase, an older capture in lowercase.
    if not path or path[0].lower() != token[:2].hex():
        note(f"path {path} does not repeat the token {token.hex()}")
    expected = {12: b"\x3c", 2048: b"\x13", 2050: b"\x00"}
    for option, value in expected.items():
        if options.get(option) != value:
            got = options.get(option)
            note(f"option {option} is {got.hex() if got is not None else 'missing'}, expected {value.hex()}")
    for option in options.keys() - expected.keys():
        note(f"unknown option {option} = {options[option].hex()}")
    return request


def _option_field(data: bytes, pos: int, nibble: int) -> tuple[int, int]:
    if nibble < 13:
        return nibble, pos
    size = nibble - 12
    if nibble == 15 or pos + size > len(data):
        raise ProtocolError("malformed CoAP option")
    return int.from_bytes(data[pos : pos + size], "big") + (13 if nibble == 13 else 269), pos + size


def encode_response(request: Request, code: int, payload: bytes = b"") -> bytes:
    head = bytes([0x60 | len(request.token), code]) + request.message_id.to_bytes(2, "big")
    if not payload:
        return head + request.token + RESPONSE_OPTIONS[:-1]
    return head + request.token + RESPONSE_OPTIONS + payload
