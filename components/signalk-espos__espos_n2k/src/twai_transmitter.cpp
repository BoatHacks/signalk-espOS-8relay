/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#include "espos_n2k/twai_transmitter.h"

#include "esp_log.h"
#include "esp_timer.h"

#include "espos_n2k/twai_receiver.h"
#include "twai_node.h"

namespace espos_n2k {

namespace {
constexpr const char* kTag = "twai_tx";
}

TwaiTransmitter::TwaiTransmitter(size_t tx_queue_depth)
    : config_{tx_queue_depth, 0} {}

TwaiTransmitter::TwaiTransmitter(const TwaiTransmitterConfig& config)
    : config_(config) {}

TwaiTransmitter::~TwaiTransmitter() { stop(); }

void TwaiTransmitter::start() {
  // Checked before running_ is set: transmit() on another task trusts that a
  // running transmitter has a bus.
  if (detail::TwaiNode::for_bus(config_.bus) == nullptr) {
    ESP_LOGE(kTag, "bus %u does not exist — this chip has %u",
             (unsigned)config_.bus, (unsigned)kMaxBuses);
    return;
  }
  if (running_.exchange(true)) return;

  // No pins: the bus belongs to whoever configured it, which in practice is
  // the receiver. That was implicit before too — twai_transmit() worked only
  // once somebody had called twai_driver_install() — but it failed silently.
  detail::TwaiNode* node = detail::TwaiNode::for_bus(config_.bus);
  detail::TwaiNodeConfig cfg;
  cfg.tx_queue_depth = config_.tx_queue_depth;
  if (node->acquire(cfg) != ESP_OK) {
    ESP_LOGE(kTag,
             "CAN bus %u is not up — start its receiver (which owns the "
             "pins and bitrate) before the transmitter",
             (unsigned)config_.bus);
    running_.store(false);
    return;
  }
  ESP_LOGI(kTag, "TWAI transmitter started on bus %u", (unsigned)config_.bus);
}

void TwaiTransmitter::stop() {
  if (!running_.exchange(false)) return;
  detail::TwaiNode::for_bus(config_.bus)->release();
}

bool TwaiTransmitter::transmit(const CanMessage& msg) {
  if (!running_.load()) {
    tx_fail_count_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  // Straight into the driver's own queue rather than through one of ours:
  // esp_twai queues internally (tx_queue_depth), so the task and queue this
  // class used to run were a second copy of the same thing. Timeout 0 keeps
  // set() non-blocking and drops when full, which is what it did before.
  esp_err_t err =
      detail::TwaiNode::for_bus(config_.bus)->transmit(msg.frame, 0);
  if (err == ESP_OK) {
    last_tx_us_.store(esp_timer_get_time(), std::memory_order_relaxed);
    return true;
  }
  tx_fail_count_.fetch_add(1, std::memory_order_relaxed);
  ESP_LOGD(kTag, "TX failed: %s", esp_err_to_name(err));
  return false;
}

}  // namespace espos_n2k
