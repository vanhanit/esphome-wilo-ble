"""A small hydraulic model, so the live values react to what the app changes.

The pump curve is H = max_head * (n / max_speed)^2 - k * Q^2, with k chosen so the
curve at full speed reaches zero head at max_flow. The heating system is H = c * Q^2,
where c drifts slowly as thermostatic valves open and close. The numbers are plausible
for a small circulator; they are not taken from a real pump.
"""

from __future__ import annotations

import math
import random
from dataclasses import dataclass, field

# Basic control modes (data point 0001) and override modes (066a), see docs/PROTOCOL.md.
SPEED_N = 1
OVERRIDE_MOTOR_OFF, OVERRIDE_MIN, OVERRIDE_MAX = 1, 2, 3
RHO_G = 1000 * 9.81


@dataclass
class Inputs:
    """What the app can change: setpoint as a fraction 0..1, and the switches."""

    setpoint: float
    mode: int = 8
    on: bool = True
    override: int = 0
    night_setback: bool = False
    speed: float | None = None  # rpm, the setpoint in speed mode


@dataclass
class State:
    head: float = 0.0  # m
    flow: float = 0.0  # m3/h
    speed: float = 0.0  # rpm
    power: float = 0.0  # W


@dataclass
class Model:
    max_head: float = 6.0
    max_flow: float = 4.0
    max_speed: float = 4300.0
    min_speed: float = 800.0
    system: float = 8.6  # c in H = c * Q^2 when the valves are half open
    efficiency: float = 0.35
    idle_power: float = 2.0
    noise: float = 0.01
    counter_speed: float = 1.0  # energy and running time count this many times faster
    # Counters, carried across file reloads.
    energy_total: float = 0.0  # kWh
    energy_since_reset: float = 0.0  # kWh
    operating_time: float = 0.0  # s
    _last: float | None = field(default=None, repr=False)
    _random: random.Random = field(default_factory=lambda: random.Random(1), repr=False)

    def configure(self, settings: dict) -> None:
        for name, value in settings.items():
            if name.startswith("_") or not hasattr(self, name) or name.startswith("energy") or name == "operating_time":
                raise KeyError(f"unknown model setting {name!r}")
            setattr(self, name, float(value))

    def system_curve(self, seconds: float) -> float:
        """Valves drift on two time scales, like rooms reaching temperature at different times."""
        return self.system * (1 + 0.35 * math.sin(seconds / 97) + 0.15 * math.sin(seconds / 23))

    def state(self, inputs: Inputs, seconds: float) -> State:
        if not inputs.on or inputs.override == OVERRIDE_MOTOR_OFF:
            return State()
        c = self.system_curve(seconds)
        k = self.max_head / self.max_flow**2
        setpoint = min(max(inputs.setpoint, 0.0), 1.0)
        if inputs.override == OVERRIDE_MAX:
            speed = self.max_speed
        elif inputs.override == OVERRIDE_MIN or inputs.night_setback and math.sin(seconds / 300) > 0.5:
            speed = self.min_speed
        elif inputs.mode == SPEED_N:
            speed = inputs.speed if inputs.speed is not None else self.min_speed + setpoint * (self.max_speed - self.min_speed)
        else:
            # Pressure control: aim for the setpoint head; delta-p v and the adaptive
            # modes lower it when the valves close.
            head = setpoint * self.max_head
            if inputs.mode != 8:
                head *= 0.5 + 0.5 * self.system / c
            speed = self.max_speed * math.sqrt(head * (1 + k / c) / self.max_head)
        speed = min(max(speed, self.min_speed), self.max_speed)
        flow = speed / self.max_speed * math.sqrt(self.max_head / (c + k))
        head = c * flow**2
        hydraulic = RHO_G * flow / 3600 * head
        power = hydraulic / self.efficiency + self.idle_power
        jitter = lambda: 1 + self._random.gauss(0, self.noise)  # noqa: E731
        return State(head * jitter(), flow * jitter(), speed * jitter(), power * jitter())

    def advance(self, inputs: Inputs, seconds: float) -> State:
        """State now, after adding the energy and running time since the last call."""
        state = self.state(inputs, seconds)
        if self._last is not None and seconds > self._last:
            step = (seconds - self._last) * self.counter_speed
            kwh = state.power * step / 3_600_000
            self.energy_total += kwh
            self.energy_since_reset += kwh
            if state.speed > 0:
                self.operating_time += step
        self._last = seconds
        return state
