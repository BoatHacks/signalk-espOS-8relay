// The 8 isolated digital inputs (SPEC.md §2, §3.1; plan 04): polled,
// debounced, optionally inverted, reported to listeners, and applied to
// relays that name an input as their override.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "device_config.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // Raw pin levels, bit n-1 = input n (1 = pin high).
    uint8_t (*read_pins)(void *ctx);
    void *ctx;
    uint32_t (*now_ms)(void);
} input_sense_hw_t;

// What an input asks of a relay linked to it: follow links pass on/off,
// toggle links pass TOGGLE on each press (and nothing on release).
typedef enum { INPUT_ACTION_OFF, INPUT_ACTION_ON, INPUT_ACTION_TOGGLE } input_action_t;

// Switches a relay for an override. relay_ctrl_set()/relay_ctrl_toggle()
// with RELAY_SRC_INPUT on the device; a recorder in tests.
typedef esp_err_t (*input_override_fn_t)(uint8_t relay_channel, input_action_t action);

// Called on a debounced change, and once per input when the first readings
// settle. `mask` is every input's state.
typedef void (*input_listener_t)(uint8_t channel, bool on, uint8_t mask, void *arg);

esp_err_t input_sense_init(const input_sense_hw_t *hw, const device_config_t *cfg, input_override_fn_t override);

// Apply settings that change live (debounce, invert, overrides). A changed
// invert is reported to listeners at once but never switches relays.
void input_sense_update_config(const device_config_t *cfg);

// Call every few milliseconds, from one task only.
void input_sense_poll(void);

// Relays (bit n-1 = relay n) that a follow link is asking to be on right
// now: their input reads on. Toggle links have no level, so never appear.
// Call from the polling task.
uint8_t input_sense_held_relays(void);

// False until every input has had one stable reading after start-up, or
// until the debounce time plus 1 s has passed, whichever is first: an input
// still bouncing then reads off until it settles, and that first settled
// reading counts as its boot reading (a toggle link ignores it).
bool input_sense_ready(void);

// Debounced states, bit n-1 = input n (0 before input_sense_ready()).
uint8_t input_sense_get_mask(void);

esp_err_t input_sense_add_listener(input_listener_t cb, void *arg);

// Tests only.
void input_sense_reset(void);

#ifdef __cplusplus
}
#endif
