#include "pointer-consumer.h"

#include "contract/packedmessages.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

namespace {
using ApprovePointer = decltype(&ERC20::approve);
static_assert(sizeof(ApprovePointer) <= 64);
}

extern "C" std::size_t approvePointerSize() { return sizeof(ApprovePointer); }
extern "C" std::size_t approvePointerAlign() { return alignof(ApprovePointer); }

extern "C" void approvePointerBytes(unsigned char* out, std::size_t capacity) {
  if (out == nullptr || capacity < 64) throw std::invalid_argument("pointer buffer is too small");
  const ApprovePointer pointer = &ERC20::approve;
  std::array<unsigned char, 64> padded{};
  std::memcpy(padded.data(), &pointer, sizeof(pointer));
  std::copy(padded.begin(), padded.end(), out);
}

extern "C" bool consumerApprove(
    ContractHost& host, NativeWrapper& token, const Address& from,
    const Address& at, const Address& spender, const uint256_t& amount) {
  Gas gas(500'000);
  PackedCallMessage<ApprovePointer, const Address&, const uint256_t&> message(
    from, at, gas, uint256_t(0), token, &ERC20::approve, spender, amount);
  return host.execute(message);
}
