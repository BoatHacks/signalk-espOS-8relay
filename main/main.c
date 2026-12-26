#include <string.h>

#include <stdio.h>

#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_flash.h"
#if CONFIG_SPIRAM
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#endif
#include "esp_console.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "espos.h"
#include "espos_config.h"
#include "espos_event.h"
#include "espos_health.h"
#include "espos_net.h"
#include "espos_sk.h"
#include "espos_time.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "board.h"
#include "button_hw.h"
#include "button_logic.h"
#include "counters.h"
#include "counters_hw.h"
#include "device_config.h"
#include "eth_w5500.h"
#include "espos_wifi.h"
#include "indicator.h"
#include "input_hw.h"
#include "input_sense.h"
#include "n2k_bridge.h"
#include "position.h"
#include "position_n2k.h"
#include "position_sk.h"
#include "relay_ctrl.h"
#include "relay_hw.h"
#include "rtc_hw.h"
#include "rtc_pcf85063.h"
#include "schedule_eval.h"
#include "sk_bridge.h"
#include "sk_espos.h"
#include "web_ui.h"

static const char *TAG = "app";

// Where boards look for updates unless someone sets another source. The
// release workflow keeps it current (USER_MANUAL.md section 3.3).
#define OTA_MANIFEST_URL "https://raw.githubusercontent.com/BoatHacks/signalk-espOS-8relay/ota/manifest.json"

#define TICK_MS 10
#define IO_STALL_MS 2000        // raise espOS's taskStalled alarm after this
#define IO_RESTART_US 3000000LL // restart if the I/O loop is silent this long
// The BOOT-button chirps (plan 19) are requested right before the restart,
// which then waits for the chirp's own length plus this margin (the
// indicator task's 10 ms polling loop has to pick it up first), capped at
// RESTART_CHIRP_MAX_MS so an overly long library tone can't hold off the
// restart indefinitely. The wait runs on a one-shot esp_timer, not io_task:
// blocking io_task for longer than IO_STALL_MS raises the taskStalled alarm,
// which cuts the chirp off, and the shipped portal/reset tones are ~2 s.
#define RESTART_CHIRP_MARGIN_MS 300
#define RESTART_CHIRP_MAX_MS 10000

static TaskHandle_t s_io_task;
static volatile int64_t s_io_alive_us;
static button_state_t s_button;
static button_hw_t s_button_hw;
static bool s_button_hw_ok;
// The PCF85063 RTC (issue #9, plan 16): created and 24h-mode-initialised in
// start_io(), before the network, sharing relay_hw's I2C bus (board_i2c.h).
// espos_time_set() itself can't run that early -- it requires
// espos_time_start(), which espos_start_network() only reaches after
// start_io() returns -- so app_main() reads the chip and hands the value to
// espos_time_set() right after espos_start() comes back, still well before
// any transport actually has a link.
static bool s_rtc_ok;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

// ------------------------------------------------ wiring between modules

static esp_err_t input_override(uint8_t relay, input_action_t action)
{
    if (action == INPUT_ACTION_TOGGLE) {
        return relay_ctrl_toggle(relay, RELAY_SRC_INPUT);
    }
    return relay_ctrl_set(relay, action == INPUT_ACTION_ON, RELAY_SRC_INPUT);
}

static esp_err_t sk_set_relay(uint8_t relay, bool on)
{
    return relay_ctrl_set(relay, on, RELAY_SRC_SK);
}

static esp_err_t n2k_set_relay(uint8_t relay, bool on)
{
    return relay_ctrl_set(relay, on, RELAY_SRC_N2K);
}

static esp_err_t web_set_relay(uint8_t relay, bool on)
{
    return relay_ctrl_set(relay, on, RELAY_SRC_WEB);
}

static esp_err_t schedule_set_relay(uint8_t relay, bool on)
{
    return relay_ctrl_set(relay, on, RELAY_SRC_SCHEDULE);
}

// SignalK stayed away past the grace period. Runs on io_task (from
// sk_bridge_tick()), which also polls the inputs and ticks the schedules.
static void sk_lost(void)
{
    relay_ctrl_sk_lost(input_sense_held_relays() | schedule_eval_held_relays());
}

// Short, stable names: the relay page shows them and the log prints them.
static const char *source_name(relay_source_t src)
{
    switch (src) {
    case RELAY_SRC_SK: return "signalk";
    case RELAY_SRC_N2K: return "nmea2000";
    case RELAY_SRC_INPUT: return "input";
    case RELAY_SRC_PULSE_END: return "pulse";
    case RELAY_SRC_FAILSAFE: return "failsafe";
    case RELAY_SRC_WEB: return "web";
    case RELAY_SRC_MAX_ON: return "maxOn";
    case RELAY_SRC_INTERLOCK: return "interlock";
    case RELAY_SRC_SCHEDULE: return "schedule";
    case RELAY_SRC_CONFIG: return "settings";
    }
    return "unknown";
}

