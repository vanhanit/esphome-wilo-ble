# Wilo Smart Connect module BT – BLE protocol notes

This document describes what is known about the Bluetooth LE protocol spoken by the
**Wilo-Smart Connect module BT** (art. no. 4239241) when it is plugged into a
**Wilo-Stratos PICO plus** (e.g. art. no. 4244375) with the Wilo-Connectivity Interface.

The goal is interoperability: reading the operating data of a pump you own from your
own Home Assistant installation. Nothing here deals with, or works around, the pump's
access control. The ESP connects exactly like the Wilo-Assistant app does and uses the
PIN that the pump shows on its own display.

> **Status: unverified.** Everything below is assembled from a public forum thread and
> from the data dictionary shipped with the Wilo-Assistant app. It has not yet been
> tested against a real module by this project. Items marked *assumption* are the
> first things to verify with a live capture.

## Sources

| Source | What it provides |
|---|---|
| mikrocontroller.net topic 564002 ("Wilo Stratos pico plus", 2024–2026) | UART sniffing of the module slot, BLE UUIDs, handshake, PIN, read frame, decoded PIDs |
| Wilo-Assistant 4.16.48 (`wilo.droid`), `assets/Allv3.json` | Wilo's own data point dictionary ("CFP"), parameter names and types |
| Wilo-Connect module Modbus RTU manual, Ed. 01/2024-05 | Pump/module compatibility, defaults of the wired module |

## Layers

```
+-------------------------------------------------------------+
| Application message (read request / response), CBOR values  |
+-------------------------------------------------------------+
| Transport frame: channel | 0x03 | length (LE16) | payload    |
+-------------------------------------------------------------+
| GATT: write to char 0x0002, notifications from char 0x0003  |
+-------------------------------------------------------------+
| BLE LE 5.0, module is a GATT peripheral                      |
+-------------------------------------------------------------+
```

## GATT

All UUIDs share the base `0000xxxx-0000-1000-8000-0023f5000001`.
The same UUID family (`xxxx` = 0001, 0002, 0003, 0004, 0005, 0010, 0011) appears as
string constants in the Wilo-Assistant app.

| UUID (`xxxx`) | Role |
|---|---|
| `0001` | Service |
| `0002` | Write: central → pump (handshake, PIN, requests) |
| `0003` | Notify: pump → central (responses) |
| `0005` | Write, encrypted (not used by this component) |
| `0004`, `0010`, `0011` | Unknown |

Connection procedure:

1. Connect as central.
2. Request a larger ATT MTU. The forum used 185. ESPHome requests its configured MTU
   automatically after connecting.
3. Enable notifications on `0003`.
4. Run the handshake, then authenticate with the PIN.
5. Send requests one at a time.

## Transport frame

Every write and every notification carries one or more transport frames:

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | Channel |
| 1 | 1 | Marker, always `0x03` |
| 2 | 2 | Payload length, little-endian |
| 4 | n | Payload |

Known channels:

| Channel | Use |
|---|---|
| `0x01` | Session handshake |
| `0x05` | Authentication (PIN) |
| `0x1F` | Data (read/write requests) |

On the session and authentication channels, the first payload byte is a counter that
runs per channel: odd values from the central, even values from the pump.

*Assumption:* a frame may be split across several notifications, so the receiver
buffers bytes until `4 + length` bytes are available.

## Handshake

Four request/response exchanges. Each request must be answered before the next is sent.

| # | Central → pump | Pump → central (observed) |
|---|---|---|
| 1 | `01 03 01 00 01` | `01 03 03 00 02 b4 00` |
| 2 | `01 03 01 00 03` | `01 03 03 00 04 00 00` |
| 3 | `01 03 01 00 05` | `01 03 02 00 06 13` |
| 4 | `05 03 01 00 01` | `05 03 02 00 02 05` |

The meaning of the response payloads is unknown. The component only checks that a
response arrives on the expected channel.

## Authentication (PIN)

After the handshake the pump shows a **new 4-digit PIN on its display for every
connection**. Without it, the pump disconnects.

| Direction | Frame |
|---|---|
| Central → pump | `05 03 03 00 03 <pin lo> <pin hi>` |
| Pump → central (ack) | `05 03 01 00 04` |

The PIN is sent as a 16-bit little-endian integer (e.g. 1234 = `0x04D2` → `d2 04`).
*Assumption:* the four digits are interpreted as a decimal number.

The PIN cannot be derived by the client. This component only sends a PIN that the
user enters, never guesses or retries, and stops trying after a configurable timeout.

## Read request (channel `0x1F`)

Payload layout:

