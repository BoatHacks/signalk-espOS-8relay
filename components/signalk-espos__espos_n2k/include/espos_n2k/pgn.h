/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_PGN_H_
#define ESPOS_N2K_PGN_H_

#include <cstdint>

/// The fields of a 29-bit NMEA 2000 / J1939 identifier: priority (3 bits),
/// data page and PDU format (PF), PDU specific (PS), source address (8 bits).
/// Driver-free, so the bridge filter that reads them is host-tested.
namespace espos_n2k {

inline constexpr uint8_t kBroadcastAddress = 0xFF;

inline constexpr uint8_t pdu_format(uint32_t id) { return (id >> 16) & 0xFF; }

/// A PF below 240 is PDU1: its PS byte is a destination address, not part of
/// the PGN, so ISO Request 59904 to node 35 and to node 36 are the same PGN.
inline constexpr uint32_t pgn_of(uint32_t id) {
  const uint32_t pgn = (id >> 8) & 0x3FFFF;
  return pdu_format(id) < 240 ? (pgn & 0x3FF00) : pgn;
}

inline constexpr uint8_t source_of(uint32_t id) { return id & 0xFF; }

inline constexpr uint8_t destination_of(uint32_t id) {
  return pdu_format(id) < 240 ? static_cast<uint8_t>((id >> 8) & 0xFF)
                              : kBroadcastAddress;
}

inline constexpr uint8_t priority_of(uint32_t id) { return (id >> 26) & 0x7; }

}  // namespace espos_n2k

#endif  // ESPOS_N2K_PGN_H_
