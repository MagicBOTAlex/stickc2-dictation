#!/usr/bin/env python3
"""Upload an ESP-IDF application image to the StickC2 over BLE OTA.

The Stick keeps its existing bonded BLE connection: this uses a separate GATT
service on the same connection, so no Wi-Fi or pairing changes are needed.
"""

from __future__ import annotations

import argparse
import asyncio
import os
import struct
import subprocess
import sys
import time
from pathlib import Path

from bleak import BleakClient
from bleak.backends.device import BLEDevice
from bleak.exc import BleakError
from dbus_fast import BusType, Message, unpack_variants
from dbus_fast.aio import MessageBus

SERVICE_UUID = "6f74612d-7374-6963-6b32-000000000001"
CTRL_UUID = "6f74612d-7374-6963-6b32-000000000002"
DATA_UUID = "6f74612d-7374-6963-6b32-000000000003"
STATUS_UUID = "6f74612d-7374-6963-6b32-000000000004"

DEFAULT_ADDRESS = "E8:6B:EA:2F:24:36"
MAX_IMAGE_SIZE = 0x3F0000
OTA_STATES = {0: "idle", 1: "active", 2: "done", 3: "failed"}


def log(message: str) -> None:
    print(f"stickc2-ota: {message}", flush=True)


def decode_status(raw: bytes) -> str:
    if len(raw) < 13:
        return f"short status ({len(raw)} bytes)"
    state, err, _reserved, written, expected = struct.unpack("<BHHII", raw[:13])
    return (
        f"state={OTA_STATES.get(state, state)} err=0x{err:04x} "
        f"written={written}/{expected}"
    )


async def resolve_device(address: str) -> BLEDevice | None:
    """Find the BlueZ device object directly.

    The Stick is already connected as a HID keyboard and therefore does not
    advertise, so Bleak's normal scan-by-address connect path cannot see it.
    """
    bus = await MessageBus(bus_type=BusType.SYSTEM).connect()
    try:
        reply = await bus.call(
            Message(
                destination="org.bluez",
                path="/",
                interface="org.freedesktop.DBus.ObjectManager",
                member="GetManagedObjects",
            )
        )
    finally:
        bus.disconnect()
    if reply.message_type.name == "ERROR":
        raise RuntimeError(f"BlueZ GetManagedObjects failed: {reply.body}")
    objects = unpack_variants(reply.body[0])
    wanted = address.upper()
    for path, interfaces in objects.items():
        props = interfaces.get("org.bluez.Device1")
        if props and str(props.get("Address", "")).upper() == wanted:
            return BLEDevice(
                props["Address"],
                props.get("Name") or props.get("Alias"),
                {"path": path, "props": props},
            )
    return None


async def acquire_mtu(client: BleakClient) -> int:
    """Read BlueZ's negotiated ATT MTU without touching the HID data path.

    BlueZ exposes the MTU as the second return value of AcquireNotify on a
    notifying characteristic. The HID input report supports it on this device;
    the temporary notify fd is closed immediately.
    """
    backend = client._backend
    _ = client.services  # load characteristics
    for characteristic in client.services.characteristics.values():
        if "notify" not in characteristic.properties:
            continue
        try:
            reply = await backend._bus.call(
                Message(
                    destination="org.bluez",
                    path=characteristic.obj[0],
                    interface="org.bluez.GattCharacteristic1",
                    member="AcquireNotify",
                    signature="a{sv}",
                    body=[{}],
                )
            )
        except Exception:  # noqa: BLE001 - try the next notifying char
            continue
        if reply.message_type.name != "METHOD_RETURN":
            continue
        try:
            mtu = int(reply.body[1])
        except (IndexError, TypeError, ValueError):
            mtu = 0
        finally:
            for fd in reply.unix_fds:
                os.close(fd)
        if mtu >= 23:
            return mtu
    return 23


def bluez_connected(address: str) -> bool:
    try:
        result = subprocess.run(
            ["bluetoothctl", "info", address],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=5,
            check=False,
        )
    except Exception:  # noqa: BLE001
        return False
    return "\tConnected: yes" in result.stdout


async def reconnect_stick(address: str) -> None:
    """Bring the HID link back after the OTA reboot.

    BlueZ does not reliably auto-connect a peripheral that was disconnected
    by a GATT client before rebooting, so issue a normal Connect once the
    device has restarted. The bond is already in place; no pairing is needed.
    """
    # On success leave the BLE link alone: the Stick reboots by itself about a
    # second after END. Explicitly disconnecting first confuses BlueZ's
    # reconnect state for this bonded HID device.
    # Wait for the reboot to drop the old link, then let BlueZ auto-connect.
    for _ in range(20):
        if not bluez_connected(address):
            break
        await asyncio.sleep(0.5)
    await asyncio.sleep(5.0)

    if bluez_connected(address):
        log("Stick reconnected automatically; HID bridge should resume")
        return

    # BlueZ does not always auto-connect after an OTA reboot. Issue one normal
    # Connect (not too early, so no connection attempt is still pending).
    try:
        await asyncio.to_thread(
            subprocess.run,
            ["bluetoothctl", "connect", address],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=25,
            check=False,
        )
    except Exception:  # noqa: BLE001
        pass

    for _ in range(20):
        if bluez_connected(address):
            break
        await asyncio.sleep(0.5)

    if bluez_connected(address):
        log("Stick reconnected to BlueZ; HID bridge should resume")
    else:
        log(f"Stick did not reconnect; run: bluetoothctl connect {address}")
        log("if that fails, remove/re-pair the device or power-cycle it")


