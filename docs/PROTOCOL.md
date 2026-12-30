# Wilo Smart Connect module BT – BLE protocol notes

This document describes what is known about the Bluetooth LE protocol spoken by the
**Wilo-Smart Connect module BT** (art. no. 4239241) when it is plugged into a
**Wilo-Stratos PICO plus** (e.g. art. no. 4244375) with the Wilo-Connectivity Interface.

The goal is interoperability: reading the operating data of a pump you own from your
own Home Assistant installation. Nothing here deals with, or works around, the pump's
access control. The ESP connects exactly like the Wilo-Assistant app does and uses the
PIN that the pump shows on its own display.

> **Status: not tested on a real pump.** The findings come from static analysis of the Wilo-Assistant app, public captures, Wilo's manuals and a session in which the real app talked to the [simulator](../tools/simulator) (see [Observed with the app](#observed-with-the-app)). The app and the captures agree on the framing, the PIN exchange and the read request. Items marked *assumption* are the first things to check with a real module.

## Sources

| Source | What it provides |
|---|---|
| mikrocontroller.net topic 564002 ("Wilo Stratos pico plus", 2024–2026) | UART sniffing of the module slot, BLE UUIDs, handshake, PIN, read frame, decoded PIDs |
| Wilo-Assistant 4.16.48 (`wilo.droid`), compiled Dart code | GATT roles, flow control, segmentation, PIN states, CoAP messages, data point IDs and scaling ("the app" below) |
| Wilo-Assistant 4.16.48, `assets/Allv3.json` | Data point dictionary of another protocol ("CFP"), used by other pump families |
| [Wilo-Smart Connect module BT manual](https://cms.media.wilo.com/dcianimpfinder/wilo532155/6491850/Smart%20Connect%20Module%20BT/en-GB/1186090379.html), art. 4249387, Ed. 03/2022-04 | Dynamic and static PIN |
| Wilo-Connect module Modbus RTU manual, Ed. 01/2024-05 | Pump/module compatibility, defaults of the wired module |
| Wilo-Assistant 4.16.48, compiled Dart code, read again on 2026-12-20 | The CBOR type, scaling and use of each value the pump page reads ([Types the app expects](#types-the-app-expects)) |
| Wilo-Assistant 4.16.48 on an Android phone, connected to the simulator (2026-12-20) | The bytes the app really sends, the order of its requests, and which answers it accepts ("observed" below) |

## Layers

```
+-------------------------------------------------------------+
| CoAP message (RFC 7252) with CBOR values                   |
+-------------------------------------------------------------+
| Transport frame: channel | segment | length (LE16) | payload |
+-------------------------------------------------------------+
| Credits: chars 0x0005 (to module) and 0x0004 (from module)  |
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

| UUID (`xxxx`) | Role | Source |
|---|---|---|
| `0001` | Serial service | app, forum |
| `0002` | Data to the module, written **without** response | app |
| `0003` | Data from the module (notify) | app, forum |
| `0004` | Credits from the module (notify) | app |
| `0005` | Credits to the module, written **with** response. The forum calls it "encrypted", so it may require BLE pairing | app, forum |
| `0010` | Service to identify a pump | app |
| `0011` | Write `01` to make the pump signal itself, `00` to stop | app |

## Advertisement

The app scans for all devices and lists those whose manufacturer data starts with company ID `0x018C` (bytes `8c 01`). Source: app. The fields after that each have a length (which includes the type byte), a type and a value. Numbers are little-endian.

| Type | Length | Value |
|---|---|---|
| `01` | 5 | u32, shown as hex, probably the module's ID (WCID) |
| `02` | 3 | The second byte is the status: `0` OK, `1` warning, `2` and `3` error |
| `03` | 5 | u32, article number |
| `07` | 5 | u32, pump type: `1` is Pico, `2` is Pico-Z |

A real Stratos PICO plus module sends company ID `0x018C` and pump type `1`, and pads its name with zero bytes at the end. Source: hardware.

The pump type decides which protocol the app uses. It uses the CoAP protocol described here for the Pico types.

## Connection and flow control

The app does this (static analysis):

1. Connect, then subscribe to `0003`, `0002`, `0005` and `0004`.
2. Write `18` (24 credits) to `0005`, then request a high connection priority and an MTU of 512.
3. Write `00` and then `18` to `0005`.
4. Send the session handshake on `0002`.
5. After every notification on any of the four characteristics, write `18` to `0005` again. The component does this for `0003` only, which carries all answers.

Credits also count the other way: the app holds its CoAP requests back while the last value received on `0004` is zero. It replaces the stored value with each notification and does not count down for CoAP requests. It starts sending without having received a value after the PIN was accepted (observed with the simulator, which reports `18` once, before the PIN). The component also waits while the last value is zero, and reconnects if that lasts for three request timeouts. *Not verified:* whether a module ever reports zero.

On Android the app connects directly over LE, requests the MTU and enables notifications. Neither its Dart nor its Java code starts pairing (static analysis: no `createBond` call). If the module needs encryption, Android pairs by itself when an access is refused.

A credit allows the module to send one notification. A client that never grants credits will probably get no answers, or stop getting them after a while. The app uses `ff` on `0005` to switch the flow control mode for firmware updates; the component never sends it.

*Assumption:* `0005` may answer with "insufficient authentication/encryption". The component then pairs ("Just Works") and repeats the write. If `0002` needs encryption, the module drops the component's writes without an error, because they ask for no response. When a module takes the subscriptions and credits but never answers, the component therefore pairs on the next attempt. The ESP stores the bond in flash, so it survives a reboot.

## Transport frame

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | Channel |
| 1 | 1 | Segment, low two bits: `3` complete, `2` first, `0` middle, `1` last |
| 2 | 2 | Payload length of this segment, little-endian |
| 4 | n | Payload |

A long message is split into segments, each with its own header. The receiver joins the payloads. Each notification holds one segment. The app splits its own requests above 96 bytes; the component's requests are always shorter. Source: app.

| Channel | Use |
|---|---|
| `0x01` | Session handshake |
| `0x05` | Authentication (PIN) |
| `0x1F` | Data (CoAP) |

## Handshake

Four request/response exchanges. The app sends all four without waiting, reads only the state on channel `0x05` and ignores the session replies. The component does the same, so it also continues if the module leaves out a session reply.

| # | Central → pump | Pump → central (observed) |
|---|---|---|
| 1 | `01 03 01 00 01` | `01 03 03 00 02 b4 00` |
| 2 | `01 03 01 00 03` | `01 03 03 00 04 00 00` |
| 3 | `01 03 01 00 05` | `01 03 02 00 06 13` |
| 4 | `05 03 01 00 01` | `05 03 02 00 02 05` |

The meaning of the session replies is unknown. The reply on channel `0x05` is the authentication state described below.

## Authentication (PIN)

| Direction | Frame |
|---|---|
| Central → pump | `05 03 03 00 03 <pin lo> <pin hi>` |

The PIN is the decimal number as a 16-bit little-endian integer: 1234 = `0x04D2` → `d2 04`. The app and the forum agree.

The first payload byte of a channel `0x05` message from the module is the state (source: app):

| State | Meaning |
|---|---|
| `02` | PIN needed. The captured message has a second byte, `05`, whose meaning is unknown |
| `04` | Accepted |
| `05` | Wrong PIN. With a dynamic PIN, the pump then makes a new one |
| `06` | Blocked after too many wrong PINs |

The app's texts say that the pump reports a message after more than five wrong PINs. The component therefore sends a PIN once per connection and stops if it is refused. It remembers a refused `pin` from the configuration in flash, so a reboot does not send it again.

### Staying paired

The app runs the PIN exchange on every connection and has no code to remember an earlier approval. A BLE bond therefore does not replace the PIN. If the module does answer the hello with `04` straight away, the component accepts that.

Wilo's module manual describes the official way to reconnect without reading the display. The module has a setting called **Dynamic PIN**:

- **ON:** each connection gets a new PIN, shown on the pump. Every reconnect needs a person.
- **OFF:** the PIN is always the last four digits of the module's serial number, printed on its rating plate. Wilo calls this the "static PIN".

The setting is changed in the menu of the pump and stored in the module. *Not verified:* the manual is for art. 4249387 and leaves the menu path to each pump's own manual, so it is unknown whether the Stratos PICO plus offers the setting.

## Data channel: CoAP

The payload of channel `0x1F` is a standard **CoAP** message
([RFC 7252](https://www.rfc-editor.org/rfc/rfc7252)) with CBOR content. This is proven
by decoding the public captures byte by byte; the app also contains a
`coap_controller.dart`. Earlier versions of this document described fixed "opcodes" and a
"node ID". Those were CoAP header and option bytes.

### Read request

```
1f 03 17 00  42 01 00 01 0b 44 b4 30 42 34 34 11 3c e1 06 e7 13 21 00 ff 19 0b 44
```

This is the first request the app sent after the PIN (observed).

| Bytes | CoAP meaning |
|---|---|
| `42` | Version 1, type CON (confirmable), token length 2 |
| `01` | Code 0.01 GET |
| `00 01` | Message ID, big-endian, echoed in the answer |
| `0b 44` | Token: the PID |
| `b4 30 42 34 34` | Option 11 Uri-Path: `"0B44"`, the PID as 4 **uppercase** hex digits (observed). The older forum capture has lowercase (`"08fd"`), so the pump probably accepts both |
| `11 3c` | Option 12 Content-Format: 60 = `application/cbor` |
| `e1 06 e7 13` | Option 2048 (vendor-specific), one byte: `0x13` |
| `21 00` | Option 2050 (vendor-specific), one byte: `0x00` |
| `ff` | Payload marker |
| `19 0b 44` | CBOR unsigned integer: the PID, in the shortest form. The app sends `01` for `0001` and `18 79` for `0079`, which also changes the frame length (observed) |

### Read response

```
62 45 00 01 08 fd c1 3c e1 06 e7 00 21 13 ff <CBOR value>
```

| Bytes | CoAP meaning |
|---|---|
| `62` | Version 1, type ACK (piggybacked response), token length 2 |
| `45` | Code 2.05 Content |
| `00 01`, `08 fd` | Echoed message ID and token |
| `c1 3c` | Option 12 Content-Format: CBOR |
| `e1 06 e7 00` | Option 2048: `0x00` |
| `21 13` | Option 2050: `0x13` |

The two vendor options swap their values between request and response, so they behave
like a destination (2048) and a source (2050) address: `0x13` is the pump and `0x00` the
client. *Inferred from the captures.*

**There is no per-pump node ID.** `3c e1 06 e7` is the Content-Format value followed by
the header of option 2048, so it is the same for every pump.

**Only one request may be outstanding.** According to the forum, a second request before
the response makes the module disconnect. This matches CoAP's default `NSTART` of 1.

### Errors

The response code is `code >> 5` (class) and `code & 0x1f` (detail). Class 4 or 5 is an error, for example 4.04 for a data point the pump does not have. An error completes the request. Source: RFC 7252, app.

### Requests with an index

Some settings exist once per control function, and the app addresses them with the control function ID (CFID) as index. From static analysis of the app's CoAP header builder (`prepareCoAPHeader`), *not yet seen on the air*:

- The token is the ID followed by the index: one byte for an index up to 255, otherwise two (big-endian). The token length in the first byte grows to match (`43` or `44`).
- After the ID path segment comes a second Uri-Path segment (option delta 0): `i` followed by the index in uppercase hex without padding, e.g. `i1B` for 27.
- Payload and options are those of a request without index. The answer echoes the whole token.

Reading the speed step of constant speed (`0079`, index 27):

```
1f 03 1b 00  43 01 0001  0079 1b  b4 "0079"  03 "i1B"  11 3c  e1 06 e7 13  21 00  ff  18 79
```

The simulator accepts this layout, and the component sends it for keys with an index. Known indexed settings: `0079` with index 27 (speed step), `029a` and `029b` with index 25 (minimum flow in constant temperature). Other pumps read `0b36` with index 0–3.

### Reading several values

The app can also read many data points at once: a PUT (`42 03`) to ID `f000` (Uri-Path `"F000"`) whose payload is a CBOR array of IDs. Observed: three such requests right after the PIN, with 5, 7 and 9 IDs. The answer is 2.04 Changed with a CBOR map from ID to value. A UART capture shows both messages. The app finds the map by searching for the exact option bytes `c1 3c e1 06 e7 00 21 13 ff`, and only handles maps with fewer than 24 entries.

Details, from the app's requests and static analysis:

- The token is `f0 00` without an index, and the IDs in the array are plain IDs. A parameter with an index cannot be part of a multi-read.
- A request with 23 IDs is 94 bytes as a frame. That stays below the 96 bytes above which the app splits its requests, so no segmentation is needed.
- The answer leaves out IDs the pump does not know (the simulator does the same; for a real pump this is an assumption). The value of each entry has the same CBOR type as in a single read: numbers, text, arrays and maps all occur.

The app has no limit of its own beyond the 24-entry parser: each screen asks for a fixed list, at most 9 IDs, and the only list it splits, in the documents feature, goes in chunks of 7 (static analysis of `CoAPReadRequest.multiRead` and its callers). How many IDs a module takes is therefore unknown.

The component starts with 23 IDs and searches for the largest number the module answers: after a refusal or two missing answers it tries halfway between the largest size answered and the smallest that failed, and after an answer at the tried size it goes halfway up again. It stores the result in flash per module. After a missing answer it first reads one parameter alone: only if that works did the module leave out the answer, and only a second miss counts against the size. A dead link or one lost answer therefore changes nothing. It falls back to single reads on 4.04 or 4.05, or when even two IDs go unanswered; single reads are not stored, so the next boot tries again. An ID left out of an answer is read again on its own, which tells a refused parameter from one the answer only skipped. The largest batch a real module accepts is **not verified on hardware**; the public UART capture only shows the module answering a short list.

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

## Known data points

Value = (raw − offset) / divisor. A raw value of `0xFFFFFFFF` means "not available". A real Stratos PICO plus reported `0xFFFF` for the setpoint multiplier `df06` in Dynamic Adapt plus (hardware); *assumption:* that also means "no value". IDs, names, offsets and divisors come from the app. The last column decodes one UART capture from the forum; the values are plausible together, which supports the table.

| ID | Meaning | Offset | Divisor | Unit | Capture |
|---|---|---|---|---|---|
| `08fd` | Delivery head | 0 | 1024 | m | `08cb` → 2.20 |
| `08fe` | Volume flow, see below | `0x80000000` | 1024 | m³/h | `801c02a6` → 0.66 |
| `09d9` | Motor speed | `0x8000` | 2 | rpm | `935a` → 2477 |
| `03a2` | Medium temperature | 14335 | 256 | °C | `5b20` → 35.1 |
| `09ee` | Electrical power. Observed: raw 20 and 21 shown as 10.0 and 10.5 W | 0 | 2 | W | |
| `09ed` | Input voltage | 0 | 128 | V | |
| `0a0c` | Total energy consumption | 0 | 128 | kWh | |
| `0a23` | Energy meter since the last reset (pvEnergyConsumption). Observed: raw 1600 shown as 12.5 kWh | 0 | 128 | kWh | |
| `09dc` | Motor operating time; the app shows it in hours with one decimal | 0 | 1 | s | |
| `0079` | Setpoint, a fraction of the scale in `06f7` | 0 | 16384 | fraction | `1777` → 36.7 % |
| `06f5`, `06f6` | Setpoint limits, minimum and maximum: a map from basic control mode to a raw value, see [Setpoint](#setpoint) | 0 | 16384 | fraction | |
| `0939` | Maximum delivery head of the pump | `0x80000000` | 1024 | m | |
| `093b`, `093f` | Maximum volume flow, and the flow limit at 90 % | `0x80000000` | 1024 | m³/h | |
| `017d` | Nominal volume flow | 0 | 1024 | m³/h | |
| `0bc9` | Setpoint (other pump generation) | 0 | 4096 | fraction | |
| `0001` | Basic control mode, see [Control mode](#control-mode) | | | enum | |
| `0669` | Pump on/off. The app treats 1 as on and anything else as off, and writes `01` (on) and `00` (off) from Settings → Activate pump (observed). The forum reads `ff01` and `ff00`; *not verified* which one a real pump sends | | | enum | |
| `067f`, `0680`, `0681` | Active influences | | | bits | |
| `0b3d` | Pump type label | | | text | |
| `0b42` | Serial number. For a Pico the app shows the text as it is | | | text | |
| `0b44` | Software version: an unsigned integer whose decimal digits the app shows in pairs, 10400 → `01.04.00` (observed). Only for a Pico; for other pumps the app uses the hex digits | | | integer | |
| `0c8b` | Failure list. The app polls it every 8 s while the pump page is open (observed) | | | not checked | |
| `0f02` | Device name | | | text | `"Stratos PICO 0067"` |

More IDs that the app reads after the PIN. Names are the app's; their values are not known:

| ID | App name | Probable meaning |
|---|---|---|
| `0b36` | devPUUID | Device UUID |
| `0b3a` | devPWcid | Module ID, also in the advertisement |
| `0b3f` | devPTypeLabelPumpType | Pump type label |
| `0b45` | devPHardwareId | Hardware ID |
| `0bc3`–`0bc6` | cfSlotMarketSegment, cfSlotApplication, cfSlotSubApplication, cfSlotInstallation | Installation the pump was set up for |
| `0bc7`, `df04` | cfConfigLegacyNumberRadiators, cfConfigNumberRadiators | Number of radiators |
| `0bc8`, `df05` | cfConfigLegacySqmSurface, cfConfigSqmSurface | Heated floor area |
| `025a` | cfConfigNightSetBack | Night setback |
| `0191` | cfConfigDynamicValves | Dynamic valves |
| `06f7` | cfSetPointScaleMap | Setpoint scale: a map from basic control mode to a number, see [Setpoint](#setpoint) |
| `007a` | setpointExternalSource | External setpoint source |
| `0701` | coapAvailableDatapoints | Two 32-bit words; each bit turns on one function in the app |
| `0c8c`, `0d53` | failureDetailedList, failureFailureHistoryList | Failure details and history |
| `05d3` | djStatus | Status of the manual restart (deblocking). Polled every 50–100 ms while the Maintenance screen is open |
| `060f` | avStatus | Status of air venting |
| `0a22` | rpEnergyConsumptionInit | Maintenance → reset energy meter writes `00` (observed) |
| `0f00`, `0f01` | ciNameProductInstaller, ciPhoneNumberProductInstaller | Installer contact shown on the Maintenance screen |

### Control mode

The app turns the installation (`0bc6`) and the basic control mode (`0001`) into a "control function ID" (CFID) and shows its name. For a Pico the mapping is (static analysis; the row for installation 0 and mode 8 is also observed):

| Installation `0bc6` | Basic control mode `0001` | CFID | Shown as |
|---|---|---|---|
| 1 | 10 | 1 | Radiators |
| 2 | 8 | 4 | Floor heating |
| 0 | 8 | 19 | Δp-c |
| 0 | 10 | 20 | Δp-v |
| 0 | 40 | 22 | Dynamic Adapt plus |
| 0 | 32 | 25 | T-const |
| 0 | 1 | 27 | Speed n |

Observed: the setup wizard wrote `0001` = 40 with `0bc6` = 0 (Dynamic Adapt plus), and later `0001` = 8 with `0bc6` = 2, after which the app showed "Floor surface". It writes the basic mode first, then the installation. Any other combination gives no CFID. With installation 0 the app shows the installation as "Manual settings" (observed). Which control modes the app offers does not come from the pump: it has a fixed list per pump type, picked from the pump type it reads (static analysis of `initializePicoControlModes` and the Pico mode selector):

| Pump type | Setup wizard | Manual settings |
|---|---|---|
| Pico | Radiators (CFID 1), Floor heating (4) | Δp-c (19), Δp-v (20), Dynamic Adapt plus (22), Speed n (27) |
| Pico-Z (hot water circulation) | — | T-const (25), Δp-c (19), Speed n (27) |

This matches what the app showed for the simulated Stratos PICO plus: no constant temperature (observed). Neither the mode list nor any other Pico screen reads the capability bits in `0701`. Which data point gives the pump type the app compares with "Pico" and "Pico-Z" is not decoded; the component takes the variant from the configuration. The basic control modes the app knows are 0, 1, 2, 3, 8, 9, 10, 16, 17, 25, 26, 32, 33, 40, 48 and 255.

### Setpoint

The setpoint (`0079`) is an integer: the fraction of a scale, times 16384. The scale comes from `06f7`, a map from basic control mode to a number. The app looks up the current mode (`0001`); without an entry it uses 1.0. It shows raw / 16384 × scale with one decimal. The unit follows from the control mode, for example m for Δp-c.

The limits `06f5` and `06f6` are maps from basic control mode to a raw value. The app takes the entry of the current mode and shows it the same way: raw / 16384 × scale. A plain integer or float makes the app's type check fail, and the slider then shows "~" and no limits. Example for Δp-c with a 6 m scale: `06f7` = `{8: 6}`, `06f5` = `{8: 1365}` (0.5 m), `06f6` = `{8: 16384}` (6 m), `0079` = 6007 (2.2 m).

To change the setpoint, the app writes round(value / scale × 16384) as an integer to `0079`, without an index (observed: 4.4 m on a 6 m scale was written as `19 2eef`, 12015).

Observed with these values from the simulator: the slider showed "Min. 0.5 m - Max. 6.0 m", and the monitoring page drew the pump curve up to 6 m and 4 m³/h with the operating point from `08fd` and `08fe`.

The pump page can also take plain floats for these values, but only over the other protocol (CFP). Other pump families get fixed limits per CFID from a table in the app; it has no entries for the Pico CFIDs.

**Corrections.** Earlier versions followed the forum and called `08fd` the motor speed and `03a2` the delivery head. The app shows that they are the delivery head and the medium temperature.

**First readings from a real pump** (Stratos PICO plus, software 01.02.22, source: hardware): head 0.78 m, flow raw `0x8000012f` = 0.30 m³/h, 1467 rpm, 29.6 °C, 5.5 W, 235.9 V. The app showed the same for this pump about 20 minutes earlier: 0.8 m, 0.3 m³/h, 1467 to 1468 rpm, 5.5 W, 44.7 kWh and 2523.4 h (raw `09dc` 9085609 s = 2523.8 h). The app does not show the temperature and voltage there, so those two are not compared. The module answers multi-reads of 23 IDs.

**Volume flow.** The app computes (raw − `0x80000000`) / 1024 and labels it m³/h. For the capture that gives 1793 m³/h, which is impossible for this pump. The forum reports that only the low 16 bits matter and that they are about m³/h × 1000, which agrees with the app's divisor of 1024. The component therefore uses the low 16 bits as a signed number divided by 1024. On a real pump both ways give the same value, which matches the app at 0.3 m³/h (hardware). Higher flows are not compared yet.

### Types the app expects

From the code that handles answers on the pump page (static analysis, Wilo-Assistant 4.16.48). "Integer" means a CBOR unsigned or negative integer. The app checks each type. An answer of the wrong type is dropped, and some pages then stay grey or show "~".

| ID | Type | How the app uses it |
|---|---|---|
| `0b44` | integer | Software version, see above |
| `0b3d`, `0b3f` | text | Pump name and pump type, shown together with a space between them |
| `0b42` | text | Serial number, shown as is (observed). The format of a real serial number is not known |
| `0b3a` | integer | Module ID, shown in hex |
| `0b45` | map of three integers | Hardware version, shown in hex as `a-b.c` |
| `0b36` | list of 16 integers (bytes) | Device UUID. A Pico is read without index; the app writes each byte as two hex digits with dashes after bytes 4, 6, 8 and 10 (`8-4-4-4-12`). Observed: a list of four integers was shown as `00000067-`. Other pumps are read four times with index 0–3, a 32-bit integer each, joined to 32 hex digits |
| `0f02`, `0f03`, `0f00`, `0f01` | text | Name, location, installer name and phone. With empty strings for the installer the fields kept their loading placeholder and the app read them again and again (observed) |
| `0001`, `0bc4`–`0bc6` | integer | Control mode and installation, see [Control mode](#control-mode) |
| `066a` | integer | Basic function: 0 auto, 1 motor off, 2 min, 3 max, 4 manual (enum order in the app) |
| `06fd` | integer | Second parameter set |
| `0079`, `06f5`, `06f6`, `06f7` | integer, map, map, map | See [Setpoint](#setpoint) |
| `08fd`, `08fe`, `09d9`, `03a2`, `09ee`, `0a0c`, `0a23`, `0939`, `093b`, `093f`, `017d` | integer | Raw values, scaled as in the table above |
| `09dc` | integer | Seconds; shown as hours |
| `0669`, `025a`, `0191` | integer | On when 1 |
| `060f` | integer | Air venting status. The app compares it with 4 on one path and with 1 on the other; *not verified* which a Pico uses. With 1 the app showed "venting in progress" and the countdown (observed with the simulator) |
| `060a` | number | Remaining time in seconds, shown as mm:ss, for both air venting (out of 600 s) and the manual restart |
| `0605` | integer, written | Air venting: 1 starts, 0 stops (observed; avStart and avStop share the ID) |
| `05c9` | integer, written | Manual restart (deblocking): 1 starts, 0 stops. Before starting it the app stopped a running air venting with `0605` = 0 (observed) |
| `05d3` | integer | Status of the manual restart |
| `0c16` | integer | Display language. The values are not decoded |
| `06e7` | array of integers | The three steps of constant speed (I, II, III). The app picks the step from the setpoint: up to the first value is I, up to the second is II, above is III, and writes the chosen step as the setpoint. The app's demo data uses 1500, 2500 and 3500, which suggests rpm |
| `029a`, `029b` | integer, with the CFID as index | Minimum flow limit (offset `0x80000000`, divisor 1024, m³/h) and whether it is on. Shown for constant temperature (CFID 25) |
| `093d` | integer | Flow limit at 10 %, the lower end of the minimum flow slider (offset `0x80000000`, divisor 1024) |
| `02dc` | integer | Thermal disinfection detection, on when 1. Shown for constant temperature |
| `0d53` | integer | Failure history. Over CoAP the app then loads the history as a file through ID `0000` (fileTransferLoad); that transfer is not decoded |
| `0681`, `0add` | integer | Active influence: override source, double pump |
| `0c8b` | array | Failure list; with entries the app reads `0c8c`, see [Faults](#faults) |
| `0a29` | array | Members of a multi-flow group; its length is used |
| `df04`, `df05` | integer | Number of radiators and heated floor area in m² |
| `df00`, `df01`, `df02`, `df03` | integer | Minimum and maximum of the number of radiators, and of the floor area. The floor heating page waits for `df02` and `df03` (observed); without them it shows "~". The app's own fallbacks are 10 or 15 radiators and 60, 110 or 150 m² |
| `df06` | integer | Setpoint factor ("setpoint multiplier" on the radiator and floor heating pages): raw / 4096 × 100 %. The app's slider runs from 80 to 170 % (static analysis) |
| `0701` | integer | Capability bits |

### Faults

From the app's code for the pump page (static analysis, Wilo-Assistant 4.16.48). A healthy Stratos PICO plus answers `0c8b` with an empty array (hardware). An active fault has not been seen, so the details below are *not verified*.

- `0c8b` is an array with one number per active warning or error. An empty array clears all messages in the app.
- For a Pico the numbers are the pump's own fault numbers (`stationId` in the app), not the codes on the display. For each new number the app reads `0c8c` with that number as [index](#requests-with-an-index).
- The answer is an array, and the app uses its first item, a map. Key 2 is the code shown to the user, 10 for E010. For a Pico key 6 is a list whose first item is the fault number again, which the app parses from text. Other pumps have a time under key 5.
- For a Pico the app shows fault numbers below 16 as errors and the others as warnings. For other pumps the code decides: below 500 is an error.

The pump's manual lists the codes: E004, E005, E009, E010, E020, E021, E023, E025, E030 and E036 as errors, and E007, E011, E021 and E038 as warnings.

### Data points a Stratos PICO plus does not have

Software 01.02.22 answered 4.04 for these (hardware): display brightness `0c13`, display mode `065f`, feed and return temperature `03a3` and `03a4`, heat power `062f`, total heat quantity `062d`, basic function `066a` and location `0f03`.

## What the app shows for a Pico

From the screens' code (static analysis, Wilo-Assistant 4.16.48). The app checks `isPumpPicoVariant` and then shows a fixed set of screens. Everything else in the app (PID parameters, heat metering, double pumps, analog inputs, pressure monitoring, pump kick and so on) belongs to other pump families.

| Screen | What it reads and writes |
|---|---|
| Pump page | `08fd`, `08fe`, `09d9`, `09ee`, `0a0c`, `03a2`, `0939`, `093b`, the setpoint slider (`0079`, `06f5`–`06f7`) and `0c8b` |
| Settings → Activate pump | `0669` |
| Settings → control mode | A wizard that writes `0001` and `0bc6`, see [Control mode](#control-mode) |
| Settings, per control mode | Radiators: setpoint multiplier `df06`, number of radiators `df04`, night setback `025a`, pressure-independent valves `0191`. Floor heating: `df06`, floor area `df05`, `025a`, `0191`. Δp-c and Δp-v: setpoint, `025a`, `0191`. Dynamic Adapt plus: `025a`, `0191`. Constant speed: speed step (`06e7`, `0079` with index 27), `025a`, `0191`. Constant temperature: temperature setpoint, minimum flow (`029a`, `029b`), thermal disinfection `02dc` |
| Maintenance | Air venting (`0605`, `060f`, `060a`), manual restart (`05c9`, `05d3`, `060a`), energy meter (`09ee`, `0a23`, reset `0a22`) and installer contact (`0f00`, `0f01`). The basic function (`066a`), pump kick and ramps are only shown for other pumps |
| Display settings | Language `0c16` only. Brightness, country and units are for other pumps |
| Messages | `0c8b`, `0c8c`, and the history `0d53`, see above |

The setpoint is indexed by CFID only in constant speed: the speed step page reads and writes `0079` with index 27, while the pressure modes use `0079` without index (observed). For the request layout with an index see [Requests with an index](#requests-with-an-index).

## Observed with the app

Wilo-Assistant 4.16.48 on an Android phone connected to the simulator. All of this is what the app does; a real pump has not been watched.

1. Connection and credits as described in [Connection and flow control](#connection-and-flow-control): `18` on `0005`, MTU 517, `00`, then `18` twice.
2. The four handshake requests, sent at once.
3. The PIN, sent about 3 s after the module asked for it.
4. Single reads of `0b44`, `0bc6`, `0001`, `0b36`, `0b42`, then three multi-reads (`f000`), then `025a`, `0191`, `df04`, `0bc7`, `df05`, `0bc8`, `06f7`, `0079`, `06f5`, `06f6`, and from then on `0c8b` every 8 s.

What it taught us:

- **The software version must be an integer.** Given the text `"01.04.00"`, the app stopped after its first read, showed an empty page and closed the connection after a minute.
- **4.04 Not Found is not harmless.** With 4.04 for the IDs in the table above, the app added the pump but its dashboard stayed empty. With plausible values the pump page appears.
- **Types matter, not only IDs.** An integer for the setpoint scale map (`06f7`) made the pump page turn grey. Floats for the limits (`06f5`, `06f6`) kept the page but left the slider at "~"; the code shows that maps are expected, see [Setpoint](#setpoint). With the map for `06f7` the app keeps the page and polls `0001`, `06f7`, `0079` and a multi-read of `06f5`/`06f6` every 2 s.
- **Writes** are a PUT with the plain CBOR value, answered 2.04; the app then reads the value back with a GET. Seen: `025a` night setback and `0191` dynamic valves (`01`/`00`), `0669` pump on/off (`01`/`00`), `0a22` (`00`, energy meter reset), `0605` and `05c9` (`01`/`00`), and without index the floor area `df05` (131) and the setpoint multiplier `df06` (4224, 4684, 5571).
- **Setpoint and monitoring work** once `06f5`, `06f6` and `06f7` are maps, see [Setpoint](#setpoint).
- *Open:* the values from multi-reads (`f000`: pump type, designation, operating time) are not shown, and the monitoring charts stay empty. The app passes on each answer under the ID in its token, and a multi-read has the token `f000`; how it then finds the single values is not decoded yet. The component does not depend on any of these.
- **`0701` was never requested** during the session.

The component sends its read requests exactly as the app does.

## Writing

A write is a PUT (`42 03`) with the same token, path and options as a read; only the payload differs: the new value instead of the ID, as the shortest CBOR integer. The pump answers 2.04 Changed (observed with the app). Example, night setback on:

```
1f 03 15 00  42 03 02a3 025a  b4 "025A"  11 3c  e1 06 e7 13  21 00  ff  01
```

The component sends writes byte for byte like this. It reads the value back after 2.04, as the app does. It sends one request at a time and puts writes ahead of polling reads; the app instead sends one queued request every 50 ms without waiting for answers. A write that is refused or not answered is not repeated, because the pump may have applied it. It offers these writes:

| Entity | ID | Value | Source |
|---|---|---|---|
| Setpoint | `0079` | round(value / scale × 16384) | app, observed |
| Pump on/off | `0669` | 1 / 0 | app, observed |
| Night setback | `025a` | 1 / 0 | app, observed |
| Pressure-independent valves | `0191` | 1 / 0 | app, observed |
| Control mode | `0001`, then `0bc6` | see [Control mode](#control-mode) | app, observed for Dynamic Adapt plus and floor heating |
| Reset energy meter | `0a22` | 0 | app, observed |
| Air venting, manual restart | `0605`, `05c9` | 1 (0 stops) | app, observed |
| Number of radiators, floor area | `df04`, `df05` | the number; limits from `df00`–`df03` | app, observed for `df05` |
| Setpoint multiplier | `df06` | round(% × 40.96), 80–170 % | app, observed for values; range from static analysis |
| Speed step (constant speed) | `0079` with index 27 | one of the speeds in `06e7` | static analysis |
| Any number, switch or button | given in the configuration, with an optional index | plain integer | — |

**Writes on a real pump:** night setback `025a` was switched on and off on a Stratos PICO plus (software 01.02.22), and the value read back matched each time (hardware, 2026-12-30). The other writes are only tested against the simulator.

The setpoint follows the app: its scale and limits are the entries for the active basic control mode (`0001`) in the maps `06f7`, `06f5` and `06f6`. In a mode without a scale, such as constant speed, the component shows no setpoint and writes none; the app uses 1 there. The same goes for Dynamic Adapt plus: there a real pump still answers `0079` (raw 5461), which came out as 0 with the scale it gave for the mode, and the app shows "not possible in the pump's current mode" (hardware). The component also reads the status of air venting (`060f`) and of the manual restart (`05d3`) and the remaining time (`060a`).

None of these writes has been tried on a real pump yet. Writes with an index follow the layout in [Requests with an index](#requests-with-an-index), which comes from static analysis only.

## Wired slot (for reference only)

The module plugs into a 2×5 card-edge connector, 1 mm pitch. Pins reported in the forum:
pump TX, GND, pump RX (3.3 V UART, 115200 baud; a later post says 8E1), 15 V supply.
Frames there are HDLC-like (`7e ... 7e`) with a 16-bit checksum that is not decoded.

**The slot is not galvanically isolated: it is at mains potential.** Never connect
anything earthed (a scope, a USB-powered ESP) to it. This component uses only BLE.
