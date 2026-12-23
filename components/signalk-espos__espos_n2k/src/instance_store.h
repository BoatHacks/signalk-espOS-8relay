/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_SRC_INSTANCE_STORE_H_
#define ESPOS_N2K_SRC_INSTANCE_STORE_H_

#include <cstdint>

#include "esp_err.h"

namespace espos_n2k {
namespace detail {

enum InstanceKey : uint8_t {
  kDeviceInstanceKey = 0,
  kSystemInstanceKey = 1,
  kInstanceKeyCount = 2,
};

/// Saving the instances an MFD set on the bus, one key at a time.
///
/// Only a key the bus changed is saved, with the value it changed to. The
/// other key may hold a default the node fell back to when its setting could
/// not be read at start, and writing that back would replace the stored
/// instance for good. A change that could not be saved stays pending, and
/// wins over the stored value when settings are applied again (saving the
/// other key notifies, which reloads both), until a later save gets it in.
///
/// Each change carries the store's write stamp from before the bus could
/// have made it (espos_config_write_stamp()), and is saved only if nobody
/// wrote the key since: a person's edit after the change wins, whatever it
/// wrote and whether or not the store could be read meanwhile or its
/// notification has come. Header-only and IDF-free apart from esp_err_t,
/// so it is host-tested.
class InstanceStore {
 public:
  /// The bus now uses `value` for `key`; `stamp` was taken before the bus
  /// was read.
  void changed(InstanceKey key, int32_t value, uint64_t stamp) {
    value_[key] = value;
    since_[key] = stamp;
    pending_[key] = true;
  }

  bool pending() const {
    return pending_[kDeviceInstanceKey] || pending_[kSystemInstanceKey];
  }

  bool pending(InstanceKey key) const { return pending_[key]; }

  /// What settings -> NAME should use for `key`, given what the store holds.
  int32_t effective(InstanceKey key, int32_t stored) const {
    return pending_[key] ? value_[key] : stored;
  }

  /// Saves every pending key. `write(key, since, value, bool* swapped)`
  /// returns esp_err_t and writes only if nobody wrote the key since
  /// `since`. A key someone wrote since is dropped and `*edited` set, so the
  /// caller applies the settings again. So is one the store cannot answer
  /// for (ESP_ERR_INVALID_VERSION), which also sets `*unknown`: the
  /// person's setting is the one kept. A key whose write fails otherwise
  /// stays pending; the first such error goes to `*first_err` when given.
  /// True when nothing is left pending.
  template <class Write>
  bool save(Write write, esp_err_t* first_err = nullptr, bool* edited = nullptr,
            bool* unknown = nullptr) {
    for (uint8_t i = 0; i < kInstanceKeyCount; i++) {
      const auto key = static_cast<InstanceKey>(i);
      if (!pending_[key]) continue;
      bool swapped = false;
      esp_err_t err = write(key, since_[key], value_[key], &swapped);
      if (err == ESP_ERR_INVALID_VERSION) {
        if (unknown) *unknown = true;
        swapped = false;
        err = ESP_OK;
      }
      if (err != ESP_OK) {
        if (first_err && *first_err == ESP_OK) *first_err = err;
        continue;
      }
      pending_[key] = false;
      if (!swapped && edited) *edited = true;
    }
    return !pending();
  }

 private:
  int32_t value_[kInstanceKeyCount] = {0, 0};
  uint64_t since_[kInstanceKeyCount] = {0, 0};
  bool pending_[kInstanceKeyCount] = {false, false};
};

}  // namespace detail
}  // namespace espos_n2k

#endif  // ESPOS_N2K_SRC_INSTANCE_STORE_H_
