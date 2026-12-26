# signalk-espOS-8relay Specification

## 1. Introduction

### 1.1 Purpose

signalk-espOS-8relay is device firmware for the Waveshare ESP32-S3-ETH-8DI-8RO-C
industrial relay board, turning it into a remotely controllable 8-channel
relay/8-input switch bank for a boat's electrical system. It lets a boat
owner switch loads (pumps, lights, pumps, solenoids, horn, etc.) from a
SignalK instrument panel, a mobile app, or a physical NMEA2000 keypad/MFD,
and lets other SignalK/N2K consumers see both relay and digital-input state
(e.g. a bilge float switch) in real time.

It is built as an application on top of [espOS](https://github.com/signalk-espOS/espOS),
which supplies the generic device runtime (networking, SignalK client,
config store, web UI, OTA). This project owns everything specific to the
8DI-8RO board: GPIO mapping, relay behavior, digital-input handling, the
SignalK switch-bank paths, and the NMEA2000 switch-bank PGNs.

### 1.2 Background

- **Board**: Waveshare ESP32-S3-ETH-8DI-8RO-C — ESP32-S3 (dual-core LX7),
  8 isolated relay outputs (≤10A 250VAC / ≤10A 30VDC), 8 isolated digital
  inputs, onboard isolated CAN transceiver, W5500 Ethernet (RJ45), WiFi/BLE,
  USB-C (power + programming).
- **Runtime**: [signalk-espOS/espOS](https://github.com/signalk-espOS/espOS)
  (ESP-IDF 6) — provides config store, WiFi provisioning + captive portal,
  Ethernet, mDNS, SignalK discovery/token/delta stream, web UI over
  LittleFS, signed OTA, and an `espos_n2k` component for NMEA2000 over TWAI.
  This firmware consumes espOS as a component-registry dependency; it does
  not fork or vendor espOS's runtime code.
- **Protocol conventions**: SignalK `electrical.switches.bank.*` path
  convention, and NMEA 2000 PGN 127501 (Binary Switch Bank Status) / 127502
  (Switch Bank Control), which this firmware maps directly to the same
  relay/DI state so the device behaves consistently whether commanded from
  SignalK or from the N2K bus.

### 1.3 Terminology

- **Relay / RO (relay output)** — one of the 8 switched outputs (RO1–RO8).
- **DI (digital input)** — one of the 8 isolated digital inputs (DI1–DI8).
- **Bank** — a set of up to 8 addressable switch-bank channels, identified
  by a bank instance id, per the SignalK/N2K switch-bank convention. This
  device exposes two banks: the **relay bank** (`bankId`, 8 outputs) and
  the **input bank** (`inputBankId`, 8 inputs).
- **Momentary/pulse relay** — a relay configured to auto-return to off N
  milliseconds after being switched on, rather than latching.
- **Fail-safe mode** — a relay's configured behavior (`hold` or
  `default-safe`) when SignalK/network connectivity is lost or the device
  reboots.
- **Override mapping** — an optional configured link where a DI's state
  directly forces a relay's output, independent of SignalK/N2K commands.

## 2. Domain Rules

- Each relay and each digital input occupies one channel number (1–8)
  within its own bank; relay channels and DI channels are reported as two
  separate switch banks (relay bank `bankId`, input bank `inputBankId`),
  per NMEA2000/SignalK convention (a bank is either outputs or inputs, not
  mixed). The two ids must differ, and must not collide with any other
  switch bank on the same N2K bus or SignalK server.
- A relay's live state must always be observable from SignalK (delta) and
  from NMEA2000 (PGN 127501), and must be consistent between the two within
  normal transmission latency — this device is the single source of truth
  for relay state, whichever transport a command arrived on.
- A relay command may originate from: a SignalK PUT, an NMEA2000 PGN 127502
  control message, or (if configured) its mapped DI override. The most
  recent command from any source wins; the firmware does not attempt to
  reconcile simultaneous conflicting commands beyond last-write-wins.
- An override-mapped DI always takes precedence over a stale/absent SignalK
  or N2K command on boot, but a subsequent explicit command from either bus
  overrides the DI-forced state until the DI changes again (see §12 for the
  precedence rule in full).
- Saving settings never switches a relay on. Changing an input's
  `invert`, or linking a relay to an input, changes what is reported but
  fires no override; the relay follows the input from its next real
  change. A relay that is on when it is made momentary starts its pulse
  at that moment, so it switches off after the pulse time.
- If the firmware's relay/input loop stops running for 3 s, the device
  restarts, and relays take their boot state (§3.2). Otherwise a stalled
  loop would leave momentary pulses and the SignalK-loss fail-safe
  without effect.
- Momentary relays always auto-return to off after their configured pulse
  duration regardless of command source, and cannot be configured with
  `fail-safe: hold` (holding a momentary relay on indefinitely across a
  network outage is a non-goal — see §12).
- Two relays may be configured as an **interlocked pair** (issue #8), never
  energized together, e.g. windlass up/down, or a reversing motor's two
  contactors. Switching one relay's coil on while its partner's coil is on
  switches the partner off immediately and defers the first relay's own
  coil-on for `interlockDeadMs` (default 100 ms, 0–2000 ms; §9); the command
  still succeeds, and listeners see the partner go off, then the first relay
  go on once the dead time elapses. A pair only takes effect when both
  relays name each other; a one-sided or self-referencing setting is
  ignored and raises an `espos_health` warning, the same pattern as
  `bankId`/`inputBankId` clashing (§6.3). If boot/hold-restore or a config
  change finds both coils of a pair already on, neither is restored/kept:
  both switch off and a warning is raised. The web UI's "All on" (relay
  page and `PUT /api/v1/relays`) skips every relay in an interlocked pair
  rather than switching one on and fighting this rule over the other. Like
  `wiredNC` (§4, §12), this rule acts on the relay's coil, never the
  reported/commanded (load) state.

## 3. State / Lifecycle Model

### 3.1 State Definitions

Each relay has:
- **Output state**: `on` / `off` (boolean; published as `electrical.switches.bank.<bankId>.<n>.state` and/or its `electrical.controls.*` equivalent).
- **Mode**: `latching` / `momentary` (config).
- **Fail-safe policy**: `hold` / `default-safe` (config; momentary relays
  are implicitly `default-safe`/off).

Each digital input has:
- **Input state**: `on` / `off`, debounced.
- **Override target**: none, or a relay channel it forces.

The device as a whole has a **connectivity state**: `sk-connected`,
`sk-disconnected`, used to evaluate fail-safe policy (N2K bus presence does
not affect fail-safe policy — a live N2K bus is treated as available
control regardless of SignalK connectivity).

### 3.2 Transitions

- `off → on`: via SignalK PUT, PGN 127502, or DI override edge, or boot
  restore (see below).
- `on → off`: same triggers, plus automatic transition for momentary relays
  after the pulse duration elapses.
- On boot: each relay initializes per its fail-safe policy — `hold`
  restores the last persisted state from NVS; `default-safe` forces `off`
  regardless of prior state.
- On SignalK disconnect exceeding the grace period `skLossGraceS`
  (default 30 s, §9): relays with
  `default-safe` policy transition to `off`; `hold` relays are unaffected.
  A `default-safe` relay that is on while a follow input reads on, or
  inside a schedule's "on" window, stays on too: neither would ask again
  until its next change. This never switches a relay on (one switched off
  by a command stays off), and does not apply to momentary relays or to the
  coil of a `wiredNC` relay.
  Reconnection does not itself change relay state (the server must
  re-PUT/re-sync if it wants a particular state).
- Every transition above acts on the relay's coil directly. For a
  `wiredNC` relay (§4), "coil off" is what a real power loss produces, and
  is what keeps that relay's load powered through one — so a `default-safe`
  transition, a boot default, or a de-energized cold-boot coil correctly
  *reports* as `on` for a `wiredNC` relay, not `off`; that report is a
  translation applied only where state is read or commanded, never a
  change to which physical transition happens (§12).

## 4. Data Model

**RelayChannel** (1 per RO, 8 total)
- `channel`: 1–8
- `name`: user label (e.g. "Bilge Pump"), used for SignalK meta/displayName
  and NMEA2000 product-info-adjacent naming where applicable
- `mode`: `latching` | `momentary`
- `pulseMs`: momentary pulse duration (only when `mode: momentary`;
  default 1000 ms)
- `failSafe`: `hold` | `default-safe` (default `default-safe`)
- `overrideDI`: optional DI channel number that force-drives this relay
- `wiredNC`: bool, default `false` — the load is wired to this relay's NC
  (normally-closed) terminal instead of NO. When set, every reported and
  commanded `state` (SignalK, NMEA2000, web UI) is the *load's* state, the
  opposite of the coil: a de-energized coil reads/commands as `on`. This
  translation applies only at that reporting/command boundary — fail-safe
  transitions (§3.2), boot restore, momentary auto-off and `hold`
  persistence all act on the coil directly and are completely unaffected
  by `wiredNC` (see §12). A momentary relay's pulse still just means "flip
  the coil for `pulseMs`"; for a `wiredNC` momentary relay this is a brief
  load-*off* blip rather than load-on.
- `state`: `on` | `off` (runtime, persisted per `failSafe` policy; coil
  level internally, translated for `wiredNC` at the reporting/command
  boundary as above)

**DigitalInputChannel** (1 per DI, 8 total)
- `channel`: 1–8
- `name`: user label
- `invert`: bool, for normally-closed sensors
- `state`: `on` | `off` (runtime, not persisted — always read live)

**DeviceConfig**
- `bankId`: relay bank instance id, 0–252 (default `0`)
- `inputBankId`: input bank instance id, 0–252 (default `1`); must differ
  from `bankId`
- `debounceMs`: digital input debounce time (default `50`)
- `skLossGraceS`: seconds without SignalK before `default-safe` relays
  turn off (default `30`)
- `ethEnabled`: bool, default `true` — use the W5500 Ethernet port (see §9)
- `publishSwitchesTree`: bool, default `true` — publish and accept PUTs on
  `electrical.switches.bank.*` (§6.1)
- `publishControlsTree`: bool, default `false` — publish and accept PUTs on
  `electrical.controls.*` (§6.1a, RFC 0009)
- `relays[8]`, `inputs[8]`: the arrays above

## 5. Sources / Inputs

- **GPIO** — 8 relay driver outputs, 8 opto-isolated digital inputs, read
  (relays through the board's I2C expander, inputs directly); this is the
  ground truth for actual
  hardware state.
- **SignalK server** — delta stream (subscribe not required for control,
  but consumed for reflecting external state changes) and PUT requests via
  espOS's `espos_sk` component.
- **NMEA2000 bus** — PGN 127502 control messages via `espos_n2k`.
- **Local config store** — relay/DI configuration and persisted `hold`
  state, via espOS's `espos_config`.

If SignalK is unreachable, the N2K bus (if present) remains fully
functional for control and status; if N2K is absent/unused, SignalK/WiFi
control is unaffected. The two sources do not depend on each other.

## 6. API Specification

### 6.1 SignalK Paths

The firmware can publish relay/input state under two path trees, each
with its own on/off setting: `electrical.switches.bank.*` (this section,
`publishSwitchesTree`, default on) and `electrical.controls.*` (§6.1a,
`publishControlsTree`, default off). Rules that apply to both:

- Every enabled tree accepts SignalK PUTs for relay channels. With both
  on, a relay can be commanded on either path; both land in the same
  relay, so the usual last-write-wins rule (§2) applies and both trees
  always report the same state.
- Input channels are read-only on every tree (PUT rejected).
- Both trees may be off. The device then publishes nothing to SignalK
  and is controlled only over NMEA2000 (§6.2) and by input overrides;
  espOS's SignalK connection, web UI and OTA keep working.

**`electrical.switches.bank.*`**:

- `electrical.switches.bank.<bankId>.<n>.state` — relay output state
  (n = 1–8), writable via standard SignalK v1 PUT (no v2 switches API
  exists as of SignalK server v2 — confirmed against server docs, see
  §11). Meta delta includes `displayName` from the relay's configured
  `name`.
- `electrical.switches.bank.<inputBankId>.<n>.state` — digital input
  state (n = 1–8), read-only (PUT rejected).
- State values are numbers, `1` (on) and `0` (off), and each channel also
  publishes `<...>.<n>.order` = n, exactly as SignalK's own NMEA 2000
  converter (n2k-signalk) does for PGN 127501, so apps see one format
  whichever way the data arrives. PUT accepts `1`/`0` and `true`/`false`;
  anything else is answered 400.
- Display names are sent as metadata through espOS, which only writes a
  path's metadata on the server when the server has none ("server-side
  edits win"). A rename on the device therefore reaches SignalK apps only
  for paths the server hasn't got metadata for yet; otherwise rename it on
  the server. The `electrical.controls.*` tree's `.name` value always
  follows the device.
- If the SignalK server also reads the NMEA 2000 bus, it derives the same
  `electrical.switches.bank.*` paths from this device's PGN 127501, as a
  second source. This is documented rather than prevented: the user can
  turn off `publishSwitchesTree`, leaving NMEA 2000 as the only route.
- Firmware registers a SignalK PUT handler per relay path, on each
  enabled tree, via espOS's
  `espos_sk_subscribe`/PUT-registration API; it does not implement a
  custom v2-style REST resource, since no such SignalK server API exists
  for switches.
- All paths carry static `manufacturer.name` (`Waveshare`) and
  `manufacturer.model` (`ESP32-S3-ETH-8DI-8RO-C`) meta, per RFC 0009 —
  see RFC-441-DIGITAL-SWITCHING.md.

### 6.1a `electrical.controls.*` tree (RFC 0009, opt-in)

When `publishControlsTree` is enabled (default off — see §9, §12, and
RFC-441-DIGITAL-SWITCHING.md), relay/input state is published under
`electrical.controls.<identifier>`, matching the path
shape proposed in [SignalK/specification#441](https://github.com/SignalK/specification/issues/441).

Internally, and on `electrical.switches.bank.*`, identity stays the
numeric bank id + channel pair (§4). Only the `controls.*` tree uses RFC
0009's string-identifier convention, built as:

- Relay channel `n`: `espOS-instance<bankId>-relay<n>`
- Digital input channel `n`: `espOS-instance<inputBankId>-input<n>`

Each identifier uses the id of the bank the channel actually lives in, so
`electrical.switches.bank.<X>.<n>` and `espOS-instance<X>-…<n>` always
name the same channel. The firmware derives this 1:1 mapping (bank
id + channel + kind ↔ string identifier); it is never separately
configured, so the two trees can never drift apart or collide.

- `electrical.controls.<identifier>.state` (`1`/`0`, as on the switches
  tree; writable via PUT for relay identifiers, read-only for input
  identifiers)
- `electrical.controls.<identifier>.type` = `"switch"` (this board has no dimmers)
- `electrical.controls.<identifier>.name`
- `electrical.controls.<identifier>.meta.displayName`
- `electrical.controls.<identifier>.manufacturer.name` / `.manufacturer.model`

Example: relay channel 3 on bank 12 is `electrical.switches.bank.12.3`
and `electrical.controls.espOS-instance12-relay3`. A PUT to either path
switches the same relay, and both paths then report the new state.

### 6.2 NMEA2000 PGNs

- **127501 Binary Switch Bank Status** — sent on every change and every
  2 s, for the relay bank and (unless its id clashes) the input bank.
  canboat gives no interval for this PGN; 2 s is common practice for
  switch banks. Channels 9–28 are sent as unavailable (3).
- **127502 Switch Bank Control** — acted on for the relay bank's instance
  only. Fields 0/1 switch the channel, like a SignalK PUT; 3 ("take no
  action") and 2 (reserved) are ignored. Control messages for the input
  bank are ignored.
- **126983 Alert / 126985 Alert Text** — an input alarm (plan 10, plan 21)
  also raised on the bus while `n2kAlerts` is on (default): alert type
  Warning/Alarm/Emergency Alarm from the input's severity, category
  Technical, alert id = input channel, data source = this device's NAME,
  instance = `inputBankId`, index = channel, a new occurrence number per
  trip. 126983 every 1 s and 126985 (the SignalK notification's message)
  every 10 s while active (canboat's intervals); on clearing, 126983 state
  Normal three times, 1 s apart, then nothing.
- **126984 Alert Response** — an Acknowledge for one of our active alerts
  (matching NAME, instance, id, type and occurrence) turns it Acknowledged
  until it clears. Temporary silence is not offered; test commands are
  ignored.
- **Network management**, from the NMEA2000 library: address claim
  (60928) with conflict handling, ISO request (59904), product
  information (126996), heartbeat (126993), PGN lists (126464). The last
  claimed source address is kept in NVS so the device returns to it.
- **NAME:** device class 30 "Electrical Distribution", device function 140
  "Load Controller" (canboat), industry group 4 (marine), manufacturer
  code 2046 (unassigned; used by the NMEA2000 library's examples for
  non-certified devices), unique number from the chip's MAC.

### 6.3 Local Config REST (via espOS web UI)

- Extends espOS's existing JSON-Schema-described config store with this
  firmware's settings: `bankId`, `inputBankId`, `debounceMs`,
  `skLossGraceS`, `ethEnabled`, `publishSwitchesTree`,
  `publishControlsTree`, and per-channel relay (`name`, `mode`, `pulseMs`,
  `failSafe`, `overrideDI`) / input (`name`, `invert`) settings. No new
  REST surface or UI framework — same config store, same generated web UI
  form.
- espOS validates each setting on its own and has no way to reject a save
  that breaks a rule spanning two settings. So if `inputBankId == bankId`,
  the save is accepted, the device raises an `espos_health` warning naming
  the problem, and the input bank is not published (SignalK or NMEA2000)
  until the ids differ.

## 7. User Interface

No custom UI. Configuration happens through espOS's existing generic
config web UI (schema-driven form rendered from this firmware's JSON
Schema, per §6.3). Day-to-day relay control happens through whatever
SignalK instrument/app or N2K MFD/keypad the boat already uses — this
firmware does not ship its own control UI.

## 8. Persistence

- **Persisted (NVS, via espOS config store)**: device config (bank id,
  network preference, per-channel name/mode/pulseMs/failSafe/overrideDI/
  wiredNC/invert), and the last commanded state of each `hold`-policy
  relay (coil level, not translated for `wiredNC` — see §4, §12).
- **Ephemeral**: digital input readings, `default-safe` relay state across
  reboot (always resets to off), connectivity state.

## 9. Configuration

User-tunable (via config store, §6.3):
- Relay bank id `bankId` (default `0`) and input bank id `inputBankId`
  (default `1`); must differ from each other
- Digital input debounce `debounceMs` (default `50`), one value for all
  8 inputs
- SignalK-loss grace period `skLossGraceS` (default `30` s), after which
  `default-safe` relays turn off (§3.2)
- Network: Ethernet is preferred whenever it has an address, with WiFi as
  fallback (espOS's fixed rule). Two switches select the other modes:
  espOS's own "Station enabled" WiFi setting (off = Ethernet only), and
  this firmware's `ethEnabled` (off = WiFi only). WiFi's setup access
  point is not raised while Ethernet is connected (espOS's
  `wifi.portal_online`, default off). `ethEnabled` depends on this firmware
  providing its own W5500 driver. espOS's stalled-WiFi restart
  (`wifi.stall_s`) is set to 0 on first boot, because a restart can switch
  relays off.
- Per-relay: name, mode (latching/momentary), pulse duration, fail-safe
  policy, optional DI override source, `wiredNC` (load wired to the NC
  terminal instead of NO; §4, §12), optional interlocked-with relay
  (issue #8; §2, §12)
- `interlockDeadMs`: dead time between an interlocked relay's partner
  switching off and its own coil switching on (default `100` ms, 0–2000;
  §2, §12)
- Per-input: name, invert (NC vs NO sensor)
- `publishSwitchesTree`: bool, default `true` — the
  `electrical.switches.bank.*` tree (§6.1)
- `publishControlsTree`: bool, default `false` — the
  `electrical.controls.*` tree (§6.1a, RFC 0009 compatibility; see
  RFC-441-DIGITAL-SWITCHING.md). Any combination is valid, including both
  off (NMEA2000-only operation).
- `n2kEnable`: bool, default `true` — off: NMEA 2000 is not started
  (nothing sent or received). Needs a restart.
- `n2kAlerts`: bool, default `true` — input alarms also raised as NMEA
  2000 alerts (§6.2). Applies live.
- `ledBrightness`: status LED brightness, 0–100 % (default `10`; 0 = off).
  The LED shows red for a health alarm, amber for a warning, blue while
  not connected to SignalK (only when a SignalK tree is published), green
  otherwise.
- `buzzerOnAlarm`: bool, default `false`. While a health alarm is active,
  the buzzer repeats "ESP" and the last octet of the device's IP address
  in Morse (80 ms unit, 5 s between rounds), so the complaining board can
  be told apart from others. Without an address it sends "ESP AP",
  meaning "join my setup access point". Off by
  default so a new board never beeps unannounced.

Fixed (not user-tunable, board/firmware constants):
- Channel count (8 relays, 8 inputs)
- GPIO pin mapping to physical RO/DI terminals
- NMEA2000 PGN set supported (127501/127502, alerts 126983/126984/126985)

## 10. MVP Scope

### 10.1 MVP Features

- Relay on/off control via SignalK PUT and via NMEA2000 PGN 127502.
- Relay state published via SignalK delta and PGN 127501.
- Digital input state published via SignalK delta and PGN 127501 (separate
  input bank).
- Per-relay momentary/pulse mode.
- Per-relay fail-safe policy (hold vs. default-safe).
- Per-DI-to-relay override mapping.
- SignalK meta (displayName) for relay/input names.
- NMEA2000 product info / device class declaration for switch bank.
- Configuration via espOS's existing config web UI/store.
- Ethernet-preferred-with-WiFi-fallback networking (built on espOS).

### 10.2 Post-MVP / Deferred

- Multi-relay group/scene control (e.g. "all off") — not needed until
  real usage shows a pattern; keep MVP to per-channel control.
- Local scheduling/timers (e.g. time-of-day relay control) — **shipped**
  (issue #9, plan 16): built on the board using the PCF85063 real-time
  clock, so schedules work without a SignalK server, per the 2026-09-25
  decision.
- Interlock logic: **pairwise interlocks (two relays never on together)
  shipped** (issue #8, plan 15; §2). Multi-condition rules stay deferred
  until a real use case needs them.
- RS232/expansion header support — the board exposes an expansion GPIO
  header not used by this spec at all; out of scope entirely, not just
  deferred.

## 11. References

- [signalk-espOS/espOS](https://github.com/signalk-espOS/espOS) — runtime this firmware builds on.
- [Waveshare ESP32-S3-ETH-8DI-8RO-C wiki](https://www.waveshare.com/wiki/ESP32-S3-ETH-8DI-8RO-C) — board hardware reference.
- [SignalK PUT Requests spec](https://signalk.org/specification/1.7.0/doc/put.html)
- [SignalK REST/v2 API docs](https://demo.signalk.org/documentation/Developing/REST_APIs.html) — confirms no dedicated v2 switches endpoint exists (checked during this brainstorm); v1 PUT-on-path is the correct mechanism.
- NMEA 2000 PGN 127501 (Binary Switch Bank Status) and PGN 127502 (Switch
  Bank Control) — standard switch bank PGNs.

## 12. Design Decisions

- **SignalK v1 PUT over a custom or v2 API**: researched during this
  brainstorm — SignalK server v2's REST APIs (Autopilot, Course, History,
  Radar, Resources, Notifications, BLE) do not include an electrical
  switches resource. Standard v1 PUT-on-path is therefore both the only
  option and the conventional one; it also interoperates with existing
  SignalK switch-bank instruments without this firmware needing to
  document a bespoke API.
- **`electrical.switches.bank.*` over a flat custom path**: chosen because
  it matches the NMEA2000 switch-bank PGN semantics 1:1, so the SignalK
  and N2K representations of a relay are the same concept at two
  transports, not two separate models that need reconciling.
- **espOS as a dependency, not a fork**: espOS explicitly positions itself
  as "not a sensor framework" and expects device-specific logic to sit on
  top via its component registry. Vendoring/forking it would create
  merge/update pain for no benefit, since none of its runtime code needs
  board-specific changes.
- **Last-write-wins across command sources**: simplest correct behavior
  for a device with three possible command origins (SK, N2K, DI override)
  and no natural priority order between SK and N2K. DI override is
  special-cased to apply only on boot / DI edge, not continuously, so an
  explicit SK/N2K command can still control the relay afterward — this
  avoids a DI override silently fighting every subsequent remote command.
- **Two independently switchable path trees, both writable**:
  SignalK/specification#441 ("RFC 0009: Digital Switching") proposes a
  separate `electrical.controls.*` tree for digital switching devices,
  which the accepted `electrical.switches.bank.*` convention doesn't
  share. The RFC is open, unmerged and undiscussed, so `switches.bank.*`
  is on by default and `controls.*` is off by default, but each has its
  own toggle. Every enabled tree accepts relay PUTs. This does not create
  two sources of truth: both trees are views of the one relay state held
  in `relay_ctrl`, so a PUT on either path updates both. Both trees off is
  allowed, for installs that want NMEA2000-only control but still use
  espOS for OTA and the web UI. Internal identity stays numeric bank id + channel; the
  `controls.*` tree alone is addressed with RFC 0009's string-identifier
  shape (`espOS-instance<bankId>-relay<n>` /
  `espOS-instance<inputBankId>-input<n>`), derived deterministically from
  bank id + channel + kind so the mapping between the two trees can never
  drift or collide. Full comparison and rationale in
  RFC-441-DIGITAL-SWITCHING.md.
- **Separately configurable input bank id**: inputs get their own
  `inputBankId` (default `1`) rather than a derived `bankId + 1`. A
  derived id would force boards on the same boat to keep bank ids at least
  2 apart; a separate setting lets each bank be placed freely.
- **Fixed default bank ids (`0` / `1`), not MAC-derived**: predictable
  and easy to document. The cost is that a second board on the same boat
  collides with the first until someone reconfigures it; reconfiguring
  bank ids is a required setup step when installing more than one board.
- **Single global debounce (50 ms default)**: one configurable value for
  all 8 inputs is enough for MVP; per-input debounce can be added later
  if a mix of fast and slow/noisy sensors needs it. The default should be
  checked against a real float switch once hardware is available.
- **Momentary relays can't be `hold`**: holding a pulsed/momentary output
  on indefinitely across a fail-safe "hold last state" reboot would mean a
  horn or pump-test relay could stick on for an unbounded time with no
  bus activity — treated as unsafe by construction rather than a
  configuration a user could accidentally select.
- **`wiredNC` translates only at the reporting/command boundary, never in
  fail-safe/boot/momentary/`hold` logic** (issue #13): a NC-wired load
  (e.g. a bilge pump or nav light meant to keep running through total
  power loss) depends on "coil de-energized" to stay powered exactly the
  way a real power loss leaves it. If `default-safe`, boot restore,
  momentary auto-off or `hold` persistence routed through the `wiredNC`
  translation instead of driving the coil directly, a NC-wired relay
  would lose exactly the protection it was wired that way to get — and
  only surface the mistake during a real emergency. So `relay_ctrl`'s
  internal coil-level state (`s.mask`) is never translated; only its
  public get/set/PUT surface is, mirroring `invert`'s existing translation
  in `input_sense`. `wiredNC` + momentary is allowed and translated the
  same way, with no special-casing: a pulse always means "flip the coil
  for `pulseMs`", which for a `wiredNC` momentary relay is a brief
  load-off blip rather than load-on (e.g. momentarily killing power to
  reset something downstream) — unusual but real, and more predictable
  than rejecting or silently reinterpreting the combination.
- **Interlocked pairs act on the coil, never the `wiredNC`-translated
  state** (issue #8, decided 2026-09-28, predating this plan's original
  writing, it landed after issue #13): a reversing-motor contactor pair
  must never be physically energized together regardless of which
  terminal a load happens to be wired to on either relay; that is a fact
  about the coils, not about what SignalK/NMEA2000/the relay page reports
  or commands. So interlock enforcement, like fail-safe/boot/momentary/
  `hold` (§3.2, §4, §12), sits below `wiredNC`'s translation boundary,
  reading and switching `relay_ctrl`'s internal coil-level state directly.
  "Relay A while relay B is on" throughout this spec means "A's coil while
  B's coil is energized."
- **Two interlocked relays' input overrides both reading "on" at boot are
  left to the normal live enforcement, not a dedicated "restore neither"
  path** (issue #8, decided 2026-09-28): `input_sense` applies every
  override once, in channel order, right after the first debounce settle.
  Suppressing a conflicting pair there instead of letting the standard
  kill-partner/pending-on rule run would need a boot-aware code path
  threaded through `input_sense`, `main.c` and `relay_ctrl` for a case
  that never violates the actual safety invariant: the accepted outcome is
  that one relay may briefly energize and then de-energize before the
  other settles on after the dead time, exactly as it would for the same
  two commands from any other source, never both coils on together. Only
  the *stored/restored* both-on case (older firmware's saved mask, or a
  config change that just paired up two relays already on) gets the
  stricter "restore/keep neither, and warn" treatment, since there the
  alternative is a corrupt state, not a resolvable live command sequence.
