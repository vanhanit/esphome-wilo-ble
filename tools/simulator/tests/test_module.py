"""Protocol and session behaviour without Bluetooth. Run: python -m unittest discover -s tests"""

import shutil
import tempfile
import unittest
from pathlib import Path

from wilo_sim import protocol as p
from wilo_sim.module import Faults, PinPolicy, Session
from wilo_sim.pump import DEFAULT_FILE, Pump

# Same example as in docs/PROTOCOL.md and tests/test_protocol.cpp.
READ_HEAD = bytes.fromhex("1f03170042010001 08fd b430386664 113ce106e7132100ff 1908fd")


class Harness:
    def __init__(self, pin=1234, **kwargs):
        self.sent, self.lines = [], []
        self.pin = PinPolicy(pin)
        self.pump = Pump()
        self.session = Session(self.pump, self.pin, self.sent.append, self.lines.append, **kwargs)

    def last(self):
        return self.sent[-1]

    def log_in(self):
        self.session.on_credits(b"\x18")
        self.session.on_data(bytes.fromhex("0503010001"))
        self.session.on_data(bytes.fromhex("0503030003d204"))
        assert self.session.authenticated


class TestProtocol(unittest.TestCase):
    def test_cbor_round_trip(self):
        for value in (0, 23, 24, 255, 256, 0x801C02A6, 2**40, -1, -500, "Stratos", b"ab", [1, "a"], {1: 2}, True, None):
            data = p.cbor_encode(value)
            self.assertEqual(p.cbor_decode(data), (value, len(data)))

    def test_cbor_rejects_malformed(self):
        for text in ("19 08", "75 41", "9f 01 ff", "61 ff", "a1 80 01", "81" * 20):
            with self.assertRaises(p.ProtocolError):
                p.cbor_decode(bytes.fromhex(text))

    def test_segments(self):
        message = bytes(range(256)) * 2
        assembler = p.Assembler()
        frames = p.encode_frames(p.CHANNEL_DATA, message, 100)
        self.assertEqual([f[1] for f in frames], [2, 0, 0, 0, 0, 1])
        self.assertTrue(all(len(f) <= 100 for f in frames))
        results = [assembler.feed(f) for f in frames]
        self.assertEqual(results[:-1], [None] * 5)
        self.assertEqual(results[-1], (p.CHANNEL_DATA, message))

    def test_request_with_index(self):
        request = p.parse_request(bytes.fromhex("43010002 03a001 b430336130 026931 113ce106e7132100ff 1903a0"))
        self.assertEqual((request.data_point, request.index, request.path), (0x03A0, 1, ["03a0", "i1"]))
        self.assertEqual(request.differences, [])

    def test_request_with_index_from_the_component(self):
        # Bytes the ESPHome component sends to read the speed step of constant speed.
        request = p.parse_request(bytes.fromhex("43010001 00791b b430303739 03693142 113ce106e7132100ff 1879"))
        self.assertEqual((request.data_point, request.index, request.path), (0x0079, 27, ["0079", "i1B"]))
        self.assertEqual(request.differences, [])


