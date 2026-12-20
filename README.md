# esphome-wilo-ble

ESPHome external component that reads a Wilo circulation pump (tested target:
Stratos PICO plus) through the **Wilo-Smart Connect module BT** (art. 4239241),
so the pump you own can be monitored in Home Assistant without the phone app.

> **Status: untested on hardware.** The protocol comes from published captures
> (see [docs/PROTOCOL.md](docs/PROTOCOL.md)) and is covered by host unit tests,
> but the component has not yet talked to a real module.

## What it does

- Connects to the module over BLE and keeps the connection open.
- Waits for the **PIN shown on the pump display** and sends it once when you
  enter it. A wrong or missing PIN stops the connection until you press
  *Connect* again — it never guesses or retries a PIN.
- Polls the configured parameters one at a time (the pump only accepts one
  outstanding request) and publishes them as sensors.
- Read-only: it does not change any pump setting.

## Usage

```yaml
external_components:
  - source: github://vanhanit/esphome-wilo-ble@main
    components: [wilo_ble]

esp32_ble_tracker:

ble_client:
  - mac_address: AA:BB:CC:DD:EE:FF
    id: wilo_client

wilo_ble:
  id: wilo
  ble_client_id: wilo_client
  update_interval: 30s

sensor:
  - platform: wilo_ble
    parameter: 0x08fd
    name: Speed
    unit_of_measurement: rpm

text_sensor:
  - platform: wilo_ble
    type: status
    name: Connection status
```

A complete configuration with flow, head, power, operating time, a PIN entry
box and Connect/Disconnect buttons is in
[examples/wilo-pump.yaml](examples/wilo-pump.yaml).

### `wilo_ble`

| Option | Default | Description |
| --- | --- | --- |
| `ble_client_id` | | The `ble_client` for the module. |
| `update_interval` | `30s` | How often all parameters are read. |
| `node_id` | `0x3CE106E7` | Node id used in read requests. Seen in captures; may differ per pump. |
| `handshake_timeout` | `5s` | Give up if the module does not answer the handshake. |
| `pin_timeout` | `5min` | How long to wait for the PIN before stopping. |
| `request_timeout` | `3s` | Time to wait for one answer. |
| `max_connection_attempts` | `3` | Consecutive failures before stopping until *Connect*. |

### Sensors

`sensor` and `text_sensor` with `parameter:` take the parameter id (hex).
`value_mask` (sensor only) masks unsigned values whose upper bits are flags.
Raw values are published; scale them with filters.

| Parameter | Meaning | Raw → unit |
| --- | --- | --- |
| `0x08fd` | Speed | rpm |
| `0x08fe` | Flow | ÷1000 → m³/h (mask `0xFFFF`) |
| `0x03a2` | Head | ÷10000 → m |
| `0x09ee` | Electrical power | ×0.5 → W |
| `0x09dc` | Operating time | seconds |
| `0x0f02` | Device name | text |

The `text_sensor` with `type: status` reports *Disconnected*, *Connecting*,
*Handshake*, *PIN needed*, *Checking PIN*, *Connected* or *Stopped: reason*.

### Actions

- `wilo_ble.send_pin: {id: wilo, pin: 1234}` — templatable.
- `wilo_ble.connect: wilo` — allow connecting again after a stop.
- `wilo_ble.disconnect: wilo` — disconnect and stay disconnected.

## Development

The protocol codec and session logic are plain C++ and tested on the host:

```bash
cmake -S tests -B build && cmake --build build -j && ctest --test-dir build --output-on-failure
```

## Scope and safety

This project only implements the documented data protocol for interoperability
with a device you own. It does not bypass the pump's PIN or pairing, and it
does not use the module's wired slot, which is mains-referenced and not
isolated.