// The relay page's status line.
static void web_status(web_ui_status_t *out)
{
    snprintf(out->version, sizeof(out->version), "%s", esp_app_get_description()->version);

    espos_net_status_t net = {0};
    espos_net_get_status(&net);
    snprintf(out->hostname, sizeof(out->hostname), "%s", net.hostname);
    out->net_up = net.up;
    snprintf(out->net_iface, sizeof(out->net_iface), "%s", espos_net_if_str(net.iface));
    snprintf(out->ip, sizeof(out->ip), "%s", net.ip);

    espos_sk_ws_status_t sk = {0};
    espos_sk_ws_get_status(&sk);
    out->sk_enabled = sk.enabled;
    out->sk_connected = sk.connected;
    espos_sk_server_t srv = {0};
    if (espos_sk_get_server(&srv) == ESP_OK && srv.host[0]) {
        snprintf(out->sk_server, sizeof(out->sk_server), "%s:%u", srv.host, srv.port);
    }

    n2k_bridge_status_t n2k = {0};
    n2k_bridge_get_status(&n2k);
    out->n2k_started = n2k.started;
    out->n2k_address = n2k.address;
    out->n2k_traffic = n2k.traffic;

    // The page's Clock section. Setting the time goes straight to espOS's
    // own PUT /api/v1/time (ESPOS_TIME_SRC_MANUAL); on_time_synced() below
    // then writes it to the PCF85063 like any other sync.
    espos_time_parts_t local = {0};
    out->clock_synced = espos_time_is_synced() && espos_time_parts(&local) == ESP_OK;
    if (out->clock_synced) {
        snprintf(out->clock_source, sizeof(out->clock_source), "%s", espos_time_src_str(espos_time_source()));
        out->clock_unix_ms = espos_time_now_ms();
        snprintf(out->clock_local, sizeof(out->clock_local), "%04d-%02u-%02u %02u:%02u:%02u", (int)local.year,
                 (unsigned)local.month, (unsigned)local.day, (unsigned)local.hour, (unsigned)local.minute,
                 (unsigned)local.second);
        out->clock_utc_offset_s = local.utc_offset_s;
    }
    const char *tz = espos_time_tz();
    snprintf(out->clock_tz, sizeof(out->clock_tz), "%s", tz ? tz : "");
    out->rtc_ok = s_rtc_ok;
}

// Counters getters for sk_bridge / web_ui (plan 11, issue #4): every source
// that can switch a relay or report an input goes through the listeners
// below, so counters_on_change() there sees every one of them.
static void relay_counters_get(uint8_t channel, uint32_t *cycles, uint32_t *runtime_s)
{
    counters_get(COUNTERS_RELAY, channel, now_ms(), cycles, runtime_s);
}

static void input_counters_get(uint8_t channel, uint32_t *cycles, uint32_t *runtime_s)
{
    counters_get(COUNTERS_INPUT, channel, now_ms(), cycles, runtime_s);
}

static void reset_relay_counters(uint8_t channel)
{
    counters_reset(COUNTERS_RELAY, channel, now_ms());
}

static void reset_input_counters(uint8_t channel)
{
    counters_reset(COUNTERS_INPUT, channel, now_ms());
}

// A clean restart (OTA, a settings restart): flush counters now rather than
// wait for the periodic throttle, so a deliberate restart never loses
// counting (plan 11).
static void counters_shutdown_flush(void)
{
    counters_flush_now(now_ms());
}

static void on_relay_change(uint8_t channel, bool on, relay_source_t src, uint8_t mask, void *arg)
{
    ESP_LOGI(TAG, "relay %u %s by %s", channel, on ? "on" : "off", source_name(src));
    if (src == RELAY_SRC_CONFIG) {
        counters_resync(COUNTERS_RELAY, channel, on, now_ms());
    } else {
        counters_on_change(COUNTERS_RELAY, channel, on, now_ms());
    }
    web_ui_relay_changed(channel, source_name(src));
    sk_bridge_relay_changed(channel);
    n2k_bridge_state_changed();
    if (relay_ctrl_is_momentary(channel)) {
        // A pulse's end always chirps, even when the timer ran it out
        // (RELAY_SRC_PULSE_END): that's the normal way a pulse finishes,
        // unlike a latching relay's automatic changes.
        bool should_chirp = on ? relay_ctrl_source_chirps(src)
                                : (relay_ctrl_source_chirps(src) || src == RELAY_SRC_PULSE_END);
        if (should_chirp) {
            indicator_play_relay_pulse_tone(channel, on);
        }
    } else if (relay_ctrl_source_chirps(src)) {
        indicator_play_relay_tone(channel, on);
    }
}

