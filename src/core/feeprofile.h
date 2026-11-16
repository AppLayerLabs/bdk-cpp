#ifndef BDK_CORE_FEEPROFILE_H
#define BDK_CORE_FEEPROFILE_H

#include "utils/tx.h"
#include <limits>
#include <optional>

namespace FeeProfile {
// Consensus profile v1: 2.5 gwei from genesis.
// Caps constrain admission; priority metadata never changes the burned price.
// This is deliberately independent of per-node Options and of EVM refunds.
inline constexpr unsigned version = 1;
inline constexpr uint64_t activationHeight = 0;
inline const uint256_t price = 2'500'000'000ULL;

struct Admission {
  uint256_t reservation;
  uint256_t totalCost;
};

inline std::optional<Admission> checkAdmission(const TxBlock& tx) {
  if (tx.getMaxFeePerGas() < price) return std::nullopt;
  const uint256_t maximum = std::numeric_limits<uint256_t>::max();
  if (tx.getGasLimit() > maximum / price) return std::nullopt;
  const uint256_t reservation = tx.getGasLimit() * price;
  if (tx.getValue() > maximum - reservation) return std::nullopt;
  return Admission{reservation, tx.getValue() + reservation};
}
}

#endif
