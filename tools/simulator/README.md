# Pump simulator

Pretends to be a Stratos PICO plus with the Wilo-Smart Connect module BT. Connect the Wilo-Assistant app or the ESPHome component to it and compare what they send with [docs/PROTOCOL.md](../../docs/PROTOCOL.md).

> It is built from the same analysis as the component. If the app works with it, the analysis matches the app. It does not prove that a real pump behaves the same.

## What you need

- A computer with a Bluetooth LE adapter. The simulator takes over the adapter while it runs, so a cheap USB dongle is easiest.
- Python 3.11 or newer.

```bash
cd tools/simulator
python3 -m venv .venv && . .venv/bin/activate
pip install -r requirements.txt
```

## Run it

On Linux, for example a Raspberry Pi with its built-in adapter:

```bash
sudo systemctl stop bluetooth
sudo hciconfig hci0 down
sudo .venv/bin/python -m wilo_sim hci-socket:0 --log session.log
```

Start the normal Bluetooth service again afterwards with `sudo systemctl start bluetooth`.

With a USB dongle on any system, use `usb:0`. On Windows the dongle needs the WinUSB driver. See [Bumble's list of adapters](https://google.github.io/bumble/transports/index.html) for other options, such as an ESP32 as adapter.

Then open the app and scan. The pump shows up as *Stratos PICO 0067*. The PIN that a real pump would show on its display is printed in the terminal.

Stop with Ctrl+C. The summary lists:

- data points the app asked for that the simulator does not know
- values the app wrote
- everything that differs from `docs/PROTOCOL.md`

## Options

| Option | Use |
| --- | --- |
| `--pin 1234` | Always the same PIN, like Dynamic PIN off. Without it, each connection gets a new PIN. |
| `--encrypt` | Refuse credits until the client has paired over Bluetooth. |
| `--max-multi-read 12` | Leave multi-reads with more than 12 IDs unanswered, like a module with a small buffer, to test how a client finds the limit. |
| `--lose-every 20` | Lose every 20th answer. The client should carry on without asking for fewer values. |
| `--no-session-replies` | Answer only the authentication part of the handshake. |
| `--pause-every 50` | After every 50th answer, report no credits for 2 s. A request in that time is listed as a difference. |
| `--encrypt-data` | Drop requests until the client has paired. |
| `--no-credits` | Answer even without credits, to see if flow control is the problem. |
| `--pump FILE` | Use your own data points. |
| `--address` | Another Bluetooth address, if the phone remembers the old one. |

## Change the pump's values

Edit [wilo_sim/stratos_pico_plus.toml](wilo_sim/stratos_pico_plus.toml) while the simulator runs. The next read uses the new value. Head, flow, speed, power, energy and running time come from a small pump model instead (`live = ...` in the file). They react to what the app changes: the setpoint, the control mode, pump on/off, the override mode (min, max, motor off) and night setback. Flow drifts as if radiator valves open and close, every read adds a little noise, and resetting the energy meter in the app sets the energy since reset to zero. Energy and running time count 60 times faster than real time (`counter_speed` under `[model]`), so the app shows them change. To check a scale with a fixed value, remove `live` from the entry and set `value`.

Values marked as a guess are not known from a real pump. Unknown data points get a 4.04 answer.

## Test the ESPHome component

Use `F0:5E:11:0C:0A:01` as `mac_address`. The component has to connect to a random address, which `ble_client` supports.

## Tests

They need no Bluetooth adapter; the client and the simulator meet on a virtual radio.

```bash
PYTHONPATH=. python -m unittest discover -s tests
```

## Moving on to a real pump

Home Assistant keeps the simulated values in the history and long-term statistics of the same entities, with energy counted 60 times too fast. Before connecting to a real pump, delete the statistics of these entities and purge their history.
