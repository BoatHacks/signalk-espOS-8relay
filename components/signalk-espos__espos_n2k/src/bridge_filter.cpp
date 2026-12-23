/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#include "espos_n2k/bridge_filter.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "espos_n2k/pgn.h"

namespace espos_n2k {

namespace {

constexpr uint32_t kNetworkManagementPgns[] = {
    59392,   // ISO Acknowledgement
    59904,   // ISO Request
    60160,   // ISO Transport Protocol, data transfer
    60416,   // ISO Transport Protocol, connection management
    60928,   // ISO Address Claim
    65240,   // ISO Commanded Address
    126208,  // Group Function (request, command, acknowledge)
    126464,  // PGN list
    126993,  // Heartbeat
    126996,  // Product Information
    126998,  // Configuration Information
};

template <typename T, size_t N>
bool add_unique(T (&list)[N], size_t* count, T value) {
  for (size_t i = 0; i < *count; i++) {
    if (list[i] == value) return true;
  }
  if (*count >= N) return false;
  list[(*count)++] = value;
  return true;
}

template <typename T, size_t N>
bool contains(const T (&list)[N], size_t count, T value) {
  for (size_t i = 0; i < count; i++) {
    if (list[i] == value) return true;
  }
  return false;
}

/// Calls `take` for each number in `text`; false on the first token that is
/// not a decimal number up to `max`, or that `take` refuses.
template <typename Take>
bool for_each_number(const char* text, unsigned long max, Take take) {
  if (!text) return true;
  const char* p = text;
  while (*p) {
    while (*p == ' ' || *p == ',' || *p == '\t') p++;
    if (!*p) break;
    if (*p < '0' || *p > '9') return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long v = strtoul(p, &end, 10);
    if (errno != 0 || end == p || v > max) return false;
    if (*end && *end != ' ' && *end != ',' && *end != '\t') return false;
    if (!take(v)) return false;
    p = end;
  }
  return true;
}

}  // namespace

bool is_network_management_pgn(uint32_t pgn) {
  for (uint32_t p : kNetworkManagementPgns) {
    if (p == pgn) return true;
  }
  return false;
}

bool BridgeFilter::add_pgn(uint32_t pgn) {
  if (pgn > 0x3FFFF) return false;
  // A PDU1 PGN never has a low byte (pgn_of() clears it), so one that does
  // would sit in the list and never match.
  if (((pgn >> 8) & 0xFF) < 240 && (pgn & 0xFF) != 0) return false;
  return add_unique(pgns_, &pgn_count_, pgn);
}

bool BridgeFilter::add_source(uint8_t source) {
  return add_unique(sources_, &source_count_, source);
}

void BridgeFilter::clear() {
  pgn_count_ = 0;
  source_count_ = 0;
}

bool BridgeFilter::listed(const CanFrame& frame) const {
  if (!frame.extended) return false;
  if (pgn_count_ == 0 && source_count_ == 0) return false;
  if (pgn_count_ && !contains(pgns_, pgn_count_, pgn_of(frame.id))) {
    return false;
  }
  if (source_count_ &&
      !contains(sources_, source_count_, source_of(frame.id))) {
    return false;
  }
  return true;
}

bool BridgeFilter::pass(const CanFrame& frame) const {
  if (mode == FilterMode::kPassAll) return true;
  if (frame.extended && is_network_management_pgn(pgn_of(frame.id))) {
    return true;
  }
  const bool l = listed(frame);
  return mode == FilterMode::kAllowList ? l : !l;
}

bool BridgeFilter::parse_pgns(const char* text) {
  pgn_count_ = 0;
  if (for_each_number(text, 0x3FFFF, [this](unsigned long v) {
        return add_pgn(static_cast<uint32_t>(v));
      })) {
    return true;
  }
  pgn_count_ = 0;
  return false;
}

bool BridgeFilter::parse_sources(const char* text) {
  source_count_ = 0;
  if (for_each_number(text, 0xFF, [this](unsigned long v) {
        return add_source(static_cast<uint8_t>(v));
      })) {
    return true;
  }
  source_count_ = 0;
  return false;
}

bool parse_filter_mode(const char* text, FilterMode* out) {
  if (!text || !out) return false;
  if (strcmp(text, "pass_all") == 0) {
    *out = FilterMode::kPassAll;
  } else if (strcmp(text, "allow") == 0) {
    *out = FilterMode::kAllowList;
  } else if (strcmp(text, "block") == 0) {
    *out = FilterMode::kBlockList;
  } else {
    return false;
  }
  return true;
}

const char* filter_mode_name(FilterMode mode) {
  switch (mode) {
    case FilterMode::kAllowList:
      return "allow";
    case FilterMode::kBlockList:
      return "block";
    case FilterMode::kPassAll:
    default:
      return "pass_all";
  }
}

}  // namespace espos_n2k
