/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef COCKPIT_N2K_TWAI_RECEIVER_H_
#define COCKPIT_N2K_TWAI_RECEIVER_H_

#include <atomic>
#include <cstdint>

#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#include <functional>
#include "espos_n2k/can_frame.h"

namespace espos_n2k {

/// CAN buses this chip can run at once, one per TWAI controller: 2 on the C5
/// and C6, 3 on the P4, 1 on the classic ESP32, the S3 and the C3.
inline constexpr uint8_t kMaxBuses =
    static_cast<uint8_t>(SOC_TWAI_CONTROLLER_NUM);

struct TwaiReceiverConfig {
  /// No default: which pins carry CAN is a property of the board, and a
  /// number that exists on one target does not on another (esp32c3 has no
  /// GPIO 22 at all). The application must say. GPIO_NUM_NC leaves the
  /// receiver unstarted with an explicit log line rather than binding
  /// whatever pin the number happens to mean here.
  gpio_num_t tx_pin = GPIO_NUM_NC;
  gpio_num_t rx_pin = GPIO_NUM_NC;
  /// 250 kbit/s is NMEA 2000 and classic J1939; J1939-14 engine buses run
  /// at 500 kbit/s. Each bus has its own.
  uint32_t bitrate = 250000;
  size_t rx_queue_depth = CONFIG_ESPOS_N2K_RX_QUEUE_DEPTH;
  /// Which of the chip's CAN buses, 0 to kMaxBuses - 1. A bridge between two
  /// segments, or an NMEA 2000 bus beside an engine's J1939 bus, is two
  /// receivers with different buses and pins. The driver picks a free
  /// controller for each, so the number names the bus, not a controller.
  uint8_t bus = 0;
};

/// Reads CAN frames from the TWAI peripheral and emits them as CanMessage
/// values, on the shared node's RX task.
class TwaiReceiver {
 public:
  using FrameFn = std::function<void(const CanMessage&)>;
  explicit TwaiReceiver(const TwaiReceiverConfig& config = {});
  ~TwaiReceiver();
  TwaiReceiver(const TwaiReceiver&) = delete;
  TwaiReceiver& operator=(const TwaiReceiver&) = delete;

  void start();
  void stop();

  /// Handle of a listener added with add_listener(); kNoListener is none.
  using ListenerId = uint32_t;
  static constexpr ListenerId kNoListener = 0;

  /// Adds a listener called on the receiver task for every frame, after the
  /// ones added before it. Several consumers can share one bus this way --
  /// the candump server and an NMEA 2000 node, say. Safe at any time, before
  /// or after start(). Returns kNoListener when `fn` is empty or all
  /// CONFIG_ESPOS_N2K_MAX_LISTENERS slots are taken.
  ///
  /// Listeners run one after another on the one task: return quickly and
  /// never block (copy the frame into a queue of your own). Do not add or
  /// remove listeners from inside one.
  ListenerId add_listener(FrameFn fn);

  /// Removes a listener. When this returns, the listener is not running and
  /// will not be called again, so whatever it captured can be destroyed.
  void remove_listener(ListenerId id);

  /// Hands a frame this device transmitted to every listener but `skip` (its
  /// sender's own), as if it had been received. CAN does not echo a node's
  /// frames back to it, so without this a candump client never sees what an
  /// NMEA 2000 node on the same device sends -- Linux socketcan loops local
  /// frames back for the same reason. Not counted as received.
  void loopback(const CanMessage& msg, ListenerId skip);

  /// The single-callback API this class had before add_listener(): replaces
  /// the listener the previous set_on_frame() call installed (nullptr just
  /// removes it) and leaves every other listener alone.
  void set_on_frame(FrameFn fn);

  /// True if we have received at least one frame since boot.
  bool ever_received() const {
    return last_rx_us_.load(std::memory_order_relaxed) != 0;
  }

  /// Seconds since the last received frame. Returns INT64_MAX if no
  /// frame has ever been received. esp_timer_get_time() returns int64
  /// microseconds since boot — overflows in ~292,000 years, so no
  /// rollover concerns. (Was rx_count_ uint32 which overflowed at
  /// ~20 days of busy N2K traffic.)
  int64_t seconds_since_last_rx() const {
    int64_t last = last_rx_us_.load(std::memory_order_relaxed);
    if (last == 0) return INT64_MAX;
    return (esp_timer_get_time() - last) / 1000000;
  }

  /// Bus-off events counted by the shared node since it came up.
  uint32_t bus_off_count() const;

  /// Is the shared TWAI node up? False means the driver never started (bad
  /// pins, a failed twai_new_node_onchip) -- which from a candump socket
  /// looks exactly like a bus with nothing on it.
  bool bus_running() const;

  /// Frames the ISR accepted, and frames it had to drop because the queue
  /// was full. A rising drop count is a consumer that cannot keep up, not a
  /// bus problem.
  uint32_t frames_received() const;
  uint32_t frames_dropped() const;

  uint8_t bus() const { return config_.bus; }

  /// Bus errors seen by the controller, and the flags of the most recent
  /// one (arb_lost, bit_err, form_err, stuff_err, ack_err -- IDF's
  /// twai_error_flags_t). Errors rising while frames stay at zero is the
  /// signature of a bus that is wired but wrong: an ack error on every
  /// transmission means nothing else is listening, and a stuff or form
  /// error storm usually means the bitrate does not match.
  uint32_t error_count() const;
  uint32_t last_error_flags() const;

 private:
  static void sink(void* ctx, const CanMessage& msg);

  struct Listeners;  // src/twai_receiver.cpp: the table and its lock

  TwaiReceiverConfig config_;
  Listeners* listeners_;
  ListenerId on_frame_id_ = kNoListener;
  std::atomic<bool> running_{false};
  // Microseconds-since-boot of last RX frame; 0 = nothing received yet.
  std::atomic<int64_t> last_rx_us_{0};
};

}  // namespace espos_n2k

#endif  // COCKPIT_N2K_TWAI_RECEIVER_H_
