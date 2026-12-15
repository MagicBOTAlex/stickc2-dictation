# StickC2 Dictation

M5StickC Plus2 as a battery-powered BLE keyboard remote for desktop dictation
and text-field control, with BLE OTA updates.

- **Hold button A** → `F13` down → desktop dictation starts.
- **Release button A** → `F13` up → dictation stops.
- **Single click button B** → `Ctrl+A`, then `Backspace` → selects and deletes
  the contents of the focused text field (one key event instead of a backspace
  storm).
- **Double click button B** → `Enter`. A single click waits 350 ms to make sure
  no second click is coming; the double-click Enter fires immediately.
- **OTA** → BLE GATT upload (`stickc2-ota`) to the inactive `ota_0`/`ota_1`
  slot, no Wi-Fi and no re-pairing. The uploader waits for the reboot and
  reconnects the HID link automatically.

No audio goes over Bluetooth. The desktop microphone and dictation engine do
the actual listening and transcription.

Built for this machine: NixOS, KDE Plasma 6.8.4 Wayland, BlueZ, and Vocalinux
0.19.0 (Whisper.cpp + ydotool). Vocalinux's existing `Alt+D` toggle is left
untouched.

## How it fits together

```
M5StickC Plus2 (ESP-IDF, NimBLE)
  button A (GPIO37): F13 down/up
  button B (GPIO39): single = Ctrl+A + Backspace, double = Enter
        │ BLE HID keyboard, bonded
        ▼
  "StickC2 Dictate" input device
        │
        ▼
stickc2-dictation.service (user systemd service)
  grabs only the Stick's input device, ignores kernel key-repeat on F13,
  calls Vocalinux over the session D-Bus
        │  com.vocalinux.Vocalinux.Start / Stop
        ▼
Vocalinux (already autostarted) → microphone capture → transcription

stickc2-ota build/stickc2_dictation.bin
        │ BLE GATT OTA service on the same connection
        ▼
inactive OTA slot (ota_0 ↔ ota_1) → validate → reboot → mark valid
```

The Stick is paired, bonded and trusted as `E8:6B:EA:2F:24:36`. It reconnects
automatically after a power cycle and after an OTA reboot.

## Repository layout

| Path | Purpose |
| --- | --- |
| `main/` | ESP-IDF firmware: buttons, BLE HID, battery ADC, BLE OTA, optional test console |
| `partitions.csv` | 8 MB flash layout: NVS, otadata, phy_init, two `0x3f0000` OTA slots |
| `sdkconfig.defaults` | BLE-only NimBLE, power settings, 8 MB flash, rollback enabled |
| `tools/idf.sh` | `idf.py` wrapper using the installed ESP-IDF 6.0.1 + Xtensa toolchain |
| `tools/ota_ble.py` | `stickc2-ota`: BLE GATT OTA uploader (Bleak/BlueZ) |
| `desktop/stickc2_bridge.py` | evdev → Vocalinux D-Bus bridge |
| `desktop/stickc2-dictation.service` | systemd user unit for the bridge |
| `desktop/install.sh` | Builds bridge + OTA uploader, enables the user service |
| `flake.nix`, `flake.lock` | Nix packages `#bridge` and `#ota` |

## Build and flash (firmware)

```bash
cd /home/botmain/Desktop/projects/2026/stickc2-dictation
./tools/idf.sh build
./tools/idf.sh -p /dev/ttyACM1 flash        # only needed for first migration/recovery
./tools/idf.sh -p /dev/ttyACM1 monitor
```

USB flashing writes the bootloader, partition table, otadata (selects `ota_0`)
and the app at `0x20000`. The NVS partition stays at `0x9000..0xf000`, so the
BLE bond survives the first migration from the old single-app layout and every
later update.

`tools/idf.sh` uses:

- ESP-IDF 6.0.1 source: `/home/botmain/.platformio/packages/framework-espidf`
- Xtensa GCC, esptool, CMake and Ninja from the existing PlatformIO packages
- isolated Python venv: `/home/botmain/.local/share/esp-idf-venv`
- ROM ELF directory: `/home/botmain/.platformio/packages/tool-esp-rom-elfs/`

All paths can be overridden with environment variables. No packages were
installed globally and nothing was added to `/etc/nixos`.

### Test build

`sdkconfig.test` enables a UART test console (`CONFIG_APP_TEST_CONSOLE=y`) for
checking the HID path without physically pressing buttons:

```bash
./tools/idf.sh -B build-test -D SDKCONFIG=build-test/sdkconfig \
  -D SDKCONFIG_DEFAULTS='sdkconfig.defaults;sdkconfig.test' set-target esp32
./tools/idf.sh -B build-test -D SDKCONFIG=build-test/sdkconfig build
./tools/idf.sh -B build-test -p /dev/ttyACM1 flash
```

Write single bytes to `/dev/ttyACM1` at 115200:

| Byte | Action |
| --- | --- |
| `d` / `u` | F13 down / up |
| `t` | F13 tap |
| `s` | B single-click action: Ctrl+A then Backspace |
| `e` | B double-click action: Enter |

The normal `build/` has the test console disabled
(`# CONFIG_APP_TEST_CONSOLE is not set`).

## Desktop install

```bash
./desktop/install.sh
```

