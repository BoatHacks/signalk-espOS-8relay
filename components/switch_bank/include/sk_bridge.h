// SignalK side of the switch bank (SPEC.md §6.1, §6.1a; plan 05): publishes
// relay and input state on the enabled path trees, accepts relay PUTs on
// each, declares names, and reports a lost SignalK server to relay control.
// Also publishes each channel's cycle counter and runtime hours (plan 11,
// issue #4) on the republish interval, not per-change.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "device_config.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef esp_err_t (*sk_put_handler_t)(const char *path, const char *value_json, void *arg);
typedef void (*sk_value_handler_t)(const char *value_json, void *arg);

// The espOS SignalK calls the bridge uses (espos_sk_* on the device).
typedef struct {
    esp_err_t (*publish_number)(const char *path, double value);
    esp_err_t (*publish_string)(const char *path, const char *value);
    esp_err_t (*declare_meta)(const char *path, const char *meta_json, uint32_t period_ms);
    esp_err_t (*put_register)(const char *path, sk_put_handler_t cb, void *arg);
    // Input alarms (plan 10, issue #3): raw JSON, used for the
    // notifications.*.state SignalK Notification object.
    esp_err_t (*publish_json)(const char *path, const char *value_json);
    // Call `cb` with each new value of `path`. May be NULL.
    esp_err_t (*subscribe)(const char *path, sk_value_handler_t cb, void *arg);
} sk_api_t;

// Relays, inputs and the clock (relay_ctrl / input_sense on the device).
typedef struct {
    esp_err_t (*set_relay)(uint8_t channel, bool on);
    uint8_t (*relay_mask)(void);
    bool (*inputs_ready)(void);
    uint8_t (*input_mask)(void);
    void (*sk_lost)(void);
    uint32_t (*now_ms)(void);
    // Live cycle count and runtime seconds for one relay/input channel
    // (counters, plan 11).
    void (*relay_counters)(uint8_t channel, uint32_t *cycles, uint32_t *runtime_s);
    void (*input_counters)(uint8_t channel, uint32_t *cycles, uint32_t *runtime_s);
    // Input `channel`'s alarm was silenced or acknowledged on the server.
    // Called on the stream task. May be NULL.
    void (*alarm_acked)(uint8_t channel);
} sk_bridge_io_t;

// Create the bridge's lock. Call before anything that can call into the
// bridge runs (the I/O task, relay and input listeners); until then every
// call is ignored. Until sk_bridge_start() they only update local state.
esp_err_t sk_bridge_init(void);

// Declare metadata, publish current state and register PUT handlers for
// every relay on each enabled tree. Tree toggles and bank ids take effect
// here only (they need a restart).
esp_err_t sk_bridge_start(const sk_api_t *api, const sk_bridge_io_t *io, const device_config_t *cfg);

// Names change live: re-declare metadata and republish name paths.
void sk_bridge_update_config(const device_config_t *cfg);

// Feed from relay_ctrl / input_sense listeners. A relay change publishes
// the relay's current state, read here, not the state the listener was
// called with: two changes to one relay can reach their listeners out of
// order, and the later call must not publish the older state.
void sk_bridge_relay_changed(uint8_t channel);
void sk_bridge_input_changed(uint8_t channel, bool on);

// Feed from espOS's stream connected/disconnected events. On connect all
// state is republished: the server routes a PUT only to paths it has seen
// this device publish on the current connection.
void sk_bridge_stream_changed(bool connected);

// Call periodically: fires io->sk_lost() once after the stream has been down
// for the grace period. Only after a connection was lost (not at boot), and
// only while a tree is published (otherwise SignalK isn't a control path).
void sk_bridge_tick(void);

// Tests only.
void sk_bridge_reset(void);

#ifdef __cplusplus
}
#endif
