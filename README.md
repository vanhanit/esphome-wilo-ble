# esphome-wilo-ble

ESPHome external component that reads and adjusts a Wilo circulation pump (tested target:
Stratos PICO plus) through the **Wilo-Smart Connect module BT** (art. 4239241),
so the pump you own can be monitored and set in Home Assistant without the phone app.

> **Status: untested on hardware.** The protocol comes from analysis of the Wilo-Assistant app and published captures (see [docs/PROTOCOL.md](docs/PROTOCOL.md)). It is covered by host unit tests, but the component has not yet talked to a real module.

## What it does

- Connects to the module over BLE and keeps the connection open.
- Waits for the **PIN shown on the pump display** and sends it once when you enter it, or sends the [PIN from your configuration](#staying-connected-across-reboots). It never guesses a PIN, and it stops when the pump refuses one.
- Reads all configured parameters right after connecting, then measurements every 10 s and settings every minute, in as few requests as the pump accepts ([polling](#polling)). Publishes them as sensors.
- Changes the settings the app changes on a Pico, only when you add the [entities for them](#settings): setpoint, pump on/off, night setback, pressure-independent valves, control mode and the energy meter reset. Without them it only reads.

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

sensor:
  - platform: wilo_ble
    type: speed
    name: Speed

text_sensor:
  - platform: wilo_ble
    type: status
    name: Connection status
```

A complete configuration with the sensors, the settings, a connection switch
and a PIN entry box is in [examples/wilo-pump.yaml](examples/wilo-pump.yaml).

### Finding the module's address

`ble_client` needs the Bluetooth address of the module. To find it, keep the placeholder address and add this sensor:

```yaml
esp32_ble_tracker:
  scan_parameters:
    active: true         # also asks devices for their name

text_sensor:
  - platform: wilo_ble
    type: nearby
    name: Nearby modules
```

It shows the Wilo modules in range, the nearest first, for example `F0:5E:11:0C:0A:01 Stratos PICO 0067 (Pico, -58 dBm)`. Put the address in `mac_address` and install again. A module that is connected, to the board or to the app on a phone, probably does not show up, so close the app first. The sensor can stay in the configuration.

### Connecting and the PIN

```yaml
switch:
  - platform: wilo_ble
    type: connection     # on: connect and stay connected; off: disconnect
    name: Connection
number:
  - platform: wilo_ble
    type: pin            # the PIN shown on the pump display
    name: PIN
```

Turn *Connection* on, and the pump shows a PIN on its display when it asks for one. Type it into *PIN*: it is sent at once while the pump is waiting, or, if you type it first, as soon as the pump asks. Such a PIN is used once, because by default the pump makes a new PIN for every connection. If the pump refuses a PIN, the component stops and turns *Connection* off; turn it on again and enter the new PIN. *Connection* keeps its state across reboots.

If the module's PIN never changes (Dynamic PIN off, see below), add `remember: true` to the PIN entity: the PIN you enter is then kept in flash and sent whenever the pump asks, with the same protection as `pin`.

### `wilo_ble`

| Option | Default | Description |
| --- | --- | --- |
| `ble_client_id` | | The `ble_client` for the module. |
| `pin` | | Fixed PIN of the module, four digits in quotes. See below. |
| `update_interval` | `10s` | How often measurements and states are read. See [Polling](#polling). |
| `settings_interval` | `60s` | How often settings are read. |
| `handshake_timeout` | `5s` | Give up if the module does not answer the handshake. |
| `pin_timeout` | `5min` | How long to wait for the PIN before stopping. |
| `request_timeout` | `3s` | Time to wait for one answer. |
| `pause_scan` | `false` | Scan for Bluetooth devices only while looking for the module. See [Power use](#power-use). |
| `max_connection_attempts` | `3` | Consecutive failures before stopping until *Connection* is turned on again. With a saved PIN, it pauses 5 minutes and tries again instead. |

### Polling

Each parameter belongs to one of three classes:

| Class | Read | Default for |
| --- | --- | --- |
| `live` | every `update_interval` | sensors, binary sensors |
| `setting` | every `settings_interval` | numbers, switches, selects |
| `static` | only after connecting | text sensors (names, versions), the pump's limits and scales |

Right after connecting, the component reads every parameter at once, to get a snapshot of the pump's state. A setting changed from Home Assistant is read back straight away, whatever its class. To change a class, add `poll: live`, `poll: setting` or `poll: static` to a sensor, binary sensor or text sensor. For example, `poll: setting` suits `operating_time`.

The component asks for many parameters in one request, as the app does. It starts with 23, the most the app can handle in one answer (the app itself never sends more than 9). If the pump leaves such a request unanswered twice while it still answers short ones, the component tries halfway between the largest number that worked and the smallest that failed, going down after a failure and up after a success, until it has found the largest number the pump answers. That number is stored in flash for each pump, also while the search is still running, so a reboot does not start it over. While it searches, the component adds parameters that are not due yet to a poll that is too short to test the next size. With fewer parameters configured than that size, it only learns as much as it needs. After each boot the component tries one more than the stored number once, which costs at most two unanswered requests: if the pump answers, it searches further up. A stored number that fails later is searched for again. If the pump refuses multi-reads entirely, the component reads one parameter at a time. To see the largest number the pump has answered so far, add a sensor with `type: batch_size`. Parameters with an index (the speed of constant speed mode) are always read on their own.

To change the intervals from Home Assistant, add these numbers. The YAML value is the default; a value set in Home Assistant is kept across reboots.

```yaml
number:
  - platform: wilo_ble
    type: update_interval     # 2-3600 s
    name: Update interval
  - platform: wilo_ble
    type: settings_interval   # 10-86400 s
    name: Settings interval
```

### Staying connected across reboots

The pump asks for a PIN on every connection. By default the PIN is new each time, so someone has to read it from the display after every reboot or lost connection.

Wilo's module has a setting that avoids this. According to [its manual](https://cms.media.wilo.com/dcianimpfinder/wilo532155/6491850/Smart%20Connect%20Module%20BT/en-GB/1186090379.html), turning **Dynamic PIN** off makes the PIN always the last four digits of the serial number on the module's rating plate.

1. Turn Dynamic PIN off in the pump's menu. The manual does not say which pumps offer the setting, and it has not been confirmed for the Stratos PICO plus.
2. Add the PIN to `secrets.yaml`, in quotes: `wilo_pin: "0123"`.
3. Add `pin: !secret wilo_pin` to `wilo_ble`.

The board then connects to the pump with the configured `mac_address` by itself after a reboot or a lost connection. If the module also asks for Bluetooth pairing, that bond is stored on the board.

The pump blocks itself after too many wrong PINs. If it refuses the configured or remembered PIN, the component stops sending it, also after a reboot, until you enter a PIN or turn *Connection* on again (or run `wilo_ble.connect`). Do not configure a `pin` or use `remember: true` while Dynamic PIN is on. A `pin` in the configuration takes precedence over a remembered one after a reboot.

### Power use

The board never sleeps: it keeps WiFi and the connection to the pump open, so use a USB charger. A power bank only lasts until it is empty, and another device on the same power bank goes down with it.

Scanning for Bluetooth devices adds to that, because the radio listens instead of resting. ESPHome scans all the time by default. With recent versions (ESP-IDF 5.5.5 and later) the default scan window equals the interval, so the radio never rests while there is no connection, for example when the pump is out of reach or *Connection* is off. While connected it still listens 30 of every 320 ms. Two settings reduce this:

```yaml
esp32_ble_tracker:
  scan_parameters:
    window: 100ms      # of every 320 ms; shorter takes longer to find the pump
wilo_ble:
  pause_scan: true     # scan only while looking for the pump
```

With `pause_scan` there is no scan while the pump is connected, while *Connection* is off and during the pause between attempts. The *nearby modules* sensor finds nothing then. Leave it off if other Bluetooth sensors on the board need the scan; ESPHome refuses it together with a second `ble_client` or `bluetooth_proxy`.

### Sensors

`sensor` takes a `type`, which sets the parameter, scale and unit:

| `type` | Parameter | Unit |
| --- | --- | --- |
| `head` | `0x08fd` | m |
| `flow` | `0x08fe` | m³/h |
| `speed` | `0x09d9` | rpm |
| `temperature` | `0x03a2` | °C |
| `power` | `0x09ee` | W |
| `voltage` | `0x09ed` | V |
| `energy` | `0x0a0c` | kWh |
| `operating_time` | `0x09dc` | s |
| `setpoint` | `0x0079` | % |
| `batch_size` | | parameters per request (see [Polling](#polling)), diagnostic |

For anything else, leave out `type` and give `parameter:` (hex id from [docs/PROTOCOL.md](docs/PROTOCOL.md)). The value is (raw − `offset`) / `divisor`, after an optional `value_mask`. A `text_sensor` with `parameter:` publishes text values such as `0x0f02`, the device name. With `format: version` it shows an integer the way the app shows the software version (`0x0b44`): 10400 becomes `01.04.00`.

Not every pump has every parameter. The component logs a refused parameter and skips it until the next connection.

The `text_sensor` with `type: status` reports *Disconnected*, *Connecting*,
*Handshake*, *PIN needed*, *Checking PIN*, *Connected* or *Stopped: reason*.

While there is no connection, sensors, numbers, selects and binary sensors show *unknown*. Switches keep their last state, because Home Assistant has no unknown state for ESPHome switches; use the status to tell.

### Settings

These entities write to the pump with the same requests as the Wilo-Assistant app and then show the value the pump reads back. **Writing has only been tried against the app and the [simulator](tools/simulator/README.md), not a real pump.**

```yaml
number:
  - platform: wilo_ble
    type: setpoint
    name: Setpoint           # m; scale and limits come from the pump for the active mode
  - platform: wilo_ble
    type: floor_area         # also: radiators, setpoint_multiplier
    name: Heated floor area
switch:
  - platform: wilo_ble
    type: pump               # also: night_setback, pressure_independent_valves
    name: Pump
select:
  - platform: wilo_ble
    type: control_mode
    name: Control mode
  - platform: wilo_ble
    type: speed_step         # speed I, II or III of constant speed mode
    name: Speed step
button:
  - platform: wilo_ble
    type: reset_energy       # also: air_venting, manual_restart
    name: Reset energy meter
binary_sensor:
  - platform: wilo_ble
    type: air_venting        # also: manual_restart
    name: Air venting running
sensor:
  - platform: wilo_ble
    type: maintenance_remaining_time
    name: Air venting or restart, time left
```

| Entity | `type` | Parameter |
| --- | --- | --- |
| `number` | `setpoint` | `0x0079` in m. The scale (`0x06f7`) and limits (`0x06f5`, `0x06f6`) are read from the pump for the active control mode, as the app does. `max_head` sets a fixed scale instead |
| `number` | `radiators`, `floor_area`, `setpoint_multiplier` | `0xdf04`, `0xdf05` (m²) and `0xdf06` (%, 80–170 like the app's slider): the settings of the radiator and floor heating modes. Radiators and floor area take their limits from the pump (`0xdf00`–`0xdf03`) |
| `switch` | `pump`, `night_setback`, `pressure_independent_valves` | `0x0669`, `0x025a`, `0x0191`, written as 1 and 0 |
| `select` | `control_mode` | `0x0001` and `0x0bc6`, with the modes the app offers for the pump type: radiators, floor heating, Δp-c, Δp-v, Dynamic Adapt plus and constant speed. Set `pump_variant: pico_z` for a Stratos PICO-Z, which offers constant temperature, Δp-c and constant speed instead |
| `select` | `speed_step` | Speed I, II or III: one of the speeds listed in `0x06e7`, written to `0x0079` with index 27 |
| `button` | `reset_energy`, `air_venting`, `manual_restart` | `0x0a22` written as 0; `0x0605` and `0x05c9` written as 1, which starts air venting (10 minutes) or the manual restart |
| `binary_sensor` | `fault` | `0x0c8b`: on while the pump reports a warning or an error |
| `text_sensor` | `fault` | `0x0c8b` and `0x0c8c`: what is wrong, with the code the pump shows on its display, such as *E010 rotor blocked (error)*; *OK* if nothing is |
| `binary_sensor` | `air_venting`, `manual_restart` | `0x060f` and `0x05d3`: on while the action runs |
| `sensor` | `maintenance_remaining_time` | `0x060a`: seconds left of air venting or the manual restart |

Home Assistant reads the minimum and maximum of a number when it connects to the device, so limits read from the pump reach it after the next reconnect.

For other parameters leave out `type`: a `number` takes `parameter`, `min_value`, `max_value` and optionally `offset`, `divisor` and `step`; a `switch` takes `parameter` and optionally `on_value`/`off_value`; a `button` takes `parameter` and `value`; a `binary_sensor` takes `parameter` and optionally `on_value`. A `sensor`, `number`, `switch` or `binary_sensor` also takes `index`, for settings the pump keeps per control function, such as the minimum flow `0x029a` with index 25. Writing with an index follows the app's code and has not been seen on the air yet. Only write a parameter whose meaning you know from [docs/PROTOCOL.md](docs/PROTOCOL.md).

### Actions

For automations; the connection switch and the PIN entity cover the same ground in the UI.

- `wilo_ble.send_pin: {id: wilo, pin: 1234}` — templatable. Only while the pump is waiting for a PIN.
- `wilo_ble.connect: wilo` — allow connecting again after a stop, and try a refused `pin` once more.
- `wilo_ble.disconnect: wilo` — disconnect and stay disconnected.

## Development

The protocol codec and session logic are plain C++ and tested on the host:

```bash
cmake -S tests -B build && cmake --build build -j && ctest --test-dir build --output-on-failure
```

[tools/simulator](tools/simulator/README.md) pretends to be a pump over Bluetooth. Use it to compare the Wilo-Assistant app with the protocol notes, or to try the component without a pump.

## Scope and safety

This project only implements the documented data protocol for interoperability
with a device you own. It does not bypass the pump's PIN or pairing, and it
does not use the module's wired slot, which is mains-referenced and not
isolated.
