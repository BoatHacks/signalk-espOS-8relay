# Implementation Plan: 23 — espOS 0.12.1 → 0.30.0 (staying on ESP-IDF 6.0.3)

Written 2026-12-22 from espOS's CHANGELOG and source. Nothing has been
built yet, so every "expect" below still needs checking.

## Overview
First of two upgrade stages. 0.30.0 is the last espOS release that builds
on ESP-IDF 6.0; 0.31.0 requires 6.1.1. Stopping here means the espOS
behaviour changes can be tested without a toolchain change underneath
them. Plan [24](24-idf-6.1-espos-0.45.md) does the rest.

## What it brings
- The CAN transmit bug is fixed upstream (0.13.0), so
  `components/signalk-espos__espos_n2k/` can be deleted.
- Component checks work for registry installs (0.11.0), so the naming
  workaround and its guards in `CMakeLists.txt` can go.

## Behaviour changes to deal with

| espOS | Change | Effect here |
|---|---|---|
| 0.11.0 | Setup portal no longer raised mid-association | Retest BOOT button and first setup |
| 0.12.0 | Low-memory warning also looks at how low free RAM has been | Internal RAM has been tight before (issue #16); may newly raise the alarm |
| 0.13.0 | No setup access point while another transport has the network | **Ethernet-only boards no longer keep the AP up.** USER_MANUAL §4 and the "Ethernet enabled" setting text say they do |
| 0.13.0 | The setup AP is no longer exempt from the API key once one is set | Changes recovery for a forgotten key; check the BOOT button path |
| 0.17.3 | espOS's web UI is built into the app image | OTA now updates it; the app image grows |
| 0.18.0 | SignalK stream task stack 8192 → 10240 | 2 KB more RAM in use |
| 0.19.0 | espOS's own partition tables grow `nvs` to 128K | None: we ship our own `partitions.csv`. **Leave it at 48K**, OTA never rewrites it |
| 0.23.0 | SignalK backpressure instead of dropping a full ring | Confirm publishing from relay and input paths still never blocks |

## Approach
- Bump every `signalk-espos/*` pin to `0.30.0`, in `main/` and in the
  components' manifests. Keep `idf: ">=6.0.0,<6.1.0"`.
- Delete `components/signalk-espos__espos_n2k/`.
- Delete the workaround block in the top-level `CMakeLists.txt`
  (including the `FATAL_ERROR` guards, which would fire once names
  change). Check the three things it restored: WiFi, SignalK, OTA, plus
  `GET /api/v1/n2k`.
- Regenerate `dependencies.lock`.
- Keep `components/eth_w5500` and `components/espos_tone` for this stage.
  Do **not** require `espos_eth`: `espos_start()` would start it beside
  our own driver.

## Verify
- Configure-time checks pass (`CONFIG_LWIP_MAX_SOCKETS`, WebSocket
  buffer, stack sizes).
- `CONFIG_ESPOS_TIME_RTC_STALE_H=0` and `CONFIG_ESPOS_SK_MAX_META=48`
  still take effect (both symbols still exist in 0.45.1).
- Release workflow still finds the `storage` partition image
  (`--require storage`).
- On the board: WiFi only, Ethernet only, both; SignalK PUT on both
  trees; N2K fast-packet messages arrive whole; web pages `relays.html`
  and `tones.html`; free internal RAM and lowest-ever value against
  0.4.0, noted before upgrading.
- **OTA from a board running 0.4.0** keeps settings and relay state, and
  rollback works.

## Implementation Steps
- [x] Record the 0.4.0 RAM baseline
- [x] Pins, lock file, delete the vendored `espos_n2k` and the workaround
- [x] Build and host tests
- [x] USER_MANUAL (setup access point, API key), SPEC, CHANGELOG
- [ ] Hardware run, including OTA from 0.4.0

## Results, 2026-12-22

- Firmware builds with ESP-IDF 6.0.3: app 0x1b1000 bytes, 74% of the slot free.
- One new setting was needed: `CONFIG_WS_BUFFER_SIZE=2048`.
- `partitions.csv` unchanged.
- Defaults reviewed: `wifi.stall_s` 0, `wifi.portal_online` off, power-cycle
  recovery on; the rest as espOS ships them.
- Host tests not run (they need Linux). Nothing tested on a board.

## Hardware run, 2026-12-22 (v0.5.0-testing.1, board `espos-cf28`, WiFi only)
- OTA from 0.4.0 on the testing channel: installed, confirmed, settings
  kept, SignalK connected without a new access request, relay data on N2K.
- Rollback to 0.4.0 worked with settings intact; reinstall worked.
- Host tests passed in CI.
- Free internal RAM: 0.4.0 70379 bytes (lowest 39828 after 6.5 days);
  testing build 63819 after 6 minutes (lowest 22744, alarm below 12 KB).
- 2026-12-23: SignalK PUT on `electrical.switches.bank.0.8.state` switched
  relay 8 on and off (both requests COMPLETED, board reports source `signalk`).
- RAM after 8.6 hours: 63807 bytes free, lowest still 22744. Health normal.
- Still open: Ethernet only and both, SignalK PUT on the second tree
  (publishing it is off on this board), N2K fast-packet receive, web pages in a
  browser, relay state across OTA (all relays were off), RAM over a day or more.
