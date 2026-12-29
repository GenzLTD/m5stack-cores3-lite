# m5stack-cores3-lite

ImartOS M0 prototype A — M5Stack CoreS3-Lite V1B firmware (ESP32-S3, PlatformIO).

This repository holds the device-side firmware that speaks **device-link v1**
over BLE GATT. The protocol is defined in `GenzLTD/ImartOS`
(`docs/device-link-v1.md`); this repository is one of its consumers, so the
constants under `src/link/` must stay in sync with that document.

## Hardware targets

| PlatformIO env | Board | Flash / PSRAM | Role |
| --- | --- | --- | --- |
| `m5stack-cores3` | M5Stack CoreS3-Lite V1B (SKU K128-LITE-V1B) | 16 MB / 8 MB | badge: device-link GATT server + display |
| `m5stack-sticks3` | M5Stack StickS3 (ESP32-S3-PICO-1) | 8 MB / 8 MB OPI | gateway: BLE central + Wi-Fi uplink |

## Build

```bash
pio run -e m5stack-cores3             # build
pio run -e m5stack-cores3 -t upload   # flash over USB Serial/JTAG
pio device monitor                    # 115200 baud
```

### StickS3 Wi-Fi provisioning

When the StickS3 gateway boots without saved Wi-Fi credentials, it enters its
SoftAP provisioning portal instead of starting the BLE hub:

1. Connect the phone to the hotspot shown on the display, `AI-PASSPORT-XXXX`
   (the last four characters of the MAC address).
2. Open `http://192.168.4.1` in Safari/Chrome/Edge if the captive portal does
   not open automatically.
3. Choose a **2.4 GHz** Wi-Fi network (or enter a hidden SSID), enter the
   password, and save.
4. The gateway stores `wifi_ssid` / `wifi_pass` in the `passport` Preferences
   namespace, restarts, and connects automatically. The hotspot has no internet
   access, so keep the phone on it until the save completes.

The serial console (115200 baud) also supports `wifi <ssid> <pass>` and
`wifi-reset` (clears saved credentials and reboots into the portal). Build-time
credentials remain available for development via `tools/wifi_env.py`:

```bash
M5_WIFI_SSID=... M5_WIFI_PASS=... pio run -e m5stack-sticks3
```

## Host tests

The framing layer (`src/link/LinkFramer.*`) and the session state machine
(`src/link/LinkSession.*`) are free of hardware dependencies, so they are
covered by tests that run on the build machine:

```bash
git clone --depth 1 --branch v7.4.3 https://github.com/bblanchon/ArduinoJson.git .deps/ArduinoJson
g++ -std=c++17 -Wall -Wextra -Werror -Wno-unused-parameter \
    -isystem .deps/ArduinoJson/src -Itests/stubs -Isrc \
    tests/test_link_protocol.cpp src/link/LinkFramer.cpp src/link/LinkSession.cpp \
    -o build/host-tests
./build/host-tests
```

`tests/stubs/Arduino.h` provides the handful of Arduino symbols the protocol
code touches. The BLE transport (`src/link/PassportBle.*`) needs real hardware
and is covered by the firmware build only.

## Continuous integration

`.github/workflows/ci.yml` runs three checks on every pull request:

| Check | What it proves |
| --- | --- |
| `host tests` | the device-link protocol logic still behaves |
| `PlatformIO firmware build (CoreS3-Lite)` | the badge firmware compiles |
| `PlatformIO firmware build (StickS3)` | the gateway firmware compiles |

All three are required status checks on `main`. The `pull_request` trigger is
unconditional on purpose: a filtered check never reports, and a required check
that never reports blocks the pull request forever.

## Dependencies

Every dependency is pinned to an exact version in `platformio.ini` — an
unpinned dependency would let an upstream release turn an unrelated pull
request red. When bumping one, bump the matching pin in
`.github/workflows/ci.yml` (ArduinoJson) as well.

See [CONTRIBUTING.md](CONTRIBUTING.md) for the pull request flow and the
required checks.