This builds `#bridge` and `#ota` with Nix, links them under
`~/.local/share/stickc2-dictation/`, links `stickc2-ota` into `~/.local/bin/`,
links the unit into `~/.config/systemd/user/`, and enables
`stickc2-dictation.service` for the user (no root).

```bash
systemctl --user status stickc2-dictation.service
journalctl --user -u stickc2-dictation.service -f
```

The bridge finds the input device by name `StickC2 Dictate`, grabs only that
device (so F13 does not leak into applications), maps F13 press/release to
Vocalinux `Start`/`Stop`, ignores kernel auto-repeat, and stops dictation if
the Stick disconnects or the bridge stops. B chords are handled entirely by the
keyboard driver/desktop; the bridge does not intercept them.

## OTA updates

```bash
cd /home/botmain/Desktop/projects/2026/stickc2-dictation
./tools/idf.sh build
stickc2-ota build/stickc2_dictation.bin
```

`stickc2-ota` uses the default address `E8:6B:EA:2F:24:36` (`--address` to
override). It connects over the existing BlueZ device object, negotiates the
ATT MTU (256 here, 240-byte chunks), writes the image to the inactive slot,
and asks the device to validate and reboot. Transfer takes about 2–2.5 minutes
at ~3–3.7 KiB/s. After the reboot the uploader waits ~5 s and reconnects the
HID link if BlueZ has not already done so.

OTA protocol (128-bit UUIDs, writes require the existing encrypted bond):

| UUID suffix (`6f74612d-7374-6963-6b32-…`) | Characteristic | Use |
| --- | --- | --- |
| `000000000001` | service | OTA service |
| `000000000002` | control | write: `01 <size:u32>` start, `02` end, `03` abort |
| `000000000003` | data | write: raw app image chunks (≤512 bytes) |
| `000000000004` | status | read: state, last_error, bytes_written, expected_size |

The firmware validates the image with `esp_ota_end()`, switches the boot
partition with `esp_ota_set_boot_partition()`, reboots after 1 s, and confirms
the new image with `esp_ota_mark_app_valid_cancel_rollback()`. Rollback is
enabled: if a new image never reaches that confirmation, the bootloader returns
to the previous slot. The uploader aborts an in-progress update if the link
drops.

If an upload is interrupted, just run `stickc2-ota` again; `START` aborts the
old partial update. If BlueZ refuses to reconnect after an unusual failure:

```bash
bluetoothctl connect E8:6B:EA:2F:24:36
```

## Pairing / recovery

Already paired on this machine. To pair again after removing the device from
Bluetooth settings:

```bash
bluetoothctl remove E8:6B:EA:2F:24:36
bluetoothctl --timeout 10 scan on          # find "StickC2 Dictate"
timeout 20 bluetoothctl --agent NoInputNoOutput pair E8:6B:EA:2F:24:36
bluetoothctl trust E8:6B:EA:2F:24:36
```

The firmware uses Just Works bonding with LE Secure Connections and persists
the bond in NVS. If the host forgets the bond and pairs again, the firmware
deletes its old bond and accepts the new one.

## Power behaviour

- BLE-only NimBLE; Bluetooth Classic is released, Wi-Fi is unused.
- CPU scaling: 40 MHz idle, 80 MHz maximum; Bluetooth modem sleep uses the main
  crystal.
- No light sleep: the StickC Plus2's 32.768 kHz crystal belongs to the RTC chip
  and is not wired to the ESP32, so BLE modem sleep + light sleep is not
  available. Staying connected keeps button response immediate.
- Advertising: 30–50 ms for 30 s after boot/disconnect, then 1000–1500 ms.
- Idle connection: 30–50 ms interval, latency 4, 2 s supervision timeout.
  During an OTA upload the firmware requests 15–30 ms / latency 0; only the
  transfer is faster and more power-hungry.
- LCD/backlight, red LED/IR emitter and buzzer are explicitly off; no display or
  IMU/RTC code runs.
- GPIO4 (`HOLD`) is driven high at the start of `app_main`, required to stay
  powered when USB is removed.
- Battery voltage is read from GPIO38 (1:1 divider) once a minute and reported
  through the HID Battery Service.

Battery was ~60% on 2026-12-15 while on the USB port after the final OTA.
Long-term battery runtime has not been measured.

## Verified

- ESP-IDF 6.0.1 build succeeds for `esp32`; release image is ~0.45 MB and fits
  either `0x3f0000` OTA slot (89% free).
- USB migration to the two-slot partition table preserved the BLE bond; the
  Stick booted `ota_0` and reconnected.
- OTA tested in both directions (`ota_0 → ota_1` and `ota_1 → ota_0`): image
  validated, slot switched, new image marked valid, HID link reconnected
  automatically after the reboot.
- With the test console and `evtest`:
  - F13 down/up/tap produces `KEY_F13` value 1/0 (and value 2 auto-repeat while
    held); a 2 s hold yields exactly one Vocalinux `Start` and one `Stop`.
  - B single-click action produces `KEY_LEFTCTRL+A` down/up then
    `KEY_BACKSPACE` down/up.
  - B double-click action produces `KEY_ENTER` down/up.
- The physical button A hold was confirmed by the user with live dictation.
- Battery Service reports a real level (60% at the final check).

Not machine-verified: physical button B clicks (the gesture state machine is
implemented and the emitted chords were verified with `evtest`), running on the
internal battery after unplugging USB, and multi-day battery life.