class TestSession(unittest.TestCase):
    def test_handshake_matches_capture(self):
        h = Harness()
        h.session.on_credits(b"\x18")
        for data in ("0103010001", "0103010003", "0103010005", "0503010001"):
            h.session.on_data(bytes.fromhex(data))
        self.assertEqual([s.hex() for s in h.sent], ["0103030002b400", "01030300040000", "010302000613", "050302000205"])
        self.assertIn("PUMP DISPLAY: PIN 1234", h.lines)

    def test_nothing_is_sent_without_credits(self):
        h = Harness()
        h.session.on_data(bytes.fromhex("0103010001"))
        self.assertEqual(h.sent, [])
        h.session.on_credits(b"\x01")
        self.assertEqual(len(h.sent), 1)

    def test_missing_session_replies(self):
        h = Harness(faults=Faults(no_session_replies=True))
        h.session.on_credits(b"\x18")
        for data in ("0103010001", "0103010003", "0103010005", "0503010001"):
            h.session.on_data(bytes.fromhex(data))
        self.assertEqual([s.hex() for s in h.sent], ["050302000205"])

    def test_lost_answers_and_pauses(self):
        pauses = []
        h = Harness(faults=Faults(lose_every=3, pause_every=2), pause=lambda: pauses.append(1))
        h.log_in()
        before = len(h.sent)
        for _ in range(6):
            h.session.on_data(READ_HEAD)
        self.assertEqual((len(h.sent) - before, len(pauses)), (4, 3))
        h.session.paused = True
        h.session.on_data(READ_HEAD)
        self.assertEqual(h.session.report.differences["request while the module reported no credits"], 1)

    def test_read(self):
        h = Harness()
        h.log_in()
        h.session.on_data(READ_HEAD)
        payload = h.last()[4:]
        self.assertTrue(payload.startswith(bytes.fromhex("62450001 08fd c13ce106e7002113ff 19")))
        raw, _ = p.cbor_decode(payload[15:])
        self.assertAlmostEqual(raw / 1024, 2.2, delta=0.3)
        self.assertEqual(h.session.report.differences, {})

    def test_unknown_data_point(self):
        h = Harness()
        h.log_in()
        h.session.on_data(READ_HEAD.replace(b"\x08\xfd", b"\xe2\x49").replace(b"08fd", b"e249"))
        self.assertEqual(h.last()[4:10], bytes.fromhex("62840001e249"))
        self.assertEqual(h.session.report.unknown_reads, {"e249": 1})

    def test_multi_read(self):
        h = Harness()
        h.log_in()
        body = p.cbor_encode([0x08C5, 0xE249, 0x0681])
        request = bytes.fromhex("42030172f000b466303030") + p.REQUEST_OPTIONS + body
        h.session.on_data(p.encode_frames(p.CHANNEL_DATA, request)[0])
        payload = h.last()[4:]
        self.assertTrue(payload.startswith(bytes.fromhex("62440172f000c13ce106e7002113ff")))
        self.assertEqual(p.cbor_decode(payload[15:])[0], {0x08C5: 1, 0x0681: 9})

    def test_multi_read_above_the_limit_is_not_answered(self):
        h = Harness()
        h.session.faults.max_multi_read = 2
        h.log_in()
        before = len(h.sent)
        body = p.cbor_encode([0x08C5, 0xE249, 0x0681])
        request = bytes.fromhex("42030172f000b466303030") + p.REQUEST_OPTIONS + body
        h.session.on_data(p.encode_frames(p.CHANNEL_DATA, request)[0])
        self.assertEqual(len(h.sent), before)

    def test_write_is_kept(self):
        h = Harness()
        h.log_in()
        request = bytes.fromhex("420300050079b430303739") + p.REQUEST_OPTIONS + p.cbor_encode(8192)
        h.session.on_data(p.encode_frames(p.CHANNEL_DATA, request)[0])
        self.assertEqual(h.last()[5], p.CHANGED)
        self.assertEqual(h.pump.read("0079"), 8192)

    def test_requests_need_the_pin(self):
        h = Harness()
        h.session.on_credits(b"\x18")
        h.session.on_data(READ_HEAD)
        self.assertEqual(h.last()[5], p.UNAUTHORIZED)

    def test_wrong_pins_block(self):
        h = Harness()
        h.session.on_credits(b"\x18")
        for _ in range(5):
            h.session.on_data(bytes.fromhex("05030300030000"))
            self.assertEqual(h.last(), bytes.fromhex("0503010005"))
        h.session.on_data(bytes.fromhex("05030300030000"))
        self.assertEqual(h.last(), bytes.fromhex("0503010006"))
        # Also for the right PIN, and on the next connection.
        h.session.on_data(bytes.fromhex("0503030003d204"))
        self.assertEqual(h.last(), bytes.fromhex("0503010006"))
        h.session.on_data(bytes.fromhex("0503010001"))
        self.assertEqual(h.last(), bytes.fromhex("0503010006"))

    def test_uppercase_path_from_the_app_is_accepted(self):
        h = Harness()
        h.log_in()
        # Bytes sent by Wilo-Assistant 4.16.48 to the simulator.
        h.session.on_data(bytes.fromhex("1f031700420100010b44b4304234341 13ce106e7132100ff190b44".replace(" ", "")))
        self.assertEqual(len(h.session.report.differences), 0)
        self.assertEqual(h.last()[5], p.CONTENT)

    def test_differences_are_reported(self):
        h = Harness()
        h.log_in()
        h.session.on_data(b"\x07\x03\x00\x00")
        h.session.on_data(READ_HEAD.replace(b"\xe7\x13", b"\xe7\x14"))
        self.assertEqual(len(h.session.report.differences), 2)
        self.assertEqual(h.last()[5], p.CONTENT)  # still answered

    def test_values_can_be_edited_while_running(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "pump.toml"
            shutil.copy(DEFAULT_FILE, path)
            pump = Pump(path)
            self.assertFalse(pump.reload())
            path.write_text('[data_points]\n0f02 = { name = "n", value = "New" }\n')
            self.assertTrue(pump.reload())
            self.assertEqual(pump.read("0f02"), "New")


if __name__ == "__main__":
    unittest.main()
