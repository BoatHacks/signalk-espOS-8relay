/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_SRC_BUS_PAIR_H_
#define ESPOS_N2K_SRC_BUS_PAIR_H_

#include "esp_log.h"

#include "espos_n2k/twai_receiver.h"
#include "espos_n2k/twai_transmitter.h"

namespace espos_n2k {
namespace detail {

/// Whatever takes a receiver and a transmitter listens on one and sends on
/// the other, so the two must be the same bus: a mixed pair would claim an
/// address on one segment and wait for the answers on another.
inline bool same_bus(const char* tag, const TwaiReceiver* rx,
                     const TwaiTransmitter* tx) {
  if (!rx || !tx || rx->bus() == tx->bus()) return true;
  ESP_LOGE(tag, "receiver is on bus %u but transmitter on bus %u",
           (unsigned)rx->bus(), (unsigned)tx->bus());
  return false;
}

}  // namespace detail
}  // namespace espos_n2k

#endif  // ESPOS_N2K_SRC_BUS_PAIR_H_
