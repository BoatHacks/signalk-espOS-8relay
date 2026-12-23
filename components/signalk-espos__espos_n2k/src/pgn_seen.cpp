/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#include "espos_n2k/pgn_seen.h"

namespace espos_n2k {

void PgnSeenTable::record(uint32_t pgn, uint8_t source, bool filtered,
                          int64_t now_us) {
  /* Linear: a bus carries a few dozen PGNs, and this runs once per frame on
   * the receiver's task, where a hash table's memory would cost more than
   * the scan. */
  for (size_t i = 0; i < count_; ++i) {
    SeenPgn& e = entries_[i];
    if (e.pgn == pgn) {
      ++e.frames;
      if (filtered) ++e.filtered;
      e.last_source = source;
      e.last_us = now_us;
      return;
    }
  }
  if (count_ == kMaxPgns) {
    ++overflow_;
    return;
  }
  entries_[count_++] = SeenPgn{pgn, 1, filtered ? 1u : 0u, source, now_us};
}

void PgnSeenTable::clear() {
  count_ = 0;
  overflow_ = 0;
}

}  // namespace espos_n2k
