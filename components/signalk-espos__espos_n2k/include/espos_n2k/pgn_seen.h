/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_PGN_SEEN_H_
#define ESPOS_N2K_PGN_SEEN_H_

#include <cstddef>
#include <cstdint>

namespace espos_n2k {

/// One PGN a bus has carried, as PgnSeenTable counts it.
struct SeenPgn {
  uint32_t pgn = 0;
  uint32_t frames = 0;    ///< frames with this PGN, filtered ones included
  uint32_t filtered = 0;  ///< of those, held back by a bridge filter
  uint8_t last_source = 0;
  int64_t last_us = 0;  ///< timestamp of the latest frame
};

/// Which PGNs a bus carries and how often: what a filter settings page lists,
/// so nobody has to know PGN numbers by heart. Driver-free and host-tested;
/// not thread-safe, the owner locks.
///
/// Fixed size, no allocation. A bus with more PGNs than fit keeps the first
/// kMaxPgns it saw and counts the rest in overflow() -- a full table is a
/// sign of something unusual (a flood of proprietary PGNs), and a list that
/// reshuffled itself under the user's cursor would be worse than a short one.
class PgnSeenTable {
 public:
  static constexpr size_t kMaxPgns = 96;

  void record(uint32_t pgn, uint8_t source, bool filtered, int64_t now_us);
  void clear();

  size_t size() const { return count_; }
  uint32_t overflow() const { return overflow_; }
  /// Entries in the order they were first seen; i >= size() gives an empty one.
  SeenPgn at(size_t i) const { return i < count_ ? entries_[i] : SeenPgn{}; }

 private:
  SeenPgn entries_[kMaxPgns] = {};
  size_t count_ = 0;
  uint32_t overflow_ = 0;
};

}  // namespace espos_n2k

#endif  // ESPOS_N2K_PGN_SEEN_H_