static void on_input_change(uint8_t channel, bool on, uint8_t mask, void *arg)
{
    // input_sense's first settled reading after boot arrives here too (its
    // listeners have no separate "boot" call): counters_on_change() treats
    // a channel's first-ever report as a seed, not a cycle, so that's
    // handled without special-casing it here.
    counters_on_change(COUNTERS_INPUT, channel, on, now_ms());
    sk_bridge_input_changed(channel, on);
    n2k_bridge_state_changed();
    indicator_set_inputs(mask);
    indicator_play_input_tone(channel, on);
}

static void on_sk_stream(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    sk_bridge_stream_changed(id == ESPOS_EVENT_SK_STREAM_CONNECTED);
}

// Keep the RTC current so the next boot (or a power cut before SNTP/SignalK
// catch up again) still has a good time to start from. Skip our own source:
// writing back what we just read from the chip is a pointless I2C round
// trip, not a correctness issue either way (plan 16).
static void on_time_synced(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (!s_rtc_ok || !data) {
        return;
    }
    const espos_event_time_t *ev = data;
    if ((espos_time_src_t)ev->source == ESPOS_TIME_SRC_RTC) {
        return;
    }
    esp_err_t err = rtc_pcf85063_set_time(ev->unix_ms);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RTC write-back failed: %s", esp_err_to_name(err));
    }
}

// Per changed key, on the writer's task: just wake the I/O task, which
// reloads once however many keys changed.
static void on_config_change(const char *ns, const char *key, void *arg)
{
    if (s_io_task && strcmp(ns, DEVICE_CONFIG_NS) == 0) {
        xTaskNotifyGive(s_io_task);
    }
    // The captive portal's own page does not turn the station back on when
    // a network is saved (confirmed on hardware, plan 14) -- there is a
    // separate "station enabled" box a person must also tick, easy to miss
    // on a board they are trying to recover after losing network access.
    // Do it here instead, but only while the portal is actually open: a
    // network slot edited from the normal settings page, with the station
    // deliberately off (e.g. an Ethernet-only setup), must not be flipped
    // back on as a side effect.
    if (strcmp(ns, "wifi") == 0 && strncmp(key, "ssid", 4) == 0) {
        espos_wifi_status_t wst = {0};
        bool sta_enabled = true;
        if (espos_wifi_get_status(&wst) == ESP_OK && wst.sm.portal_active &&
            espos_config_get_bool("wifi", "sta_enabled", &sta_enabled) == ESP_OK && !sta_enabled) {
            ESP_LOGI(TAG, "network saved while the portal was open: turning the station back on");
            espos_config_set_bool("wifi", "sta_enabled", true);
        }
    }
}

static esp_timer_handle_t s_restart_timer;
static bool s_restart_pending;  // io_task only

static void restart_cb(void *arg)
{
    esp_restart();
}

// Plays `event`'s chirp, then restarts once it has finished (see
// RESTART_CHIRP_MARGIN_MS). Returns straight away; from here on io_task only
// keeps the health watch fed and ends the pulses and on-time limits that fall
// due. Otherwise it does no I/O, as if it were blocked until the restart (no
// relay switching on, no hold-state or counter saves that could undo a
// factory reset, no further button actions).
static void restart_after_chirp(indicator_event_t event)
{
    s_restart_pending = true;
    uint32_t ms = indicator_play_event(event) + RESTART_CHIRP_MARGIN_MS;
    if (ms > RESTART_CHIRP_MAX_MS) {
        ms = RESTART_CHIRP_MAX_MS;
    }
    const esp_timer_create_args_t args = {.callback = restart_cb, .name = "restart"};
    if (esp_timer_create(&args, &s_restart_timer) != ESP_OK ||
        esp_timer_start_once(s_restart_timer, (uint64_t)ms * 1000) != ESP_OK) {
        ESP_LOGE(TAG, "restart timer unavailable; restarting now");
        esp_restart();
    }
}

// BOOT button actions (plan 14, issue #7). Both restart so the relays take
// their fail-safe/boot rules (SPEC.md §3.2) rather than being left in
// whatever state a settings change happened to catch them in.
static void do_reopen_portal(void)
{
    ESP_LOGW(TAG, "BOOT button: reopening the setup access point");
    // espOS 0.10.3 has no public "start the portal now" call; with the
    // station off, it opens its portal instead of trying to connect.
    espos_config_set_bool("wifi", "sta_enabled", false);
    restart_after_chirp(INDICATOR_EVENT_PORTAL);
}

