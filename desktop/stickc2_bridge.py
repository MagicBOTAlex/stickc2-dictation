#!/usr/bin/env python3
"""Bridge M5StickC Plus2 F13 events to Vocalinux hold-to-talk.

Button A is a real keyboard key on the desktop: F13-down while held,
F13-up on release. This service grabs only that input device, ignores the
kernel's auto-repeat events, and calls Vocalinux's D-Bus Start/Stop methods.
"""

from __future__ import annotations

import os
import signal
import subprocess
import sys
import time

import evdev
from evdev import ecodes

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

        try:
            try:
                active = dev.active_keys()
            except OSError:
                active = []
            if KEY in active:
                log("F13 already held when device attached")
                self.set_held(True)

            # read_loop() selects until events are ready; value 1 = press,
            # 0 = release, 2 = kernel auto-repeat.
            for event in dev.read_loop():
                if event.type != ecodes.EV_KEY or event.code != KEY:
                    continue
                if event.value == 1:
                    self.set_held(True)
                elif event.value == 0:
                    self.set_held(False)
                # value == 2: kernel key repeat while held; not a new hold.
        finally:
            # If the Stick disconnects or the service stops mid-hold, make
            # sure dictation does not stay running forever.
            self.release()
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
