/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_BRIDGE_H_
#define ESPOS_N2K_BRIDGE_H_

#include <atomic>
#include <cstdint>
#include <mutex>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "espos_n2k/bridge_filter.h"
#include "espos_n2k/pgn_seen.h"
#include "espos_n2k/twai_receiver.h"
#include "espos_n2k/twai_transmitter.h"

namespace espos_n2k {

enum class BridgeDirection : uint8_t { kAtoB = 0, kBtoA = 1 };

struct BridgeCounters {
  uint32_t forwarded = 0;  ///< handed to the other side's transmit queue
  uint32_t filtered = 0;   ///< held back by the filter
  uint32_t dropped = 0;    ///< passed the filter, refused by a full queue
};

/// Joins two CAN buses into one network, like a bus extender: every frame
/// one side receives is sent unchanged on the other, subject to a
/// BridgeFilter per direction.
///
/// Store and forward, one frame at a time: a frame is sent once it has been
/// received whole, so the bridge adds about one frame time (0.5 ms at
/// 250 kbit/s). Each direction keeps the order frames arrived in, which is
/// what a fast-packet message needs; the bridge does not reassemble them.
///
/// The bridge owns no address and claims none: devices on both sides see
/// each other's address claims and resolve conflicts as on one bus. A frame
/// it sends on one side is also handed to that side's other listeners (a
/// Node, a candump server), because a controller does not receive its own
/// transmissions: without that, a Node on A would never see a claim or a
/// request from a device on B.
///
/// Two bridges between the same pair of buses make a loop. Nothing here can
/// detect that; do not wire it.
class Bridge {
 public:
  /// All four must outlive the bridge, and be started before start(): the
  /// receivers own the pins and bitrates. The two sides must be different
  /// buses, each with its own receiver and transmitter.
  Bridge(TwaiReceiver* rx_a, TwaiTransmitter* tx_a, TwaiReceiver* rx_b,
         TwaiTransmitter* tx_b);
  ~Bridge();
  Bridge(const Bridge&) = delete;
  Bridge& operator=(const Bridge&) = delete;

  /// ESP_ERR_INVALID_ARG for a missing side, a side whose receiver and
  /// transmitter are on different buses, or both sides on one bus;
  /// ESP_ERR_INVALID_STATE when a receiver or transmitter is not running,
  /// or the bridge already is; ESP_ERR_NO_MEM when a receiver has no free
  /// listener slot or the bridge's task or queues cannot be created.
  esp_err_t start();
  void stop();
  bool running() const { return running_.load(); }

  /// Takes effect with the next frame; callable from any task while the
  /// bridge runs.
  void set_filter(BridgeDirection dir, const BridgeFilter& f);
  BridgeFilter filter(BridgeDirection dir) const;

  BridgeCounters counters(BridgeDirection dir) const;

  /// The PGNs frames received on that direction's near side carried (A for
  /// kAtoB), whether the filter passed them or not: what a settings page
  /// offers to filter. Copies up to `max` entries into `out` and returns how
  /// many; `overflow`, if given, gets the frames whose PGN did not fit.
  /// Frames with an 11-bit identifier have no PGN and are not listed.
  size_t seen(BridgeDirection dir, SeenPgn* out, size_t max,
              uint32_t* overflow = nullptr) const;
  void clear_seen();

 private:
  struct Side {
    TwaiReceiver* rx = nullptr;
    TwaiTransmitter* out = nullptr;  // the OTHER side's transmitter
    TwaiReceiver::ListenerId listener = TwaiReceiver::kNoListener;
    mutable std::mutex lock;  // guards filter and seen
    BridgeFilter filter;
    PgnSeenTable seen;
    std::atomic<uint32_t> forwarded{0};
    std::atomic<uint32_t> filtered{0};
    std::atomic<uint32_t> dropped{0};
  };

  void forward(Side& from, const CanMessage& msg);
  void teardown();
  static void echo_task(void* arg);
  Side& side(BridgeDirection dir) {
    return dir == BridgeDirection::kAtoB ? a_ : b_;
  }
  const Side& side(BridgeDirection dir) const {
    return dir == BridgeDirection::kAtoB ? a_ : b_;
  }

  TwaiTransmitter* tx_a_;
  TwaiTransmitter* tx_b_;
  Side a_;                // frames received on A, sent on B
  Side b_;                // frames received on B, sent on A
  std::mutex lifecycle_;  // start() and stop() from different tasks
  std::atomic<bool> running_{false};
  /// Frames sent on one side, for that side's other listeners. Handed to a
  /// task of the bridge's own rather than looped back in forward(): that
  /// runs inside the near receiver's dispatch, holding its listener lock,
  /// and the far receiver's loopback() takes that one's -- the other
  /// direction does the same the other way round, and the two would
  /// deadlock.
  QueueHandle_t echo_ = nullptr;
  std::atomic<bool> task_run_{false};
  TaskHandle_t task_ = nullptr;
};

}  // namespace espos_n2k

#endif  // ESPOS_N2K_BRIDGE_H_