static void do_factory_reset(void)
{
    ESP_LOGW(TAG, "BOOT button: factory reset");
    // Not covered by espos_config_factory_reset(): the relays' persisted
    // `hold` state (its own NVS namespace, not espos_config) and the
    // SignalK token (factory means everything -- the board must be
    // approved on the server again).
    relay_hw_clear_hold_state();
    espos_sk_forget_token();
    espos_config_factory_reset();
    restart_after_chirp(INDICATOR_EVENT_FACTORY_RESET);
}

static void button_poll(void)
{
    if (!s_button_hw_ok) {
        return;
    }
    button_feedback_t feedback;
    const button_action_t action =
        button_logic_update(&s_button, s_button_hw.read(s_button_hw.ctx), now_ms(), &feedback);

    static const indicator_override_t override_of[] = {
        [BUTTON_FEEDBACK_NONE] = INDICATOR_OVERRIDE_NONE,
        [BUTTON_FEEDBACK_PORTAL] = INDICATOR_OVERRIDE_PORTAL,
        [BUTTON_FEEDBACK_RESET] = INDICATOR_OVERRIDE_RESET,
    };
    indicator_set_override(override_of[feedback]);

    switch (action) {
    case BUTTON_ACTION_PORTAL: do_reopen_portal(); break;
    case BUTTON_ACTION_RESET: do_factory_reset(); break;
    case BUTTON_ACTION_NONE: break;
    }
}

// Relay pulses, flash saves, input polling and the SignalK-loss timer.
// If this loop stalls, pulses stop ending and the fail-safe stops firing, so
// the device restarts within IO_RESTART_US (io_supervisor) and relays take
// their boot state. espOS's task watchdog (30 s) is the backstop.
// static: device_config_t now carries the tone_patterns table (up to
// ~4 KB), far too big for a local on io_task's 4 KB stack. start_io()
// seeds it before io_task exists; after that io_task is the only writer,
// and schedule_tick() (also io_task) only reads it.
static device_config_t s_cfg;
static uint32_t s_last_schedule_tick_ms;

// Schedules run at their own, much coarser rate (plan 16): minute-
// resolution settings have no use for relay_ctrl's 10 ms tick, and
// espos_time_parts()/sun_times() are needlessly expensive to call that
// often. Called from io_task, at most once a second.
static void schedule_tick(uint32_t now)
{
    if (now - s_last_schedule_tick_ms < 1000) {
        return;
    }
    s_last_schedule_tick_ms = now;

    bool time_valid = espos_time_is_synced();
    espos_time_parts_t local = {0};
    if (time_valid && espos_time_parts(&local) != ESP_OK) {
        time_valid = false;  // defensive: a read failure is "no valid time", not a crash
    }
    double lat = 0, lon = 0;
    if (time_valid) {
        position_get(&s_cfg, now, &lat, &lon);
    }
    schedule_eval_tick(&s_cfg, time_valid, &local, lat, lon);
}

static void io_task(void *arg)
{
    ESP_ERROR_CHECK(espos_health_watch_task("io", IO_STALL_MS));
    for (;;) {
        espos_health_kick();
        s_io_alive_us = esp_timer_get_time();
        if (s_restart_pending) {
            relay_ctrl_expire();
            vTaskDelay(pdMS_TO_TICKS(TICK_MS));
            continue;
        }
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TICK_MS)) > 0) {
            if (device_config_load(&s_cfg) == ESP_OK) {
                // Unlike bank_id/input_bank_id (restart_required), a bad
                // r<n>_interlock setting takes effect live: re-check it on
                // every save, not just at boot (issue #8), so the warning
                // tracks the config instead of lagging a restart behind.
                device_config_report_health(&s_cfg);
                relay_ctrl_update_config(&s_cfg);
                input_sense_update_config(&s_cfg);
                sk_bridge_update_config(&s_cfg);
                n2k_bridge_update_config(&s_cfg);
                indicator_update_config(&s_cfg);
                web_ui_update_config(&s_cfg);
            }
        }
        relay_ctrl_tick();
        input_sense_poll();
        button_poll();
        sk_bridge_tick();
        counters_tick(now_ms());
        schedule_tick(now_ms());
    }
}

static void io_supervisor(void *arg)
{
    if (esp_timer_get_time() - s_io_alive_us > IO_RESTART_US) {
        ESP_LOGE(TAG, "I/O loop stalled; restarting so relays return to their boot state");
        esp_restart();
    }
}

