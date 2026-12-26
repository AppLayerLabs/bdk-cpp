#include "precompiles.h"
#include "contract/abi.h"
#include "utils/signature.h"
#include "utils/ecdsa.h"
#include "utils/uintconv.h"

#include <optional>

namespace {

constexpr auto ECRECOVER_COST = 3'000;

/// The ECRECOVER precompile reads exactly four 32-byte words from its input.
constexpr std::size_t ECRECOVER_WORD_SIZE = 32;
constexpr std::size_t ECRECOVER_INPUT_SIZE = 4 * ECRECOVER_WORD_SIZE;

/**
 * Read one big-endian 32-byte word from the fixed ECRECOVER input window.
 * Bytes at or past the end of the supplied input are treated as zero, so
 * shorter inputs are right-zero-padded and bytes after the window are ignored.
 */
BytesArr<ECRECOVER_WORD_SIZE> readWord(const View<Bytes>& input, std::size_t offset) {
  BytesArr<ECRECOVER_WORD_SIZE> word{};
  const std::size_t available = offset < input.size() ? input.size() - offset : 0;
  const std::size_t count = available < word.size() ? available : word.size();
  for (std::size_t i = 0; i < count; ++i) {
    word[i] = input[offset + i];
  }
  return word;
}

/**
 * Perform the checked ECRECOVER operation. Returns std::nullopt when the
 * recovery id is not exactly 27 or 28, when r or s is outside the open
 * interval (0, secp256k1n), or when public key recovery fails.
 */
std::optional<Address> recoverChecked(const Hash& hash, const uint256_t& v,
                                      const uint256_t& r, const uint256_t& s) {
  if (v != 27 && v != 28) {
    return std::nullopt;
  }
  if (r == 0 || r >= Secp256k1::ecConst) {
    return std::nullopt;
  }
  if (s == 0 || s >= Secp256k1::ecConst) {
    return std::nullopt;
  }

  const auto pubkey = Secp256k1::recover(
    Secp256k1::makeSig(r, s, static_cast<uint8_t>(v - 27)), hash);
  if (!pubkey) {
    return std::nullopt;
  }
  return Secp256k1::toAddress(pubkey);
}

} // namespace

namespace precompiles {

Address ecrecover(View<Hash> hash, uint8_t v, View<Hash> r, View<Hash> s) {
  const auto result = recoverChecked(
    Hash(hash), uint256_t(v),
    static_cast<uint256_t>(Hash(r)),
    static_cast<uint256_t>(Hash(s)));
  return result.value_or(Address{});
}

Bytes ecrecover(View<Bytes> input, Gas& gas) {
  gas.use(ECRECOVER_COST);

  // Fixed 128-byte window: [hash (32) | v (32) | r (32) | s (32)].
  // Missing bytes are zero and trailing bytes beyond the window are ignored.
  const auto hashWord = readWord(input, 0 * ECRECOVER_WORD_SIZE);
  const auto vWord = readWord(input, 1 * ECRECOVER_WORD_SIZE);
  const auto rWord = readWord(input, 2 * ECRECOVER_WORD_SIZE);
  const auto sWord = readWord(input, 3 * ECRECOVER_WORD_SIZE);

  const auto result = recoverChecked(
    Hash(hashWord),
    UintConv::bytesToUint256(View<Bytes>(vWord)),
    UintConv::bytesToUint256(View<Bytes>(rWord)),
    UintConv::bytesToUint256(View<Bytes>(sWord)));

  if (!result) {
    return Bytes{};
  }
  return ABI::Encoder::encodeData(*result);
}

} // namespace precompiles
