# Wastewater Quality Monitoring — ESP32 firmware

Final project (Computer Engineering, RMUTT): water-quality monitoring for the Pranangklao Hospital wastewater treatment prototype. This repo holds only the ESP32 firmware. The web app, backend and LINE OA are planned but not started yet (see `docs/project-notes.md`).

## Firmware (`src/pre/` and `src/post/`)
- Separate firmware codebases in one repo: `src/pre/` (`main.cpp`, `relay.cpp`, `relay.h`) for the `pre` station and `src/post/` (`main.cpp`, branched from `v1.8.7` without relay/pump logic) for the `post` station. Shared headers (e.g. `include/supabase_root_ca.h`) live in `include/`.
- Board: IOXESP32+ (ESP32) with two IOXESP32 4-20mA Receiver shields on I2C (`pre`: `0x44` = pH, `0x45` = DO; `post` since 1.8.8: swapped to `0x45` = pH, `0x44` = DO to match on-site wiring). pH is 0–14, DO is 0–20 mg/L. The 4–20 mA signal comes from a Mettler Toledo M200 transmitter.
- Linear calibration `error = m*I - c`, separate `pre_*` / `post_*` constants.
- WiFiManager captive portal (AP `Wastewater-XXXX`) sets WiFi, ThingsBoard token and `device_type` (`pre` | `post`). These are stored in NVS (`Preferences`, namespace `wastewater`).
- NTP in UTC. `post` takes one reading per UTC-aligned 10-minute slot; `pre` takes one per pump cycle (see below). Publishes MQTT to `thingsboard.lesyslab.com:1883` on topic `v1/devices/me/telemetry`, with explicit `ts`. The same reading also goes to Supabase (`supabase/functions/ingest`, header `x-device-token`), retried every 60 s until it succeeds or a newer reading replaces it. Only the latest reading is kept; there is no offline buffer.
- A channel whose loop current is outside 3.6–20.5 mA (wire cut, no power, saturated) is not sent at all, rather than sent as 0. pH and DO are clamped to 0–14 and 0–20.
- Self-recovery (since 1.8.5): task watchdog is always armed (setup 15 min, OTA download 10 min, loop 90 s). The board restarts when ThingsBoard has been offline for 20 min (6 h if Supabase still works), when nothing was delivered for 2 h, after 7 days of uptime, or on low heap. The config portal has a 3-minute timeout, and it opens again on every boot while the token is missing or `device_type` is not `pre`/`post`.
- `pre` pump-cycle mode (since 1.9.0, 30-minute slots since 1.9.3; 1.9.3 itself has the wrong window and never measures, fixed in 1.9.4): inputs are magnetic on IO25 and timer on IO27 (INPUT_PULLUP, contact closed = GPIO LOW = 1). Real site sequence (confirmed from `pump_events`): magnetic 0 → timer 0 while it counts its set time (pump off) → timer 1 for about 1.5–4 min → timer 0 + magnetic 1 (pump runs, about 1 min) → magnetic 0. The measuring window opens when magnetic goes to 0 and closes when timer or magnetic goes to 1. 5 min after it opens, the board averages 5 reads 2 s apart into one reading, with `ts` floored to the 30-minute slot (`PRE_INTERVAL_SECONDS`, must be a multiple of 600 because the `ingest` function checks it). Only the first reading per slot is kept. Every 10-minute slot without a reading gets a ThingsBoard message with only `version` and `device_type`. Set the timer to about 25 min: the whole cycle (timer + timer-1 phase + pump run) must stay under 30 min or slots will be empty, and the timer must count for more than 5.5 min or nothing is measured. Without the two inputs wired, a `pre` board never measures.
- `src/pre/relay.cpp` polls both inputs in its own task and drives the relay on IO26 (LOW = pumps run). Control it by Serial (`cut`, `run`, `status`) or, on `pre` only (since 1.9.1), by ThingsBoard RPC `setRelay` (`true` = cut power, `false` = run) and `getRelay`. The state is saved in NVS (namespace `relay`) and restored at boot, reported as `relay_cut` (attribute and telemetry), and no reading is taken while power is cut.
- Pump events (since 1.9.2, `pre` only): every change of timer, magnetic or relay is queued in RAM (200 entries, oldest dropped first) with its real time, and sent in batches once a minute to Supabase (`supabase/functions/ingest-pump`, table `pump_events`). Events are kept and retried until the function accepts them. They are not sent to ThingsBoard.
- Hold BOOT (IO0) for 3 s after boot, or send `wifireset` over Serial, to open the config portal. Token and `device_type` are kept.
- Build with PlatformIO: `pio run -e pre` and `pio run -e post` (default `pio run` builds both). Test envs `pre_test` and `post_test` are for the spare board only: OTA disabled, simulated sensors, NVS namespace `ww-test`.

## OTA via GitHub (important)
- Pushing a tag `v*` (e.g. `v-post-1.8.8` or `v-pre-1.9.6`) triggers `.github/workflows/main.yml`, which builds `env:pre` into `pre_firmware.bin` and `env:post` into `post_firmware.bin` separately and uploads both to the GitHub Release.
- The device reads `{pre|post}_version.txt` from `raw.githubusercontent.com/kittikhun002/wastewater/main/`. If the content is non-empty and **not equal** to `current_version`, it flashes `releases/latest/download/{type}_firmware.bin`.
- The device checks for updates at boot, every 24 h, on an RPC containing `"OTA"`, and when ThingsBoard has been offline for more than 10 min.
- Release order: bump `current_version` in `src/{pre|post}/main.cpp`, then commit and push, then tag (`v*`) and push, **then wait for the Action to finish**, and only then update `{pre|post}_version.txt`. Doing it in any other order causes an OTA loop on boards running 1.8.4 or older.
- Loop guards (since 1.8.5): after a successful flash the target version is saved in NVS (`ota_ver`). If the board still runs a different version (the release does not match `*_version.txt`), it does not flash that target again at boot, on RPC or on the offline check, only on the 24 h check. If the previous boot hung inside OTA (RTC marker), the boot check is skipped once. To retry a bad release, publish a new version number.
- Testing OTA from ThingsBoard: send a one-way RPC whose payload contains `OTA` (for example, the RPC debug terminal widget). It only does something when `*_version.txt` differs from the board's version.
- Updating one station only: each station has its own source folder and `current_version`, while every GitHub Release always uploads both `pre_firmware.bin` and `post_firmware.bin` so `releases/latest` stays valid for both stations. After the Action finishes, update only the target station's `*_version.txt` to match that station's `current_version`.

## Known issues (as of 2026-12-20, firmware 1.9.0)
- No offline buffer: readings taken while both channels are down are lost.
- OTA downloads use `setInsecure()` and MQTT is plain port 1883, so a network attacker could push firmware or read the token.
- A wrong (non-empty) ThingsBoard token makes the board restart every 20 min. It does not open the config portal.
- If NTP briefly returns a time far in the future, measurements stop until the 2 h no-delivery restart.
- Calibration constants `pre_*` / `post_*` are placeholders, and both stations use the same values.

## Conventions
- The user writes in Thai. Reply in Thai.
- Do not change MQTT keys (`ph`, `do`, `version`, `device_type`). ThingsBoard dashboards depend on them.