#if CONFIG_SPIRAM
// cJSON builds trees of many small allocations, which the 16 KB PSRAM
// threshold keeps in internal RAM. espOS parses and re-prints its whole
// settings schema (~47 KB) that way on every settings page load, which ran
// internal RAM out (ESP_ERR_NO_MEM). JSON is never touched from interrupts,
// so all of it can live in PSRAM; internal RAM is the fallback. The hooks
// are global: they cover espOS's JSON as well as ours.
static void *json_malloc(size_t size)
{
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static void json_to_psram(void)
{
    cJSON_Hooks hooks = {.malloc_fn = json_malloc, .free_fn = heap_caps_free};
    cJSON_InitHooks(&hooks);
}
#endif

// What esptool's chip report says, in the boot log: which PSRAM (if any) is
// inside the chip package decides the PSRAM mode a build must use, and a
// wrong mode stops the chip at boot.
static void log_chip_info(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t psram_cap = 0, psram_vendor = 0, flash_cap = 0, pkg = 0;
    esp_efuse_read_field_blob(ESP_EFUSE_PSRAM_CAP, &psram_cap, ESP_EFUSE_PSRAM_CAP[0]->bit_count + 1);
    esp_efuse_read_field_blob(ESP_EFUSE_PSRAM_VENDOR, &psram_vendor, 2);
    esp_efuse_read_field_blob(ESP_EFUSE_FLASH_CAP, &flash_cap, 3);
    esp_efuse_read_field_blob(ESP_EFUSE_PKG_VERSION, &pkg, 3);
    uint32_t flash_bytes = 0;
    esp_flash_get_size(NULL, &flash_bytes);

    // eFuse encodings from ESP-IDF's esp32s3 esp_efuse_table.csv.
    static const char *const psram_mb[] = {"none", "8 MB", "2 MB", "16 MB", "4 MB"};
    static const char *const vendor[] = {"none", "AP 3.3 V", "AP 1.8 V", "?"};
    static const char *const flash_mb[] = {"none", "8 MB", "4 MB"};
    const char *mode = "no PSRAM in the chip package (a separate PSRAM chip can't be seen from here)";
    if (psram_cap == 1 || psram_cap == 3) {
        mode = "octal (ESP32-S3R8/R8V/R16V)";
    } else if (psram_cap == 2 || psram_cap == 4) {
        mode = "quad (ESP32-S3R2)";
    }
    ESP_LOGI(TAG, "chip: model %d rev v%d.%d, %d cores, package %lu, features 0x%lx%s%s", (int)chip.model,
             chip.revision / 100, chip.revision % 100, chip.cores, (unsigned long)pkg, (unsigned long)chip.features,
             (chip.features & CHIP_FEATURE_EMB_PSRAM) ? " (embedded PSRAM)" : "",
             (chip.features & CHIP_FEATURE_EMB_FLASH) ? " (embedded flash)" : "");
    ESP_LOGI(TAG, "chip: in-package PSRAM %s, vendor %s -> %s",
             psram_cap < 5 ? psram_mb[psram_cap] : "?", vendor[psram_vendor & 3], mode);
#if CONFIG_SPIRAM
    char psram[32];
    if (esp_psram_is_initialized()) {
        snprintf(psram, sizeof(psram), "on, %u MB in use", (unsigned)(esp_psram_get_size() >> 20));
    } else {
        snprintf(psram, sizeof(psram), "on, but not found");
    }
#else
    const char *psram = "off";
#endif
    ESP_LOGI(TAG, "chip: in-package flash %s, flash chip %lu MB; PSRAM in this build: %s",
             flash_cap < 3 ? flash_mb[flash_cap] : "?", (unsigned long)(flash_bytes >> 20), psram);
}

// espOS ships with no manifest URL. Fill in this project's, once: an empty
// URL is also how someone opts out of manifest checks, so after the first
// boot with this firmware an emptied URL stays empty.
static void default_ota_manifest(void)
{
    nvs_handle_t h;
    if (nvs_open("app", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    uint8_t done = 0;
    if (nvs_get_u8(h, "ota_url_set", &done) != ESP_OK || !done) {
        char url[8] = "";
        espos_config_get_str("ota", "manifest_url", url, sizeof(url), NULL);
        if (url[0] == '\0' && espos_config_set_str("ota", "manifest_url", OTA_MANIFEST_URL) == ESP_OK) {
            ESP_LOGI(TAG, "update manifest: %s", OTA_MANIFEST_URL);
        }
        nvs_set_u8(h, "ota_url_set", 1);
        nvs_commit(h);
    }
    nvs_close(h);
}

// espOS restarts the board once after wifi.stall_s without a WiFi connection
// (1800 s by default). Out of range with no Ethernet, that would drop relays
// set to "off after restart", so this board ships with it off. Written once,
// so a value the owner sets later stays.
static void default_wifi_stall(void)
{
    nvs_handle_t h;
    if (nvs_open("app", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    uint8_t done = 0;
    if ((nvs_get_u8(h, "stall_set", &done) != ESP_OK || !done) &&
        espos_config_set_i32("wifi", "stall_s", 0) == ESP_OK) {
        nvs_set_u8(h, "stall_set", 1);
        nvs_commit(h);
    }
    nvs_close(h);
}

#if CONFIG_APP_DEBUG_CONSOLE
static int cmd_wifi_sta(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "on") != 0 && strcmp(argv[1], "off") != 0)) {
        printf("usage: wifi_sta <on|off>\n");
        return 1;
    }
    esp_err_t err = espos_config_set_bool("wifi", "sta_enabled", strcmp(argv[1], "on") == 0);
    printf("wifi_sta %s: %s\n", argv[1], esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int cmd_buzz(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "on") != 0 && strcmp(argv[1], "off") != 0)) {
        printf("usage: buzz <on|off>\n");
        return 1;
    }
    esp_err_t err = espos_config_set_bool("swbank", "buzzer_event", strcmp(argv[1], "on") == 0);
    printf("buzz %s: %s\n", argv[1], esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int cmd_relay(int argc, char **argv)
{
    if (argc != 3) {
        printf("usage: relay <1-8> <on|off|toggle>\n");
        return 1;
    }
    char *end = NULL;
    long ch = strtol(argv[1], &end, 10);
    if (*end != '\0' || ch < 1 || ch > 8) {
        printf("usage: relay <1-8> <on|off|toggle>\n");
        return 1;
    }
    esp_err_t err;
    if (strcmp(argv[2], "toggle") == 0) {
        err = relay_ctrl_toggle((uint8_t)ch, RELAY_SRC_WEB);
    } else if (strcmp(argv[2], "on") == 0) {
        err = relay_ctrl_set((uint8_t)ch, true, RELAY_SRC_WEB);
    } else if (strcmp(argv[2], "off") == 0) {
        err = relay_ctrl_set((uint8_t)ch, false, RELAY_SRC_WEB);
    } else {
        printf("usage: relay <1-8> <on|off|toggle>\n");
        return 1;
    }
    printf("relay %ld %s: %s\n", ch, argv[2], esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int cmd_cfg(int argc, char **argv)
{
    if (argc != 4) {
        printf("usage: cfg <ns> <key> <string-value>\n");
        return 1;
    }
    esp_err_t err = espos_config_set_str(argv[1], argv[2], argv[3]);
    printf("cfg %s.%s = %s: %s\n", argv[1], argv[2], argv[3], esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int cmd_inputs(int argc, char **argv)
{
    uint8_t mask = input_sense_get_mask();
    printf("inputs:");
    for (int i = 0; i < 8; i++) {
        printf(" %d=%s", i + 1, (mask & (1 << i)) ? "on" : "off");
    }
    printf("\n");
    return 0;
}

static void start_debug_console(void)
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "espos>";
    esp_console_dev_usb_serial_jtag_config_t usb_jtag_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&usb_jtag_config, &repl_config, &repl));

    const esp_console_cmd_t wifi_sta_cmd = {
        .command = "wifi_sta",
        .help = "wifi_sta <on|off>: toggle wifi.sta_enabled",
        .func = cmd_wifi_sta,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&wifi_sta_cmd));
    const esp_console_cmd_t buzz_cmd = {
        .command = "buzz",
        .help = "buzz <on|off>: toggle swbank.buzzer_event",
        .func = cmd_buzz,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&buzz_cmd));
    const esp_console_cmd_t relay_cmd = {
        .command = "relay",
        .help = "relay <1-8> <on|off|toggle>: switch a relay, as if from the relay page",
        .func = cmd_relay,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&relay_cmd));
    const esp_console_cmd_t cfg_cmd = {
        .command = "cfg",
        .help = "cfg <ns> <key> <string-value>: set any string/enum config key",
        .func = cmd_cfg,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cfg_cmd));
    const esp_console_cmd_t inputs_cmd = {
        .command = "inputs",
        .help = "inputs: report each digital input's current state",
        .func = cmd_inputs,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&inputs_cmd));
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
}
#endif // CONFIG_APP_DEBUG_CONSOLE

