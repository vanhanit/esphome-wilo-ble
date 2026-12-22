"""The whole simulator over a virtual radio, with a client that does what the app does."""

import asyncio
import unittest
import unittest.mock

from bumble.controller import Controller
from bumble.core import AdvertisingData, ProtocolError
from bumble.device import Device, Peer
from bumble.hci import Address
from bumble.host import Host
from bumble.link import LocalLink
from bumble.transport.common import AsyncPipeSink

from wilo_sim.ble import Simulator, wilo_uuid
from wilo_sim.module import Faults, PinPolicy
from wilo_sim.pump import Pump

from test_module import READ_HEAD

ADDRESS = "F0:5E:11:0C:0A:01"


class TestBle(unittest.IsolatedAsyncioTestCase):
    async def connect(self, **options):
        self.lines = []
        link = LocalLink()
        # The simulator talks HCI to its controller, as it does with a real adapter.
        controller = Controller("module", link=link)
        host_side = _Pipe()
        controller.host = host_side
        self.simulator = Simulator(Pump(), PinPolicy(1234), self.lines.append, **options)
        await self.simulator.start(host_side, AsyncPipeSink(controller), ADDRESS)

        self.phone = Device("phone", address=Address("F1:F2:F3:F4:F5:F6"))
        self.phone.host = Host()
        phone_controller = Controller("phone", link=link)
        self.phone.host.controller = phone_controller
        self.phone.host.set_packet_sink(AsyncPipeSink(phone_controller))
        phone_controller.host = self.phone.host
        await self.phone.power_on()

        found = asyncio.get_running_loop().create_future()
        self.phone.on("advertisement", lambda a: found.done() or found.set_result(a))
        await self.phone.start_scanning(active=True)
        self.advertisement = await asyncio.wait_for(found, 5)
        await self.phone.stop_scanning()

        self.connection = await self.phone.connect(Address(ADDRESS))
        self.peer = Peer(self.connection)
        await self.peer.request_mtu(512)
        await self.peer.discover_all()
        get = lambda number: self.peer.get_characteristics_by_uuid(wilo_uuid(number))[0]
        self.data, self.notify, self.credits = get(2), get(3), get(5)
        self.received = asyncio.Queue()
        await self.peer.subscribe(self.notify, self.received.put_nowait)

    async def exchange(self, text: str) -> str:
        await self.data.write_value(bytes.fromhex(text), with_response=False)
        answer = await asyncio.wait_for(self.received.get(), 5)
        await self.credits.write_value(b"\x18", with_response=True)
        return bytes(answer).hex()

    async def test_like_the_app(self):
        await self.connect()
        maker = self.advertisement.data.get(AdvertisingData.MANUFACTURER_SPECIFIC_DATA, raw=True)
        self.assertEqual(maker[:2], b"\x8c\x01")
        self.assertEqual(maker[-6:], bytes.fromhex("050701000000"))  # pump type Pico
        for credit in (b"\x18", b"\x00", b"\x18"):
            await self.credits.write_value(credit, with_response=True)
        self.assertEqual(await self.exchange("0103010001"), "0103030002b400")
        self.assertEqual(await self.exchange("0103010003"), "01030300040000")
        self.assertEqual(await self.exchange("0103010005"), "010302000613")
        self.assertEqual(await self.exchange("0503010001"), "050302000205")
        self.assertEqual(await self.exchange("0503030003d204"), "0503010004")
        self.assertTrue((await self.exchange(READ_HEAD.hex()))[8:].startswith("6245000108fdc13ce106e7002113ff19"))
        self.assertEqual(self.simulator.report.differences, {})

        # The next connection starts over and needs the PIN again.
        await self.connection.disconnect()
        await asyncio.sleep(0.1)
        self.connection = await self.phone.connect(Address(ADDRESS))
        await asyncio.sleep(0.1)
        self.assertFalse(self.simulator.session.authenticated)

    async def test_encryption(self):
        await self.connect(require_encryption=True)
        with self.assertRaises(ProtocolError):
            await self.credits.write_value(b"\x18", with_response=True)
        await self.connection.pair()
        await self.credits.write_value(b"\x18", with_response=True)
        self.assertEqual(await self.exchange("0103010001"), "0103030002b400")


    async def test_encrypted_data(self):
        await self.connect(encrypt_data=True)
        await self.credits.write_value(b"\x18", with_response=True)
        # Without response there is no error either: the write just has no effect.
        await self.data.write_value(bytes.fromhex("0103010001"), with_response=False)
        await asyncio.sleep(0.1)
        self.assertTrue(self.received.empty())
        await self.connection.pair()
        self.assertEqual(await self.exchange("0103010001"), "0103030002b400")

    async def test_pause(self):
        with unittest.mock.patch("wilo_sim.ble.PAUSE_SECONDS", 0.2):
            await self.connect(faults=Faults(pause_every=1))
            values = asyncio.Queue()
            await self.peer.subscribe(self.peer.get_characteristics_by_uuid(wilo_uuid(4))[0], values.put_nowait)
            await self.credits.write_value(b"\x18", with_response=True)
            await self.exchange("0503010001")
            await self.exchange("0503030003d204")
            await self.exchange(READ_HEAD.hex())
            self.assertEqual([bytes(await asyncio.wait_for(values.get(), 5)) for _ in range(2)], [b"\x00", b"\x18"])


class _Pipe:
    """Packet source for the simulator's host, fed by the virtual controller."""

    def __init__(self):
        self.sink = None

    def set_packet_sink(self, sink):
        self.sink = sink

    def on_packet(self, packet):
        asyncio.get_running_loop().call_soon(self.sink.on_packet, packet)


if __name__ == "__main__":
    unittest.main()
