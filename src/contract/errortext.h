/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef BDK_CONTRACT_ERRORTEXT_H
#define BDK_CONTRACT_ERRORTEXT_H

#include "activation.h"
#include "utils/hex.h"
#include "utils/view.h"

#include <string>
#include <string_view>

/**
 * Parts of the error text for a failed call. The text only helps a person to find
 * the failure: the exact revert data travels separately. The calldata and the reason
 * can be megabytes, and every failing frame copies the text, so both are cut after
 * the last legacy height. Before it, a native contract could have kept the text.
 */
namespace ErrorText {
  inline constexpr size_t maxInputBytes = 256;
  inline constexpr size_t maxReasonBytes = 1024;

  /// Calldata as hex. A cut value ends with its full size.
  inline std::string input(View<Bytes> data, bool withPrefix, int64_t height) {
    if (height <= ContractActivation::lastLegacyHeight || data.size() <= maxInputBytes) {
      return Hex::fromBytes(data, withPrefix).get();
    }
    return Hex::fromBytes(View<Bytes>(data.subspan(0, maxInputBytes)), withPrefix).get()
      + "... (" + std::to_string(data.size()) + " bytes)";
  }

  /// Reason given by the failing contract. A cut value ends with its full size.
  inline std::string reason(std::string_view text, int64_t height) {
    if (height <= ContractActivation::lastLegacyHeight || text.size() <= maxReasonBytes) {
      return std::string(text);
    }
    return std::string(text.substr(0, maxReasonBytes)) + "... (" + std::to_string(text.size()) + " bytes)";
  }
}

#endif // BDK_CONTRACT_ERRORTEXT_H
