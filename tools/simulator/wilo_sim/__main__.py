"""Pretend to be a Wilo pump, to check what the Wilo-Assistant app and the ESPHome component send."""

from __future__ import annotations

import argparse
import asyncio
import signal
import sys
import time
from pathlib import Path

from bumble.transport import open_transport

from .ble import Simulator
from .module import Faults, PinPolicy, Report
from .pump import DEFAULT_FILE, Pump


def pin_code(text: str) -> int:
    if len(text) != 4 or not (text.isascii() and text.isdigit()):
        raise argparse.ArgumentTypeError("must be four digits")
    return int(text)


def positive(text: str) -> int:
    number = int(text)
    if number < 1:
        raise argparse.ArgumentTypeError("must be 1 or more")
    return number


def arguments() -> argparse.Namespace:
    parser = argparse.ArgumentParser(prog="wilo_sim", description=__doc__)
    parser.add_argument("transport", help='Bluetooth adapter, e.g. "usb:0" or "hci-socket:0"')
    parser.add_argument("--pump", type=Path, default=DEFAULT_FILE, help="TOML file with the data points")
    parser.add_argument("--pin", type=pin_code, help="fixed PIN, like Dynamic PIN off (default: a new one each time)")
    parser.add_argument("--no-credits", action="store_true", help="answer even if the client grants no credits")
    parser.add_argument("--encrypt", action="store_true", help="refuse credits until the client has paired")
    parser.add_argument("--address", default="F0:5E:11:0C:0A:01", help="static random Bluetooth address")
    parser.add_argument("--log", type=Path, help="also write the log to this file")
    parser.add_argument(
        "--max-multi-read", type=int, metavar="N", help="leave multi-reads with more than N IDs unanswered"
    )
    parser.add_argument("--encrypt-data", action="store_true", help="drop data writes until the client has paired")
    parser.add_argument("--lose-every", type=positive, metavar="N", help="lose every Nth answer to a request")
    parser.add_argument("--no-session-replies", action="store_true", help="leave the session messages unanswered")
    parser.add_argument(
        "--pause-every", type=positive, metavar="N", help="report no credits for 2 s after every Nth answer"
    )
    return parser.parse_args()


def print_report(report: Report, pump: Pump, log) -> None:
    log("---- summary ----")
    log(f"data points read: {', '.join(sorted(report.reads)) or 'none'}")
    for key, count in sorted(report.unknown_reads.items()):
        log(f"not in {pump.path.name}: {key} (asked {count}x)")
    for write in report.writes:
        log(f"written: {write}")
    for text, count in report.differences.most_common():
        log(f"differs from docs/PROTOCOL.md ({count}x): {text}")
    if not report.differences:
        log("no differences from docs/PROTOCOL.md")


async def run(args: argparse.Namespace) -> None:
    log_file = open(args.log, "a", encoding="utf-8") if args.log else None
    start = time.monotonic()

    def log(text: str) -> None:
        line = f"{time.monotonic() - start:9.3f}  {text}"
        print(line, flush=True)
        if log_file:
            print(line, file=log_file, flush=True)

    try:
        pump = Pump(args.pump)
    except (OSError, ValueError, TypeError, KeyError) as err:
        sys.exit(f"Cannot load {args.pump}: {err}")
    try:
        transport = await open_transport(args.transport)
    except Exception as err:  # every transport has its own errors
        sys.exit(f"Cannot open Bluetooth adapter {args.transport!r}: {err!r}. See README.md")
    faults = Faults(args.max_multi_read, args.lose_every, args.no_session_replies, args.pause_every)
    simulator = Simulator(
        pump, PinPolicy(args.pin), log, not args.no_credits, args.encrypt, faults, encrypt_data=args.encrypt_data
    )
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for number in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(number, stop.set)
        except NotImplementedError:  # Windows
            signal.signal(number, lambda *_: loop.call_soon_threadsafe(stop.set))
    try:
        async with transport as (source, sink):
            await simulator.start(source, sink, args.address)
            log("press Ctrl+C to stop and print a summary")
            await stop.wait()
    finally:
        print_report(simulator.report, pump, log)
        if log_file:
            log_file.close()


if __name__ == "__main__":
    try:
        asyncio.run(run(arguments()))
    except KeyboardInterrupt:
        sys.exit(130)
