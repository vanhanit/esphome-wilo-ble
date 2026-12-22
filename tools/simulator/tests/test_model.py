"""Pump model: live values follow what the app writes. Run: python -m unittest discover -s tests"""

import unittest

from wilo_sim.model import Inputs, Model
from wilo_sim.pump import Pump


def head(pump: Pump) -> float:
    return pump.read("08fd") / 1024


class ModelTest(unittest.TestCase):
    def test_pressure_control_holds_the_setpoint(self):
        model = Model(noise=0)
        for seconds in (0, 50, 200):
            self.assertAlmostEqual(model.state(Inputs(0.5), seconds).head, 3.0, places=6)

    def test_flow_changes_as_valves_move(self):
        model = Model(noise=0)
        flows = {round(model.state(Inputs(0.5), seconds).flow, 3) for seconds in range(0, 300, 30)}
        self.assertGreater(len(flows), 5)

    def test_off_and_overrides(self):
        model = Model(noise=0)
        self.assertEqual(model.state(Inputs(0.5, on=False), 0).speed, 0)
        self.assertEqual(model.state(Inputs(0.5, override=1), 0).power, 0)
        self.assertEqual(model.state(Inputs(0.5, override=3), 0).speed, model.max_speed)
        self.assertEqual(model.state(Inputs(0.5, override=2), 0).speed, model.min_speed)

    def test_counters_grow_only_while_running(self):
        model = Model(noise=0)
        model.advance(Inputs(0.5), 0)
        model.advance(Inputs(0.5), 3600)
        self.assertGreater(model.energy_total, 0.005)
        self.assertEqual(model.operating_time, 3600)
        model.advance(Inputs(0.5, on=False), 7200)
        self.assertEqual(model.operating_time, 3600)


class PumpTest(unittest.TestCase):
    def test_setpoint_write_moves_the_head(self):
        pump = Pump()
        pump.model.noise = 0
        pump.write("0079", round(4.5 / 6 * 16384))
        self.assertAlmostEqual(head(pump), 4.5, delta=0.01)

    def test_energy_reset(self):
        pump = Pump()
        self.assertGreater(pump.read("0a23"), 0)
        pump.write("0a22", 0)
        self.assertLess(pump.read("0a23"), 2)
        self.assertGreater(pump.read("0a0c"), 100 * 128)

    def test_venting_runs_for_ten_minutes(self):
        pump = Pump()
        self.assertEqual(pump.read("060f"), 0)
        pump.write("0605", 1)
        self.assertEqual(pump.read("060f"), 1)
        self.assertAlmostEqual(pump.read("060a"), 600, delta=1)
        pump.write("0605", 0)
        self.assertEqual(pump.read("060f"), 0)
        self.assertEqual(pump.read("060a"), 0)

    def test_speed_mode_uses_its_own_setpoint(self):
        pump = Pump()
        pump.model.noise = 0
        pump.write("0001", 1)
        pump.write("0079/1b", 2000)
        self.assertAlmostEqual((pump.read("09d9") - 0x8000) / 2, 2000, delta=1)

    def test_counters_survive_a_reload(self):
        pump = Pump()
        pump.model.energy_total = 500
        pump._stamp = None
        self.assertTrue(pump.reload())
        self.assertEqual(pump.model.energy_total, 500)


if __name__ == "__main__":
    unittest.main()
