"""The module as a Bluetooth LE peripheral."""

from __future__ import annotations

import asyncio
from typing import Callable

from bumble.core import UUID, AdvertisingData
from bumble.device import Connection, Device, DeviceConfiguration
from bumble.gatt import Characteristic, CharacteristicValue, Service
from bumble.hci import Address

from .module import CREDITS, Faults, PinPolicy, Report, Session
from .pump import Pump

# The app only lists devices with this company ID in their manufacturer data.
COMPANY_ID = 0x018C
PAUSE_SECONDS = 2.0


def wilo_uuid(number: int) -> UUID:
    return UUID(f"{number:08x}-0000-1000-8000-0023f5000001")


def manufacturer_data(device: dict) -> bytes:
    """Fields as the app reads them: length including the type, type, value (little-endian)."""

    def number(kind: int, value: int) -> bytes:
        return bytes([5, kind]) + value.to_bytes(4, "little")

    return (
        COMPANY_ID.to_bytes(2, "little")
        + number(0x01, device.get("wcid", 1))
        + bytes([3, 0x02, 0x00, device.get("status", 0)])
        + number(0x03, device.get("article", 0))
        + number(0x07, device.get("pump_type", 1))
    )


class Simulator:
    def __init__(
        self,
        pump: Pump,
        pin: PinPolicy,
        log: Callable[[str], None],
        use_credits: bool = True,
        require_encryption: bool = False,
        faults: Faults | None = None,
        encrypt_data: bool = False,
    ) -> None:
        self.pump, self.pin, self.log = pump, pin, log
        self.faults = faults or Faults()
        self.encrypt_data = encrypt_data
        self.use_credits = use_credits
        self.require_encryption = require_encryption
        self.report = Report()
        self.session: Session | None = None
        self.connection: Connection | None = None
        self.device: Device | None = None
        self._outgoing: asyncio.Queue = asyncio.Queue()
        self._sender: asyncio.Task | None = None

    def _service(self) -> list[Service]:
        c = Characteristic
        writable, encrypted = c.Permissions.WRITEABLE, c.Permissions.WRITE_REQUIRES_ENCRYPTION
        self.to_module = c(
            wilo_uuid(2),
            c.Properties.WRITE | c.Properties.WRITE_WITHOUT_RESPONSE | c.Properties.NOTIFY,
            encrypted if self.encrypt_data else writable,
            CharacteristicValue(write=self._on_data),
        )
        self.from_module = c(wilo_uuid(3), c.Properties.NOTIFY, c.Permissions.READABLE, b"")
        self.credits_from_module = c(wilo_uuid(4), c.Properties.NOTIFY, c.Permissions.READABLE, b"")
        self.credits_to_module = c(
            wilo_uuid(5),
            c.Properties.WRITE | c.Properties.NOTIFY,
            encrypted if self.require_encryption else writable,
            CharacteristicValue(write=self._on_credits),
        )
        focus = c(wilo_uuid(0x11), c.Properties.WRITE, writable, CharacteristicValue(write=self._on_focus))
        serial = [self.to_module, self.from_module, self.credits_from_module, self.credits_to_module]
        return [Service(wilo_uuid(1), serial), Service(wilo_uuid(0x10), [focus])]

    async def start(self, source, sink, address: str) -> None:
        name = self.pump.device.get("name", "Wilo")
        config = DeviceConfiguration(name=name, address=Address(address))
        # Remember bonds, so a client can reconnect while the simulator runs.
        config.keystore = "MemoryKeyStore"
        self.device = Device.from_config_with_hci(config, source, sink)
        self.device.add_services(self._service())
        self.device.on("connection", self._on_connection)
        await self.device.power_on()
        await self._advertise()

    async def _advertise(self) -> None:
        flags = AdvertisingData.Flags.LE_GENERAL_DISCOVERABLE_MODE | AdvertisingData.Flags.BR_EDR_NOT_SUPPORTED
        advertisement = AdvertisingData(
            [
                (AdvertisingData.FLAGS, bytes([flags])),
                (AdvertisingData.MANUFACTURER_SPECIFIC_DATA, manufacturer_data(self.pump.device)),
            ]
        )
        name = self.pump.device.get("name", "Wilo").encode()[:29]
        response = AdvertisingData([(AdvertisingData.COMPLETE_LOCAL_NAME, name)])
        await self.device.start_advertising(
            advertising_data=bytes(advertisement), scan_response_data=bytes(response)
        )
        self.log(f"advertising as {name.decode()!r}, address {self.device.random_address}")

    def _on_connection(self, connection: Connection) -> None:
        self.log(f"connected: {connection.peer_address}")
        self.connection = connection
        self._outgoing = asyncio.Queue()
        self.session = Session(
            self.pump,
            self.pin,
            lambda data: self._notify(self.from_module, data),
            self.log,
            self.report,
            self.use_credits,
            max_frame=lambda: min(connection.att_mtu - 3, 244),
            faults=self.faults,
            pause=self._pause,
        )
        # Notifications go through a queue to keep their order.
        self._sender = asyncio.create_task(self._send_loop(connection, self._outgoing))
        connection.on("connection_att_mtu_update", lambda: self.log(f"MTU {connection.att_mtu}"))
        connection.on("pairing", lambda keys: self.log("paired"))
        connection.on("pairing_failure", lambda reason: self.log(f"pairing failed: {reason}"))
        connection.on(
            "connection_encryption_change",
            lambda: self.log("link encrypted" if connection.is_encrypted else "link not encrypted"),
        )
        connection.on("disconnection", self._on_disconnection)

    def _on_disconnection(self, reason: int) -> None:
        self.log(f"disconnected, reason {reason:#04x}")
        self.connection = self.session = None
        if self._sender:
            self._sender.cancel()
        asyncio.create_task(self._advertise())

    def _notify(self, characteristic: Characteristic, data: bytes) -> None:
        self._outgoing.put_nowait((characteristic, data))

    async def _send_loop(self, connection: Connection, queue: asyncio.Queue) -> None:
        while True:
            characteristic, data = await queue.get()
            self.log(f"-> {self._short(characteristic)}: {data.hex(' ')}")
            try:
                await self.device.notify_subscriber(connection, characteristic, data)
            except Exception as err:  # the link can drop at any time
                self.log(f"notification failed: {err!r}")

    @staticmethod
    def _short(characteristic: Characteristic) -> str:
        # Bumble stores UUIDs little-endian; the number is in the last four bytes.
        return f"{int.from_bytes(characteristic.uuid.to_bytes()[-4:], 'little'):04x}"

    def _on_data(self, connection: Connection, value: bytes) -> None:
        self.log(f"<- 0002: {bytes(value).hex(' ')}")
        if self.session:
            self.session.on_data(bytes(value))

    def _on_credits(self, connection: Connection, value: bytes) -> None:
        self.log(f"<- 0005: {bytes(value).hex(' ')}")
        if not self.session:
            return
        self.session.on_credits(bytes(value))
        # Assumption: the module returns credits the same way. The app only records them.
        if bytes(value) == b"\x00":
            self._notify(self.credits_from_module, bytes([CREDITS]))

    def _pause(self) -> None:
        self.log(f"no credits for {PAUSE_SECONDS:g} s")
        self._notify(self.credits_from_module, b"\x00")
        # A request that is already on its way is not the client's mistake.
        loop, session = asyncio.get_running_loop(), self.session
        loop.call_later(PAUSE_SECONDS / 2, setattr, session, "paused", True)
        loop.call_later(PAUSE_SECONDS, self._resume, session)

    def _resume(self, session: Session) -> None:
        session.paused = False
        if session is self.session:
            self._notify(self.credits_from_module, bytes([CREDITS]))

    def _on_focus(self, connection: Connection, value: bytes) -> None:
        self.log(f"<- 0011: {bytes(value).hex(' ')} (PUMP DISPLAY: {'signalling' if any(value) else 'normal'})")
