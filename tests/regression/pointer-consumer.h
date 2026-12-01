#pragma once

#include "contract/contracthost.h"
#include "contract/templates/nativewrapper.h"

#include <cstddef>

// C linkage makes the consumer symbol boundary explicit. Both translation
// units are built with the supported GCC16 C++23 profile.
extern "C" std::size_t approvePointerSize();
extern "C" std::size_t approvePointerAlign();
extern "C" void approvePointerBytes(unsigned char* out, std::size_t capacity);
extern "C" bool consumerApprove(
  ContractHost& host, NativeWrapper& token, const Address& from,
  const Address& at, const Address& spender, const uint256_t& amount);
