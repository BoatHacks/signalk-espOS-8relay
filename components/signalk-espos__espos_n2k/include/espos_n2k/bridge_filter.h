/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_BRIDGE_FILTER_H_
#define ESPOS_N2K_BRIDGE_FILTER_H_

#include <cstddef>
#include <cstdint>

#include "espos_n2k/can_frame.h"

namespace espos_n2k {

enum class FilterMode : uint8_t {
  kPassAll,    ///< every frame crosses
  kAllowList,  ///< only listed frames cross
  kBlockList,  ///< listed frames stay on their side
};

/// Which frames one direction of a Bridge lets through. Driver-free and
/// host-tested.
///
/// A frame is "listed" when its PGN is in the PGN list and its source address
/// is in the source list, an empty list matching anything -- but at least one
/// list has to name something, so an allow list with nothing in it passes
/// only network management and an empty block list blocks nothing.
///
/// The network-management PGNs (address claim, commanded address, ISO
/// request and acknowledgement, the transport protocol, group function, PGN
/// list, heartbeat, product and configuration information) cross in every
/// mode: without them the two segments are not one network, and a device on
/// one side could claim an address already taken on the other.
///
/// Source addresses are claimed, not fixed: a device that loses an address
/// claim, after a power cycle say, moves to another, and a source rule then
/// applies to whichever device took its old address. PGN rules do not have
/// that problem.
///
/// The decision reads only the identifier, which every frame of a fast-packet
/// message carries, so a multi-frame message is passed or held as a whole
/// without being reassembled. Frames with an 11-bit identifier have no PGN
/// and are never listed.
class BridgeFilter {
 public:
  static constexpr size_t kMaxPgns = 64;
  static constexpr size_t kMaxSources = 32;

  FilterMode mode = FilterMode::kPassAll;

  /// False when the list is full or the value cannot be a PGN: above 0x3FFFF,
  /// or a PDU1 PGN (PDU format below 240) with a non-zero low byte, which is
  /// a destination address and not part of the PGN. Adding a value twice is
  /// not an error.
  bool add_pgn(uint32_t pgn);
  bool add_source(uint8_t source);
  void clear();

  size_t pgn_count() const { return pgn_count_; }
  size_t source_count() const { return source_count_; }
  uint32_t pgn(size_t i) const { return i < pgn_count_ ? pgns_[i] : 0; }
  uint8_t source(size_t i) const { return i < source_count_ ? sources_[i] : 0; }

  bool pass(const CanFrame& frame) const;

  /// "129025, 129026 129029": numbers separated by commas, spaces or both,
  /// the form a settings page stores. Replaces the list; false (and the list
  /// left empty) on anything that is not a number in range, so a typo cannot
  /// half-apply.
  bool parse_pgns(const char* text);
  bool parse_sources(const char* text);

 private:
  bool listed(const CanFrame& frame) const;

  uint32_t pgns_[kMaxPgns] = {};
  size_t pgn_count_ = 0;
  uint8_t sources_[kMaxSources] = {};
  size_t source_count_ = 0;
};

/// The network-management PGNs a bridge never filters (see BridgeFilter).
bool is_network_management_pgn(uint32_t pgn);

/// "pass_all", "allow", "block"; false for anything else, leaving `out` as it
/// was.
bool parse_filter_mode(const char* text, FilterMode* out);
const char* filter_mode_name(FilterMode mode);

}  // namespace espos_n2k

#endif  // ESPOS_N2K_BRIDGE_FILTER_H_
