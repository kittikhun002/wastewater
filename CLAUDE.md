# Wastewater Quality Monitoring — ESP32 firmware

Final project (Computer Engineering, RMUTT): water-quality monitoring for the Pranangklao Hospital wastewater treatment prototype. This repo holds only the ESP32 firmware. The web app, backend and LINE OA are planned but not started yet (see `docs/project-notes.md`).

## Firmware (`src/main.cpp`)
- Board: IOXESP32+ (ESP32) with two IOXESP32 4-20mA Receiver shields on I2C: `0x44` = pH (0–14), `0x45` = DO (0–20 mg/L). The 4–20 mA signal comes from a Mettler Toledo M200 transmitter.
- Linear calibration `error = m*I - c`, separate `pre_*` / `post_*` constants.
- WiFiManager captive portal (AP `Wastewater-XXXX`) sets WiFi, ThingsBoard token and `device_type` (`pre` | `post`). These are stored in NVS (`Preferences`, namespace `wastewater`).
- NTP in UTC. Takes one reading per UTC-aligned 10-minute slot and publishes MQTT to `thingsboard.lesyslab.com:1883` on topic `v1/devices/me/telemetry`, with explicit `ts`. The firmware does not buffer offline data: if a slot is missed, that reading is lost.
- Build with PlatformIO (`pio run`), env `esp32dev`.

## OTA via GitHub (important)
- Pushing a tag `v*` triggers `.github/workflows/main.yml`, which builds and uploads `pre_firmware.bin` and `post_firmware.bin` to a GitHub Release. Both files are the same binary.
- The device reads `{pre|post}_version.txt` from `raw.githubusercontent.com/kittikhun002/wastewater/main/`. If the content is **not equal** to `current_version`, it flashes `releases/latest/download/{type}_firmware.bin`.
- The device checks for updates at boot, every 24 h, on an RPC containing `"OTA"`, and when ThingsBoard has been offline for more than 10 min.
- Release order: bump `current_version`, then commit and push, then tag and push, **then wait for the Action to finish**, and only then update `*_version.txt`. Doing it in any other order causes an OTA loop.
- `current_version`, the release marked "latest" and `*_version.txt` must all match, or the device reflashes on every boot.

## Known issues (as of 2026-11-26)
- `pre_version.txt` = `1.7.0` but the code = `1.7.2`. That is a potential OTA loop for the pre board. Confirm with the device's `firmware_version` attribute in ThingsBoard.
- If the version fetch fails, `checkGitHubVersion()` returns `""`, which counts as a mismatch and triggers an update. Skip the update when the result is empty.
- `wm.autoConnect()` has no portal timeout. After a power blip, the board can sit in AP mode forever. Add `setConfigPortalTimeout`.
- There is no watchdog.
- Tag `v5.0.0` contains `current_version = "5.0"`. Check which release GitHub marks as "Latest".
- The post board ("Water station After" in ThingsBoard) has been offline since 2026-11-14 15:22 (+07). It never reconnected, which points to power, WiFi or the stuck AP portal, not an OTA loop.

## Conventions
- The user writes in Thai. Reply in Thai.
- Do not change MQTT keys (`ph`, `do`, `version`, `device_type`). ThingsBoard dashboards depend on them.
