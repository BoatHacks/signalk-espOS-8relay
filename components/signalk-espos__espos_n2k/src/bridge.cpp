/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#include "espos_n2k/bridge.h"

#include <initializer_list>

#include "esp_log.h"
#include "sdkconfig.h"

#include "bus_pair.h"
#include "espos_n2k/pgn.h"

namespace espos_n2k {

namespace {
constexpr const char* kTag = "n2k_bridge";

struct EchoItem {
  bool to_b;  // sent on B, so B's listeners get it
  CanMessage msg;
};
}  // namespace

Bridge::Bridge(TwaiReceiver* rx_a, TwaiTransmitter* tx_a, TwaiReceiver* rx_b,
               TwaiTransmitter* tx_b)
    : tx_a_(tx_a), tx_b_(tx_b) {
  a_.rx = rx_a;
  a_.out = tx_b;
  b_.rx = rx_b;
  b_.out = tx_a;
}

Bridge::~Bridge() { stop(); }

esp_err_t Bridge::start() {
  std::lock_guard<std::mutex> g(lifecycle_);
  if (running_.load()) return ESP_ERR_INVALID_STATE;
  if (!a_.rx || !b_.rx || !tx_a_ || !tx_b_) return ESP_ERR_INVALID_ARG;
  if (!detail::same_bus(kTag, a_.rx, tx_a_) ||
      !detail::same_bus(kTag, b_.rx, tx_b_)) {
    return ESP_ERR_INVALID_ARG;
  }
  if (a_.rx->bus() == b_.rx->bus()) {
    ESP_LOGE(kTag, "both sides are bus %u", (unsigned)a_.rx->bus());
    return ESP_ERR_INVALID_ARG;
  }
  /* Otherwise every frame would be counted as dropped and nothing would say
   * why. */
  if (!a_.rx->bus_running() || !b_.rx->bus_running() || !tx_a_->running() ||
      !tx_b_->running()) {
    ESP_LOGE(kTag, "start both receivers and transmitters first");
    return ESP_ERR_INVALID_STATE;
  }

  echo_ = xQueueCreate(CONFIG_ESPOS_N2K_RX_QUEUE_DEPTH, sizeof(EchoItem));
  if (!echo_) return ESP_ERR_NO_MEM;
  task_run_.store(true);
  if (xTaskCreate(&Bridge::echo_task, "n2k_bridge", 3072, this, 5, &task_) !=
      pdPASS) {
    task_run_.store(false);
    teardown();
    return ESP_ERR_NO_MEM;
  }

  /* The listeners run on each bus's own receive task and only queue the
   * frame for the other bus (timeout 0), so neither side ever waits on the
   * other and a stalled bus cannot hold up the healthy one. */
  a_.listener =
      a_.rx->add_listener([this](const CanMessage& m) { forward(a_, m); });
  b_.listener =
      b_.rx->add_listener([this](const CanMessage& m) { forward(b_, m); });
  if (a_.listener == TwaiReceiver::kNoListener ||
      b_.listener == TwaiReceiver::kNoListener) {
    teardown();
    return ESP_ERR_NO_MEM;
  }
  running_.store(true);
  ESP_LOGI(kTag, "bridging bus %u and bus %u", (unsigned)a_.rx->bus(),
           (unsigned)b_.rx->bus());
  return ESP_OK;
}

void Bridge::stop() {
  std::lock_guard<std::mutex> g(lifecycle_);
  if (!running_.exchange(false)) return;
  teardown();
}

/// Caller holds lifecycle_.
void Bridge::teardown() {
  // remove_listener() returns only once the listener is not running, so
  // forward() is not touching the queues after this.
  for (Side* s : {&a_, &b_}) {
    if (s->listener != TwaiReceiver::kNoListener) {
      s->rx->remove_listener(s->listener);
      s->listener = TwaiReceiver::kNoListener;
    }
  }
  task_run_.store(false);
  // The task wakes at least every 100 ms and clears task_ as it exits.
  for (int i = 0; i < 20 && task_; i++) vTaskDelay(pdMS_TO_TICKS(20));
  if (task_) {
    // Leak the queue rather than delete it under a task still reading it,
    // as twai_node.cpp does on the same path.
    ESP_LOGE(kTag, "echo task still running after 400 ms");
    task_ = nullptr;
    echo_ = nullptr;
    return;
  }
  if (echo_) {
    vQueueDelete(echo_);
    echo_ = nullptr;
  }
}

void Bridge::echo_task(void* arg) {
  auto* self = static_cast<Bridge*>(arg);
  EchoItem item;
  while (self->task_run_.load()) {
    if (xQueueReceive(self->echo_, &item, pdMS_TO_TICKS(100)) != pdTRUE) {
      continue;
    }
    // Skip that side's own bridge listener, or the frame would be sent
    // straight back where it came from.
    if (item.to_b) {
      self->b_.rx->loopback(item.msg, self->b_.listener);
    } else {
      self->a_.rx->loopback(item.msg, self->a_.listener);
    }
  }
  self->task_ = nullptr;
  vTaskDelete(nullptr);
}

void Bridge::set_filter(BridgeDirection dir, const BridgeFilter& f) {
  Side& s = side(dir);
  std::lock_guard<std::mutex> g(s.lock);
  s.filter = f;
}

BridgeFilter Bridge::filter(BridgeDirection dir) const {
  const Side& s = side(dir);
  std::lock_guard<std::mutex> g(s.lock);
  return s.filter;
}

BridgeCounters Bridge::counters(BridgeDirection dir) const {
  const Side& s = side(dir);
  BridgeCounters c;
  c.forwarded = s.forwarded.load(std::memory_order_relaxed);
  c.filtered = s.filtered.load(std::memory_order_relaxed);
  c.dropped = s.dropped.load(std::memory_order_relaxed);
  return c;
}

void Bridge::forward(Side& from, const CanMessage& msg) {
  bool pass;
  {
    std::lock_guard<std::mutex> g(from.lock);
    pass = from.filter.pass(msg.frame);
    if (msg.frame.extended) {
      from.seen.record(pgn_of(msg.frame.id), source_of(msg.frame.id), !pass,
                       msg.timestamp_us);
    }
  }
  if (!pass) {
    from.filtered.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (!from.out->transmit(msg)) {
    from.dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  from.forwarded.fetch_add(1, std::memory_order_relaxed);
  // A full echo queue costs the far side's local listeners this frame; the
  // wire already has it.
  const EchoItem item{&from == &a_, msg};
  (void)xQueueSend(echo_, &item, 0);
}

size_t Bridge::seen(BridgeDirection dir, SeenPgn* out, size_t max,
                    uint32_t* overflow) const {
  const Side& s = side(dir);
  std::lock_guard<std::mutex> g(s.lock);
  const size_t n = s.seen.size() < max ? s.seen.size() : max;
  for (size_t i = 0; i < n; ++i) out[i] = s.seen.at(i);
  if (overflow) *overflow = s.seen.overflow();
  return n;
}

void Bridge::clear_seen() {
  for (Side* s : {&a_, &b_}) {
    std::lock_guard<std::mutex> g(s->lock);
    s->seen.clear();
  }
}

}  // namespace espos_n2k