// Runs after espOS has the config store up and before any networking, so
// relays reach their boot state (SPEC.md section 3.2) as early as possible:
// after a warm reset, default-safe relays would otherwise stay on until the
// network is up.
// espOS confirms a freshly installed image once the network is up; it knows
// nothing of the relays. An update that can't drive the relay expander goes
// back to the previous firmware instead (plan 22, 6.1). If that one fails
// too, the fault is the hardware: it is already confirmed, so it keeps
// booting and reports the expander through health as before.
static void rollback_if_unconfirmed(void)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }
    ESP_LOGE(TAG, "new firmware can't drive the relays: rolling back to the previous one");
    esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
    // Only returns when there is no valid image to go back to.
    ESP_LOGE(TAG, "rollback failed (%s); keeping this firmware", esp_err_to_name(err));
}

static esp_err_t start_io(void *arg)
{
    device_config_t *cfg = arg;
    ESP_ERROR_CHECK(device_config_load(cfg));

    // The I/O task and the relay/input listeners below call into the
    // SignalK bridge long before sk_bridge_start(), which needs the network.
    ESP_ERROR_CHECK(sk_bridge_init());

    counters_hw_t counters_hw;
    if (counters_hw_create(&counters_hw) != ESP_OK || counters_init(&counters_hw) != ESP_OK) {
        ESP_LOGE(TAG, "counters unavailable; cycles/runtime will not be counted or persisted");
    }
    ESP_ERROR_CHECK(esp_register_shutdown_handler(counters_shutdown_flush));

    relay_ctrl_hw_t hw;
    ESP_ERROR_CHECK(relay_hw_create(&hw));
    // A dead expander is reported through espOS health; keep booting so the
    // device stays reachable for diagnosis and updates.
    if (relay_ctrl_init(&hw, cfg) != ESP_OK) {
        ESP_LOGE(TAG, "relay expander did not respond; relays unavailable");
        rollback_if_unconfirmed();
    }
    // Every relay's state now is its start-up state (off, or held).
    // relay_ctrl never notifies listeners of it (there is no listener yet),
    // so counters is seeded here explicitly, the same way web_ui is seeded
    // with "boot" below: this is a starting point, not a cycle.
    for (uint8_t ch = 1; ch <= BOARD_CHANNELS; ch++) {
        web_ui_relay_changed(ch, "boot");
        counters_on_change(COUNTERS_RELAY, ch, relay_ctrl_get(ch), now_ms());
    }
    ESP_ERROR_CHECK(relay_ctrl_add_listener(on_relay_change, NULL));

    // A dead or missing RTC is handled the same way as a dead relay
    // expander above: log it and keep booting. Without it, schedules simply
    // have no valid time until SNTP or SignalK provides one (plan 16).
    pcf85063_bus_t rtc_bus;
    if (rtc_hw_create(&rtc_bus) == ESP_OK && rtc_pcf85063_init(&rtc_bus) == ESP_OK) {
        s_rtc_ok = true;
    } else {
        ESP_LOGE(TAG, "RTC unavailable; schedules will not run until SNTP or SignalK sets the clock");
    }

    // Schedules' position sources (issue #9, plan 16): just state trackers
    // at this point, nothing to fail. The live subscription/listener that
    // feeds them is wired up later, once the network and NMEA 2000 (if any)
    // are actually running.
    static const position_sk_hw_t position_sk_hw = {.now_ms = now_ms};
    static const position_n2k_hw_t position_n2k_hw = {.now_ms = now_ms};
    position_sk_init(&position_sk_hw);
    position_n2k_init(&position_n2k_hw);
    static const schedule_eval_io_t schedule_io = {.set_relay = schedule_set_relay};
    schedule_eval_init(&schedule_io);

    input_sense_hw_t in_hw;
    ESP_ERROR_CHECK(input_hw_create(&in_hw));
    // Overrides are applied on the first settled reading, after the relays'
    // own boot state above.
    ESP_ERROR_CHECK(input_sense_init(&in_hw, cfg, input_override));
    ESP_ERROR_CHECK(input_sense_add_listener(on_input_change, NULL));

    if (button_hw_create(&s_button_hw) == ESP_OK) {
        // A button already held here (e.g. still being released from the
        // bootloader check) is ignored until it is first seen released, so
        // it can never trigger an action from a state it did not choose.
        button_logic_init(&s_button, s_button_hw.read(s_button_hw.ctx));
        s_button_hw_ok = true;
    } else {
        ESP_LOGE(TAG, "BOOT button unavailable");
    }

    // io_task's own copy: schedule_tick() reads it every second, and until
    // the first settings save nothing else would fill it in.
    s_cfg = *cfg;
    s_io_alive_us = esp_timer_get_time();
    xTaskCreate(io_task, "io", 4096, NULL, 5, &s_io_task);
    const esp_timer_create_args_t sup = {.callback = io_supervisor, .name = "io_sup"};
    esp_timer_handle_t sup_timer;
    ESP_ERROR_CHECK(esp_timer_create(&sup, &sup_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(sup_timer, 500 * 1000));
    return ESP_OK;
}

void app_main(void)
{
#if CONFIG_SPIRAM
    json_to_psram();  // before espOS parses anything
#endif
    log_chip_info();
    static device_config_t cfg;
    espos_start_opts_t opts = ESPOS_START_OPTS_DEFAULT;
    opts.app_name = "signalk-espOS-8relay";
    opts.board = BOARD_NAME;
    opts.before_network = start_io;
    opts.arg = &cfg;
    ESP_ERROR_CHECK(espos_start(&opts));

    // espos_time_start() has now run (inside espos_start_network(), part of
    // espos_start() above) so espos_time_set() is finally callable -- it
    // refuses everything until then. This is as early as the chip's time can
    // reach espos_time: still before any transport has a link, well before
    // SNTP or a SignalK stream could set a higher-ranked source (plan 16).
    // ESPOS_TIME_SRC_RTC is the lowest rank above none, so this can never
    // walk back over a better clock even if one somehow won the race.
    if (s_rtc_ok) {
        int64_t unix_ms;
        if (rtc_pcf85063_get_time(&unix_ms) == ESP_OK) {
            esp_err_t err = espos_time_set(unix_ms, ESPOS_TIME_SRC_RTC);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "espos_time_set from RTC failed: %s", esp_err_to_name(err));
            }
        } else {
            ESP_LOGW(TAG, "RTC has no valid time (no battery, or first power-up)");
        }
    }
    ESP_ERROR_CHECK(espos_event_subscribe(ESPOS_EVENT_TIME_SYNCED, on_time_synced, NULL));

