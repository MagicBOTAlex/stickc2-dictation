# StickC2 Dictation

M5StickC Plus2 as a battery-powered BLE push-to-talk button for desktop dictation.

- **Hold button A** → the Stick sends `F13` down → desktop dictation starts.
- **Release button A** → the Stick sends `F13` up → dictation stops.
- No audio goes over Bluetooth. The desktop microphone and dictation engine do
  the actual listening and transcription.

Built for the machine in this repository's environment: NixOS, KDE Plasma 6.8.4
Wayland, BlueZ, and Vocalinux 0.19.0 (Whisper.cpp + ydotool). Vocalinux's
existing `Alt+D` toggle is left untouched.

## How it fits together

```
M5StickC Plus2 (ESP-IDF, NimBLE)
  button A (GPIO37, active low)
        │ BLE HID keyboard, bonded
        ▼
  "StickC2 Dictate" — F13 down on press, F13 up on release
        │
        ▼
stickc2-dictation.service (user systemd service)
  grabs only the Stick's input device, ignores kernel key-repeat,
  calls Vocalinux over the session D-Bus
        │  com.vocalinux.Vocalinux.Start / Stop
        ▼
Vocalinux (already autostarted) → microphone capture → transcription
```

The Stick is paired, bonded and trusted as `E8:6B:EA:2F:24:36`. It reconnects
automatically after a power cycle.

## Repository layout

| Path | Purpose |
| --- | --- |
| `main/` | ESP-IDF firmware: button, BLE HID, battery ADC, optional test console |
| `sdkconfig.defaults` | Firmware configuration (BLE-only NimBLE, power settings, 8 MB flash) |
| `tools/idf.sh` | `idf.py` wrapper using the installed ESP-IDF 6.0.1 + Xtensa toolchain |
| `desktop/stickc2_bridge.py` | evdev → Vocalinux D-Bus bridge |
| `desktop/stickc2-dictation.service` | systemd user unit for the bridge |
| `desktop/install.sh` | Builds the bridge with Nix and enables the user service |
| `flake.nix`, `flake.lock` | Nix package for the bridge (`nix build .#bridge`) |

## Build and flash (firmware)

```bash
cd /home/botmain/Desktop/projects/2026/stickc2-dictation
./tools/idf.sh build
./tools/idf.sh -p /dev/ttyACM1 flash
./tools/idf.sh -p /dev/ttyACM1 monitor
```

The Stick's serial port is the CH9102 `1a86:55d4` adapter; on this machine it is
`/dev/ttyACM1`. The other serial port (`/dev/ttyACM0`) is the SlimeVR receiver.

`tools/idf.sh` uses:

- ESP-IDF 6.0.1 source: `/home/botmain/.platformio/packages/framework-espidf`
- Xtensa GCC, esptool, CMake and Ninja from the existing PlatformIO packages
- isolated Python venv: `/home/botmain/.local/share/esp-idf-venv`
- ROM ELF directory: `/home/botmain/.platformio/packages/tool-esp-rom-elfs/`

All paths can be overridden with the corresponding environment variables.
No packages were installed globally and nothing was added to `/etc/nixos`.

### Test build

`sdkconfig.test` enables a UART test console (`CONFIG_APP_TEST_CONSOLE=y`)
for checking the HID path without physically pressing the button:

```bash
./tools/idf.sh -B build-test -D SDKCONFIG=build-test/sdkconfig \
  -D SDKCONFIG_DEFAULTS='sdkconfig.defaults;sdkconfig.test' set-target esp32
./tools/idf.sh -B build-test -D SDKCONFIG=build-test/sdkconfig build
./tools/idf.sh -B build-test -p /dev/ttyACM1 flash
```

Then write single bytes to `/dev/ttyACM1` at 115200: `d` = F13 down, `u` = F13 up,
`t` = tap. The normal `build/` has the test console disabled
(`# CONFIG_APP_TEST_CONSOLE is not set`).

## Desktop bridge

```bash
./desktop/install.sh
```

This runs `nix build path:.#bridge`, links it at
`~/.local/share/stickc2-dictation/bridge`, links the unit into
`~/.config/systemd/user/`, and enables `stickc2-dictation.service` for the user
(no root). The service is wanted by `default.target`, so it starts on login.

```bash
systemctl --user status stickc2-dictation.service
journalctl --user -u stickc2-dictation.service -f
```

The bridge:

- finds the input device by the name `StickC2 Dictate`
- grabs only that device, so F13 does not leak into applications
- starts Vocalinux on key value `1` (press) and stops it on value `0` (release)
- ignores value `2` (the kernel auto-repeat generated while the key is held)
- releases a held dictation if the Stick disconnects or the bridge stops
- rescans every second while the Stick is absent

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
- CPU frequency scaling: 40 MHz idle, 80 MHz maximum.
- Bluetooth modem sleep using the main crystal.
- No light sleep: the StickC Plus2's 32.768 kHz crystal belongs to the RTC chip
  and is not wired to the ESP32, so BLE modem sleep + light sleep is not
  available on this board. Staying connected keeps button response immediate.
- Advertising: 30–50 ms for 30 s after boot/disconnect, then 1000–1500 ms until
  a connection arrives.
- Requested connection parameters: 30–50 ms interval, latency 4, 2 s supervision
  timeout (accepted by BlueZ on this machine).
- LCD/backlight, red LED/IR emitter and buzzer are explicitly off; no display or
  IMU/RTC code runs.
- GPIO4 (`HOLD`) is driven high at the start of `app_main`, which is required for
  the Stick to stay powered when USB is removed.
- Battery voltage is read from GPIO38 (1:1 divider) once a minute and reported
  through the HID Battery Service.

Measured boot values during development: ~24% battery on 2026-12-15 while on the
USB port. Long-term battery runtime has not been measured.

## Verified

- ESP-IDF 6.0.1 build succeeds for `esp32`; release image is ~0.42 MB.
- Flashed to the Stick over `/dev/ttyACM1`; boots as 8 MB flash, BLE MAC
  `e8:6b:ea:2f:24:36`.
- Pairs/bonds with BlueZ, enumerates as a Bluetooth keyboard with the F13 key
  present, and auto-reconnects after reset.
- With the test console: F13 down/up/tap produces `KEY_F13` value 1/0 with
  auto-repeat value 2; holding for 2 s yields exactly one Vocalinux `Start` and
  one `Stop` through the bridge.
- Vocalinux logs show audio recording starting and stopping on those calls.
- Battery Service reports a real level (23–25%) rather than 0%.

Not machine-verified: the physical button A press itself, holding the device on
its own battery after unplugging USB, and multi-day battery life. Those need a
human finger and/or unplugging the cable.