| Offset | Size | Value | Meaning |
|---|---|---|---|
| 0 | 2 | `42 01` | Opcode: read |
| 2 | 2 | seq (BE16) | Transaction counter, echoed in the response |
| 4 | 2 | PID (BE16) | Parameter ID |
| 6 | 1 | `b4` | Unknown, constant |
| 7 | 4 | ASCII | PID as four lowercase hex characters, e.g. `"08fd"` |
| 11 | 1 | `11` | Unknown, constant |
| 12 | 4 | `3c e1 06 e7` | Node ID (see below) |
| 16 | 4 | `13 21 00 ff` | Unknown, constant |
| 20 | 3 | `19 <pid BE16>` | The PID again, as a CBOR unsigned integer |

Complete example for PID `08fd`, seq 1, wrapped in a transport frame:

```
1f 03 17 00  42 01 00 01 08 fd b4 30 38 66 64 11 3c e1 06 e7 13 21 00 ff 19 08 fd
```

Rules from the forum:

- **Only one request may be outstanding.** A second request before the response makes
  the module disconnect.
- The counter starts at 1 and increments per request.

*Assumption – counter width:* the forum text writes `42 01 <seq>`, but UART captures
from the module slot show `42 01 01 6e` with the response echoing `01 6e`, and the
BLE response is written as `62 45 00 <seq>`. This project therefore treats the counter
as a big-endian 16-bit value.

*Assumption – node ID:* `3c e1 06 e7` appears in every request and response in the
forum captures, in both directions and on both UART and BLE. It does not appear in
the app's data dictionary. It may be a fixed interface ID or an ID of that particular
pump. The component makes it configurable (`node_id`).

## Read response

Payload layout:

| Offset | Size | Value | Meaning |
|---|---|---|---|
| 0 | 2 | `62 45` | Response to a read |
| 2 | 2 | seq (BE16) | Echoed transaction counter |
| 4 | 2 | PID (BE16) | Echoed parameter ID |
| 6 | 1 | `c1` | Unknown, constant |
| 7 | 4 | node ID | Echoed node ID |
| 11 | 4 | `00 21 13 ff` | Unknown, constant (mirrors `13 21 00` of the request) |
| 15 | n | CBOR | The value |

### Value encoding

Values are encoded as [CBOR](https://www.rfc-editor.org/rfc/rfc8949) data items.
The forum names the tags `18` = u8, `19` = u16, `1a` = u32, which are CBOR's
unsigned-integer encodings. UART captures confirm CBOR further:

- `71 "Stratos PICO 0067"`: a CBOR text string of 17 bytes;
- `8a 19 08 c5 19 08 fd ...`: a CBOR array of 10 unsigned integers (a multi-read list);
- `aa ...`: a CBOR map of 10 PID → value pairs (the multi-read answer).

The app itself also contains a CBOR library.

The component decodes unsigned and negative integers, text strings, and half-, single-
and double-precision floats.

## Known parameter IDs

From the forum (service "ProcessValue"):

| PID | Type | Meaning | Scaling |
|---|---|---|---|
| `08fd` | u16 | Motor speed | rpm |
| `08fe` | u32 | Volume flow | `/1000` → m³/h; upper bits are flags |
| `03a2` | u16 | Delivery head | `/10000` → m |
| `09ee` | u8 | Electrical input power | `×0.5` → W |
| `09dc` | u32 | Operating time | seconds, monotonic |
| `0bc9` | u16 | Setpoint | Q12: `percent × 40.96`, `0x1000` = 100 %, writable |
| `0669` | – | Motor on/off | `ff01` on, `ff00` off, writable |
| `0f02` | text | Device name (UART capture) | e.g. `"Stratos PICO 0067"` |

The flow value in one UART capture was `0x801c02a6`. The forum only says "upper bits
are flags", so the exact mask is unknown. The example configuration publishes the raw
value and applies a 16-bit mask (`0x02a6` = 678 → 0.678 m³/h ≈ 11 l/min, plausible for
a floor heating circuit). *Assumption, verify against the pump's display.*

The 16-bit PIDs are not the 32-bit `param_ext_id` values from the app's dictionary; the
app presumably maps them at runtime. The dictionary still lists what the pump can
provide, for example (service 4, `ProcessValue`):

| No. | Name |
|---|---|
| 1 | DeliveryHead |
| 2 | VolumeFlow |
| 3 | MotorSpeed |
| 4 | MediumTemp |
| 7 | ElectricalInputPower |
| 8 | TotalMotorOperatingTime |
| 9 | TotalEnergyConsumption |
| 16, 17 | Forward / ReturnMediumTemp |

## Writing

The forum states that writes (setpoint, motor on/off) use the same frame with opcode
`42 03` instead of `42 01`. The value encoding is not documented. **This component does
not implement writing.**

## Wired slot (for reference only)

The module plugs into a 2×5 card-edge connector, 1 mm pitch. Pins reported in the forum:
pump TX, GND, pump RX (3.3 V UART, 115200 baud; a later post says 8E1), 15 V supply.
Frames there are HDLC-like (`7e ... 7e`) with a 16-bit checksum that is not decoded.

**The slot is not galvanically isolated: it is at mains potential.** Never connect
anything earthed (a scope, a USB-powered ESP) to it. This component uses only BLE.
