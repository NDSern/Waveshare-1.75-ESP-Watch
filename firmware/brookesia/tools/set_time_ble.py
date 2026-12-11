#!/usr/bin/env python3
"""Set the watch clock over BLE.

Connects to the Brookesia firmware's time service (advertised as
"Brookesia-175", GATT service 0xFEED / characteristic 0xFE01) and writes the
current UTC epoch plus the local timezone offset.

Usage:
    python set_time_ble.py                # host UTC time and timezone
    python set_time_ble.py --tz-minutes 420
    python set_time_ble.py --epoch 1795000000 --address AA:BB:CC:DD:EE:FF
    python set_time_ble.py --no-tz        # 8-byte write, keeps saved timezone

Requires: pip install bleak
"""

import argparse
import asyncio
import struct
import sys
import time

from bleak import BleakClient, BleakScanner

DEVICE_NAME = "Brookesia-175"
TIME_CHAR_UUID = "0000fe03-0000-1000-8000-00805f9b34fb"


def local_tz_minutes() -> int:
    """Current local UTC offset in minutes (east positive)."""
    std_minutes = -time.timezone // 60
    dst_minutes = -time.altzone // 60
    return int(dst_minutes if time.localtime().tm_isdst > 0 else std_minutes)


async def find_device(address: str | None, timeout: float) -> str:
    if address:
        return address
    print(f"Scanning for {DEVICE_NAME} ...")
    device = await BleakScanner.find_device_by_filter(
        lambda d, adv: (d.name or "") == DEVICE_NAME or DEVICE_NAME in (adv.local_name or ""),
        timeout=timeout,
    )
    if device is None:
        raise SystemExit(f"{DEVICE_NAME} not found. Is the watch powered and in range?")
    print(f"Found {device.name} ({device.address})")
    return device.address


async def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--address", help="BLE address (skip scanning)")
    parser.add_argument("--epoch", type=int, help="UTC epoch seconds (default: now)")
    parser.add_argument("--tz-minutes", type=int, help="timezone offset minutes east of UTC")
    parser.add_argument("--no-tz", action="store_true", help="send epoch only (8-byte write)")
    parser.add_argument("--scan-timeout", type=float, default=10.0)
    args = parser.parse_args()

    epoch = args.epoch if args.epoch is not None else int(time.time())
    if epoch < 1_700_000_000:
        raise SystemExit(f"Refusing implausible epoch {epoch}")

    tz_minutes = None
    if not args.no_tz:
        tz_minutes = args.tz_minutes if args.tz_minutes is not None else local_tz_minutes()

    payload = struct.pack("<q", epoch)
    if tz_minutes is not None:
        payload += struct.pack("<h", tz_minutes)

    address = await find_device(args.address, args.scan_timeout)
    async with BleakClient(address, timeout=20.0) as client:
        await client.write_gatt_char(TIME_CHAR_UUID, payload, response=True)

    stamp = time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(epoch))
    tz_note = f", TZ {tz_minutes:+d} min" if tz_minutes is not None else ", TZ unchanged"
    print(f"Wrote {stamp} UTC{tz_note} ({len(payload)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))