async def upload_once(address: str, image_path: Path, chunk_override: int | None) -> int:
    image = image_path.read_bytes()
    if not image:
        log("firmware file is empty")
        return 2
    if image[0] != 0xE9:
        log("not an ESP32 application image (expected magic byte 0xE9)")
        return 2
    if len(image) > MAX_IMAGE_SIZE:
        log(f"image is too large for an OTA slot ({len(image)} > {MAX_IMAGE_SIZE})")
        return 2

    log(f"image {image_path} = {len(image)} bytes; target {address}")
    try:
        device = await resolve_device(address)
    except Exception as exc:  # noqa: BLE001
        log(f"BlueZ lookup failed: {exc}")
        return 1
    if device is None:
        log("device not known to BlueZ; pair/connect it once first")
        return 1

    client = BleakClient(device, timeout=20.0)
    try:
        await client.connect()
    except Exception as exc:  # noqa: BLE001
        log(f"connect failed: {exc}")
        log("is the Stick connected/bonded? is bluetoothd running?")
        return 1

    ota_ok = False
    try:
        services = client.services
        if services.get_service(SERVICE_UUID) is None:
            log("OTA GATT service not found on the device")
            return 1

        try:
            mtu = await acquire_mtu(client)
        except Exception as exc:  # noqa: BLE001
            log(f"MTU lookup failed: {exc}")
            mtu = 23
        chunk = chunk_override or min(240, max(20, mtu - 3))
        log(f"negotiated MTU {mtu}; chunk size {chunk} bytes")

        status = await client.read_gatt_char(STATUS_UUID)
        log(f"before: {decode_status(bytes(status))}")

        started = time.monotonic()
        await client.write_gatt_char(
            CTRL_UUID, struct.pack("<BI", 0x01, len(image)), response=True
        )
        log("update started on device, sending image...")

        sent = 0
        next_report = 0.05
        while sent < len(image):
            part = image[sent : sent + chunk]
            await client.write_gatt_char(DATA_UUID, part, response=True)
            sent += len(part)
            fraction = sent / len(image)
            if fraction >= next_report or sent == len(image):
                elapsed = max(time.monotonic() - started, 0.001)
                log(
                    f"{sent}/{len(image)} bytes ({fraction * 100:.0f}%), "
                    f"{sent / elapsed / 1024:.1f} KiB/s"
                )
                next_report += 0.05

        log("image sent; asking device to validate and switch slot...")
        await client.write_gatt_char(CTRL_UUID, b"\x02", response=True)

        elapsed = time.monotonic() - started
        log(f"OTA complete in {elapsed:.1f}s; Stick is rebooting into the new image")
        ota_ok = True
        return 0

    except (BleakError, OSError, asyncio.TimeoutError) as exc:
        log(f"OTA failed: {exc}")
        try:
            if client.is_connected:
                raw = await client.read_gatt_char(STATUS_UUID)
                log(f"device status: {decode_status(bytes(raw))}")
        except Exception:  # noqa: BLE001
            pass
        return 1
    finally:
        try:
            if not ota_ok and client.is_connected:
                await client.disconnect()
        except Exception:  # noqa: BLE001
            pass


async def upload(address: str, image_path: Path, chunk_override: int | None) -> int:
    rc = await upload_once(address, image_path, chunk_override)
    if rc == 0:
        await reconnect_stick(address)
    return rc


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Upload an ESP-IDF app image to StickC2 Dictate over BLE OTA"
    )
    parser.add_argument("firmware", type=Path, help="path to stickc2_dictation.bin")
    parser.add_argument(
        "--address",
        default=DEFAULT_ADDRESS,
        help=f"Bluetooth address of the Stick (default {DEFAULT_ADDRESS})",
    )
    parser.add_argument(
        "--chunk",
        type=int,
        default=None,
        help="override ATT payload chunk size (default: negotiated MTU - 3, max 240)",
    )
    args = parser.parse_args()
    if not args.firmware.is_file():
        log(f"firmware not found: {args.firmware}")
        return 2
    return asyncio.run(upload(args.address, args.firmware, args.chunk))


if __name__ == "__main__":
    sys.exit(main())