#if CONFIG_APP_DEBUG_CONSOLE
    start_debug_console();
#endif

    default_ota_manifest();
    default_wifi_stall();

    // Covers bank_id/input_bank_id here at boot (restart_required, so this
    // is the only time they can have changed) and interlock settings for
    // the window before the first config save, if any; io_task's own call
    // re-checks interlock settings live on every later save (issue #8).
    device_config_report_health(&cfg);
    ESP_ERROR_CHECK(espos_config_subscribe(on_config_change, NULL));

    static const sk_bridge_io_t sk_io = {
        .set_relay = sk_set_relay,
        .relay_mask = relay_ctrl_get_mask,
        .inputs_ready = input_sense_ready,
        .input_mask = input_sense_get_mask,
        .sk_lost = sk_lost,
        .now_ms = now_ms,
        .relay_counters = relay_counters_get,
        .input_counters = input_counters_get,
        .alarm_acked = indicator_ack_input,
    };
    ESP_ERROR_CHECK(espos_event_subscribe(ESPOS_EVENT_SK_STREAM_CONNECTED, on_sk_stream, NULL));
    ESP_ERROR_CHECK(espos_event_subscribe(ESPOS_EVENT_SK_STREAM_DISCONNECTED, on_sk_stream, NULL));
    ESP_ERROR_CHECK(sk_bridge_start(&sk_espos_api, &sk_io, &cfg));
    // Schedules' SignalK position source (issue #9, plan 16): harmless to
    // subscribe even when position_source=n2k, it just never gets fresh
    // enough to use (position_get() only reads the configured source).
    if (espos_sk_subscribe("navigation.position", 0, position_sk_on_update, NULL) < 0) {
        ESP_LOGW(TAG, "navigation.position subscription unavailable; schedules will use the fallback position");
    }

    static const n2k_bridge_io_t n2k_io = {
        .set_relay = n2k_set_relay,
        .relay_mask = relay_ctrl_get_mask,
        .inputs_ready = input_sense_ready,
        .input_mask = input_sense_get_mask,
        .alarm_acked = indicator_ack_input,
    };
    // NMEA 2000 failing must not stop SignalK control.
    if (!cfg.n2k_enabled) {
        ESP_LOGI(TAG, "NMEA 2000 off (setting)");
    } else if (n2k_bridge_start(&n2k_io, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "NMEA 2000 unavailable");
    } else if (n2k_bridge_add_msg_listener(position_n2k_on_msg, NULL) != ESP_OK) {
        // Schedules' N2K position source (issue #9, plan 16): the listener
        // table is small and shared, so log rather than fail the board over.
        ESP_LOGW(TAG, "N2K position listener unavailable; schedules will use the fallback position");
    }

    static const web_ui_io_t web_io = {
        .set_relay = web_set_relay,
        .relay_mask = relay_ctrl_get_mask,
        .inputs_ready = input_sense_ready,
        .input_mask = input_sense_get_mask,
        .get_status = web_status,
        .test_buzzer = indicator_test_buzzer,
        .preview_tone = indicator_play_rtttl,
        .relay_counters = relay_counters_get,
        .input_counters = input_counters_get,
        .reset_relay_counters = reset_relay_counters,
        .reset_input_counters = reset_input_counters,
    };
    // The relay page is a convenience; SignalK and NMEA 2000 don't need it.
    if (web_ui_start(&web_io, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "relay page unavailable");
    }

    // The LED and buzzer only report; the device works without them.
    if (indicator_start(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "status LED/buzzer unavailable");
    } else {
        indicator_play_event(INDICATOR_EVENT_BOOT);
    }

    if (cfg.eth_enabled) {
        // Ethernet failing must not stop the device: it still works over WiFi.
        esp_err_t err = eth_w5500_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Ethernet unavailable (%s); continuing on WiFi", esp_err_to_name(err));
        }
    }
}
