#!/usr/bin/env python3
"""Bridge M5StickC Plus2 keyboard events to Vocalinux hold-to-talk.

Button A is a real keyboard key on the desktop: F13-down while held,
F13-up on release. This service grabs only that input device, handles F13
itself (suppressing it from applications), and forwards every other key
(button B's Enter) through a virtual keyboard so it reaches the focused app.
"""

from __future__ import annotations

import os
import signal
import subprocess
import sys
import time

import evdev
from evdev import UInput, ecodes

DEVICE_NAME = "StickC2 Dictate"
KEY = ecodes.KEY_F13

BUS_NAME = "com.vocalinux.Vocalinux"
OBJECT_PATH = "/com/vocalinux/Vocalinux"
INTERFACE = "com.vocalinux.Vocalinux"


def log(message: str) -> None:
    print(f"stickc2-bridge: {message}", flush=True)


def vocalinux(method: str) -> None:
    """Call Vocalinux Start/Stop; method returns immediately after scheduling."""
    try:
        result = subprocess.run(
            [
                "gdbus",
                "call",
                "--session",
                "--dest",
                BUS_NAME,
                "--object-path",
                OBJECT_PATH,
                "--method",
                f"{INTERFACE}.{method}",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
            timeout=3.0,
            check=False,
        )
    except Exception as exc:  # noqa: BLE001 - service must keep running
        log(f"Vocalinux {method} failed to launch: {exc}")
        return
    if result.returncode != 0:
        log(f"Vocalinux {method} failed: {result.stderr.strip()}")
    else:
        log(f"Vocalinux {method}")


class Bridge:
    def __init__(self) -> None:
        self.held = False

    def set_held(self, held: bool) -> None:
        if held == self.held:
            return
        self.held = held
        vocalinux("Start" if held else "Stop")

    def release(self) -> None:
        if self.held:
            self.set_held(False)

    @staticmethod
    def find_device() -> evdev.InputDevice | None:
        for path in evdev.util.list_devices():
            try:
                dev = evdev.InputDevice(path)
            except OSError:
                continue
            if dev.name == DEVICE_NAME:
                return dev
            dev.close()
        return None

    def handle_device(self, dev: evdev.InputDevice) -> None:
        log(f"found {dev.name!r} at {dev.path}")
        try:
            dev.grab()
        except OSError as exc:
            dev.close()
            raise RuntimeError(f"cannot grab {dev.path}: {exc}") from exc

        # The device is grabbed so F13 stays out of applications. Everything
        # else (notably B's Enter) must still reach the desktop, so mirror
        # non-F13 events through a virtual keyboard created from this device.
        try:
            ui = UInput.from_device(dev, name="StickC2 Dictate Keys")
        except OSError as exc:
            try:
                dev.ungrab()
            except OSError:
                pass
            dev.close()
            raise RuntimeError(f"cannot create uinput passthrough: {exc}") from exc
        log(f"forwarding non-F13 keys via {ui.device.path}")

        try:
            try:
                active = dev.active_keys()
            except OSError:
                active = []
            if KEY in active:
                log("F13 already held when device attached")
                self.set_held(True)

            # read_loop() selects until events are ready; value 1 = press,
            # 0 = release, 2 = kernel auto-repeat. Input reports are batched
            # until SYN_REPORT so an F13 report (including its MSC_SCAN) can
            # be dropped cleanly while every other key is forwarded.
            pending: list[evdev.InputEvent] = []
            forward = False
            for event in dev.read_loop():
                if event.type == ecodes.EV_SYN and event.code == ecodes.SYN_REPORT:
                    if forward:
                        for item in pending:
                            ui.write(item.type, item.code, item.value)
                        ui.syn()
                    pending = []
                    forward = False
                    continue

                if event.type == ecodes.EV_KEY and event.code == KEY:
                    if event.value == 1:
                        self.set_held(True)
                    elif event.value == 0:
                        self.set_held(False)
                    # value == 2: kernel key repeat while held; not a new hold.
                    continue

                pending.append(event)
                if event.type == ecodes.EV_KEY:
                    forward = True
        finally:
            # If the Stick disconnects or the service stops mid-hold, make
            # sure dictation does not stay running forever.
            self.release()
            try:
                ui.close()
            except OSError:
                pass
            try:
                dev.ungrab()
            except OSError:
                pass
            dev.close()
            log("device released")


def main() -> int:
    os.environ.setdefault(
        "DBUS_SESSION_BUS_ADDRESS",
        f"unix:path=/run/user/{os.getuid()}/bus",
    )

    def stop(_signum: int, _frame: object) -> None:
        raise SystemExit(0)

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)

    bridge = Bridge()
    log(f"waiting for keyboard {DEVICE_NAME!r} (F13 -> Vocalinux Start/Stop)")
    while True:
        dev = bridge.find_device()
        if dev is None:
            time.sleep(1.0)
            continue
        try:
            bridge.handle_device(dev)
        except SystemExit:
            raise
        except Exception as exc:  # noqa: BLE001 - rescan after disconnect/error
            log(f"device error: {exc}")
            time.sleep(1.0)


if __name__ == "__main__":
    sys.exit(main())
