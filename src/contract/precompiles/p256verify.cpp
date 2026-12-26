#include <evmone_precompiles/secp256r1.hpp>

#include <algorithm>

namespace precompiles {
bool p256Verify(const uint8_t* input) noexcept {
  ethash::hash256 digest{};
  std::copy_n(input, sizeof(digest), digest.bytes);
  return evmone::crypto::secp256r1::verify(digest,
    intx::be::unsafe::load<intx::uint256>(input + 32),
    intx::be::unsafe::load<intx::uint256>(input + 64),
    intx::be::unsafe::load<intx::uint256>(input + 96),
    intx::be::unsafe::load<intx::uint256>(input + 128));
}
}
