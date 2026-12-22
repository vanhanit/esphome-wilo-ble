"""Data points of the simulated pump, loaded from a TOML file."""

from __future__ import annotations

import math
import time
import tomllib
from dataclasses import dataclass
from pathlib import Path

from .model import Inputs, Model
from .protocol import Raw

DEFAULT_FILE = Path(__file__).with_name("stratos_pico_plus.toml")


@dataclass
class DataPoint:
    key: str
    name: str
    value: object
    offset: int = 0
    divisor: float = 1
    wave: float = 0
    counter: bool = False
    live: str = ""

    def raw(self, seconds: float):
        """The value as the pump would send it."""
        if isinstance(self.value, (str, bytes, list, Raw)):
            return self.value
        value = self.value
        if self.wave:
            value += self.wave * math.sin(seconds / 20)
        if self.counter:
            value += seconds
        return self.encode(value)

    def encode(self, value: float) -> int:
        return max(0, round(value * self.divisor) + self.offset)


class Pump:
    def __init__(self, path: Path = DEFAULT_FILE) -> None:
        self.path = Path(path)
        self.started = time.monotonic()
        self.written: dict[str, object] = {}
        self.points: dict[str, DataPoint] = {}
        self._stamp: tuple[int, int] | None = None
        self.device: dict = {}
        self.model: Model | None = None
        # Running actions: name -> (end time, duration), see ACTIONS.
        self.actions: dict[str, float] = {}
        self.reload()

    def reload(self) -> bool:
        """Load the file again if it changed, so values can be edited while the app is connected."""
        # Size as well as time: two saves within one timestamp tick still differ in size.
        stat = self.path.stat()
        stamp = (stat.st_mtime_ns, stat.st_size)
        if stamp == self._stamp:
            return False
        points, device, settings = load(self.path)
        model = Model()
        model.configure(settings)
        if self.model is None:
            # The counters start from the values in the file and keep counting after reloads.
            for name in ("energy_total", "energy_since_reset", "operating_time"):
                point = next((p for p in points.values() if p.live == name), None)
                if point is not None and isinstance(point.value, (int, float)):
                    setattr(model, name, point.value)
        else:
            for name in ("energy_total", "energy_since_reset", "operating_time", "_last", "_random"):
                setattr(model, name, getattr(self.model, name))
        # Only replace the old values once the whole file is known to be good.
        self.points, self.device, self.model, self._stamp = points, device, model, stamp
        return True

    @staticmethod
    def key(data_point: int, index: int | None = None) -> str:
        return f"{data_point:04x}" + (f"/{index:x}" if index is not None else "")

    def name(self, key: str) -> str:
        point = self.points.get(key)
        return point.name if point else "unknown"

    def read(self, key: str):
        """Raw value, or None if the pump does not have the data point."""
        if key in self.written:
            return self.written[key]
        point = self.points.get(key)
        if point is None:
            return None
        seconds = time.monotonic() - self.started
        for trigger, (status, _) in ACTIONS.items():
            if key in (status, REMAINING_TIME):
                left = max(0.0, self.actions.get(trigger, 0.0) - seconds)
                if key == status:
                    return 1 if left > 0 else 0
                if left > 0:
                    return round(left)
        if key == REMAINING_TIME:
            return 0
        if point.live:
            return point.encode(self.live(seconds)[point.live])
        return point.raw(seconds)

    def live(self, seconds: float) -> dict[str, float]:
        """Values of the pump model, from what the app has set."""
        state = self.model.advance(self.inputs(), seconds)
        return {
            "head": state.head,
            "flow": state.flow,
            "speed": state.speed,
            "power": state.power,
            "energy_total": self.model.energy_total,
            "energy_since_reset": self.model.energy_since_reset,
            "operating_time": self.model.operating_time,
        }

    def inputs(self) -> Inputs:
        def number(key: str, default: int) -> int:
            value = self.read(key)
            return value if isinstance(value, int) else default

        speed = self.read("0079/1b")  # speed mode keeps its own setpoint under CFID 27
        return Inputs(
            speed=speed if isinstance(speed, int) and speed > 0 else None,
            setpoint=number("0079", 0) / 16384,
            mode=number("0001", 8),
            on=number("0669", 1) == 1,
            override=number("066a", 0),
            night_setback=number("025a", 0) == 1,
        )

    def write(self, key: str, raw) -> bool:
        if key not in self.points:
            return False
        self.written[key] = raw
        if key in ACTIONS:
            _, duration = ACTIONS[key]
            now = time.monotonic() - self.started
            self.actions[key] = now + duration if raw else 0.0
        if key == "0a22":
            # The Maintenance screen resets the energy meter this way.
            self.model.energy_since_reset = 0.0
        return True


# Buttons on the Maintenance screen: written data point -> (status data point, seconds).
# The app reads the remaining time from 060a for both. Status 1 while running is a guess.
ACTIONS = {"0605": ("060f", 600), "05c9": ("05d3", 37)}
REMAINING_TIME = "060a"


def load(path: Path) -> tuple[dict[str, DataPoint], dict]:
    with open(path, "rb") as file:
        config = tomllib.load(file)
    points = {}
    for key, entry in config["data_points"].items():
        head, _, index = key.partition("/")
        key = f"{int(head, 16):04x}" + (f"/{int(index, 16):x}" if index else "")
        entry = dict(entry)
        if "cbor" in entry:
            entry["value"] = Raw(bytes.fromhex(entry.pop("cbor")))
        points[key] = DataPoint(key, **entry)
    return points, config.get("device", {}), config.get("model", {})
