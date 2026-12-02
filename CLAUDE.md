# Wastewater Quality Monitoring — ESP32 firmware

Final project (Computer Engineering, RMUTT): water-quality monitoring for the Pranangklao Hospital wastewater treatment prototype. This repo holds only the ESP32 firmware. The web app, backend and LINE OA are planned but not started yet (see `docs/project-notes.md`).

## Firmware (`src/main.cpp`)
- Board: IOXESP32+ (ESP32) with two IOXESP32 4-20mA Receiver shields on I2C: `0x44` = pH (0–14), `0x45` = DO (0–20 mg/L). The 4–20 mA signal comes from a Mettler Toledo M200 transmitter.
- Linear calibration `error = m*I - c`, separate `pre_*` / `post_*` constants.
- WiFiManager captive portal (AP `Wastewater-XXXX`) sets WiFi, ThingsBoard token and `device_type` (`pre` | `post`). These are stored in NVS (`Preferences`, namespace `wastewater`).
- NTP in UTC. Takes one reading per UTC-aligned 10-minute slot and publishes MQTT to `thingsboard.lesyslab.com:1883` on topic `v1/devices/me/telemetry`, with explicit `ts`. The same reading also goes to Supabase (`supabase/functions/ingest`, header `x-device-token`), retried every 60 s within the slot. The firmware does not buffer offline data: if a slot is missed, that reading is lost.
- A channel whose loop current is outside 3.6–20.5 mA (wire cut, no power, saturated) is not sent at all, rather than sent as 0. pH and DO are clamped to 0–14 and 0–20.
- Self-recovery (since 1.8.5): task watchdog is always armed (setup 15 min, OTA download 10 min, loop 90 s). The board restarts when ThingsBoard has been offline for 20 min (6 h if Supabase still works), when nothing was delivered for 2 h, after 7 days of uptime, or on low heap. The config portal has a 3-minute timeout, and it opens again on every boot while the token is missing or `device_type` is not `pre`/`post`.
- `src/relay.cpp` (relay on IO26, timer input on IO27) is compiled in but not called from `main.cpp` yet.
- Build with PlatformIO (`pio run`), env `esp32dev`. Env `test` is for the spare board only: OTA disabled, simulated sensors, NVS namespace `ww-test`.

## OTA via GitHub (important)
- Pushing a tag `v*` triggers `.github/workflows/main.yml`, which builds and uploads `pre_firmware.bin` and `post_firmware.bin` to a GitHub Release. Both files are the same binary.
- The device reads `{pre|post}_version.txt` from `raw.githubusercontent.com/kittikhun002/wastewater/main/`. If the content is non-empty and **not equal** to `current_version`, it flashes `releases/latest/download/{type}_firmware.bin`.
- The device checks for updates at boot, every 24 h, on an RPC containing `"OTA"`, and when ThingsBoard has been offline for more than 10 min.
- Release order: bump `current_version`, then commit and push, then tag and push, **then wait for the Action to finish**, and only then update `*_version.txt`. Doing it in any other order causes an OTA loop on boards running 1.8.4 or older.
- Loop guards (since 1.8.5): after a successful flash the target version is saved in NVS (`ota_ver`). If the board still runs a different version (the release does not match `*_version.txt`), it does not flash that target again at boot, on RPC or on the offline check, only on the 24 h check. If the previous boot hung inside OTA (RTC marker), the boot check is skipped once. To retry a bad release, publish a new version number.
- Testing OTA from ThingsBoard: send a one-way RPC whose payload contains `OTA` (for example, the RPC debug terminal widget). It only does something when `*_version.txt` differs from the board's version.

## Known issues (as of 2026-12-02, firmware 1.8.5 on both boards)
- No offline buffer: readings taken while both channels are down are lost.
- OTA downloads use `setInsecure()` and MQTT is plain port 1883, so a network attacker could push firmware or read the token.
- A wrong (non-empty) ThingsBoard token makes the board restart every 20 min. It does not open the config portal.
- If NTP briefly returns a time far in the future, measurements stop until the 2 h no-delivery restart.
- Calibration constants `pre_*` / `post_*` are placeholders, and both stations use the same values.

## Conventions
- The user writes in Thai. Reply in Thai.
- Do not change MQTT keys (`ph`, `do`, `version`, `device_type`). ThingsBoard dashboards depend on them.
