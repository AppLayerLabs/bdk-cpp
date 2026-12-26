#include "precompiles.h"
#include "contract/precompiledcontractexecutor.h"
#include <boost/multiprecision/cpp_int.hpp>
#include "utils/uintconv.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace {

using BigInt = boost::multiprecision::cpp_int;
using boost::multiprecision::import_bits;

// The protocol currently only admits operands that fit the pre-existing
// uint16_t domain. Keep that explicit cap; do not invent a new
// numeric bound or widen acceptance.
constexpr uint32_t kMaxOperandSize = std::numeric_limits<uint16_t>::max();
constexpr uint32_t kOsakaMaxOperandSize = 1024;
enum class Profile { Legacy, Osaka };

// Three 256-bit length words, each in its own 32-byte slot.
constexpr uint32_t kHeaderSize = 32 * 3;

// EIP-198 reads every length as a full 256-bit big-endian word. When the input
// is shorter than the header, the missing trailing bytes are virtually zero:
// the bytes that are present are the most significant ones.
uint256_t readLengthWord(View<Bytes> input, uint64_t offset) {
  const uint64_t size = input.size();
  const uint64_t available = offset < size ? std::min<uint64_t>(32, size - offset) : 0;

  uint256_t value = 0;
  for (uint64_t i = 0; i < available; ++i) {
    value = (value << 8) | input[offset + i];
  }

  if (available < 32) {
    value <<= static_cast<unsigned>(8 * (32 - available));
  }

  return value;
}

struct Sizes {
  uint32_t base;
  uint32_t exp;
  uint32_t mod;
};

Sizes decodeSizes(View<Bytes> input, uint32_t limit) {
  const uint256_t baseWord = readLengthWord(input, 0);
  const uint256_t expWord = readLengthWord(input, 32);
  const uint256_t modWord = readLengthWord(input, 64);

  if (baseWord > limit) {
    throw std::invalid_argument("base size is too big");
  }

  if (expWord > limit) {
    throw std::invalid_argument("exp size is too big");
  }

  if (modWord > limit) {
    throw std::invalid_argument("mod size is too big");
  }

  return {baseWord.convert_to<uint32_t>(),
          expWord.convert_to<uint32_t>(),
          modWord.convert_to<uint32_t>()};
}

uint64_t operandDataAvailable(View<Bytes> input) {
  return input.size() > kHeaderSize ? input.size() - kHeaderSize : 0;
}

// Read a declared operand from the operand area. The available bytes are the
// most significant ones and every missing trailing byte is a virtual zero.
BigInt readOperand(View<Bytes> input, uint64_t offset, uint32_t size) {
  const uint64_t dataAvailable = operandDataAvailable(input);
  const uint64_t available = offset < dataAvailable
    ? std::min<uint64_t>(size, dataAvailable - offset)
    : 0;

  BigInt value = 0;
  if (available > 0) {
    const auto begin = input.begin() + kHeaderSize + offset;
    import_bits(value, begin, begin + available);

    const uint64_t missing = size - available;
    if (missing > 0) {
      value <<= static_cast<unsigned>(8 * missing);
    }
  }

  return value;
}

// Only the first min(32, exponent_length) exponent bytes are needed for gas.
// They are read with the same virtual right-zero padding as any other operand.
BigInt readExponentHead(View<Bytes> input, uint32_t baseSize, uint32_t expSize) {
  const uint32_t headSize = std::min<uint32_t>(expSize, 32);
  const uint64_t dataAvailable = operandDataAvailable(input);
  const uint64_t offset = baseSize;
  const uint64_t available = offset < dataAvailable
    ? std::min<uint64_t>(headSize, dataAvailable - offset)
    : 0;

  BigInt head = 0;
  if (available > 0) {
    const auto begin = input.begin() + kHeaderSize + offset;
    import_bits(head, begin, begin + available);

    const uint64_t missing = headSize - available;
    if (missing > 0) {
      head <<= static_cast<unsigned>(8 * missing);
    }
  }

  return head;
}

uint32_t bitLength(const BigInt& value) {
  uint32_t bits = 0;
  BigInt remaining = value;
  while (remaining > 0) {
    remaining >>= 1;
    ++bits;
  }
  return bits;
}

// EIP-2565 and EIP-7883 print pseudocode that only inspects the exponent head
// when exponent_length > 32. That printed form disagrees with EIP-198 and with
// the official Prague execution behavior, which always use the first
// min(32, exponent_length) bytes and add zero for a zero head. We implement the
// EIP-198/Prague rule here.
uint64_t adjustedExponentLength(uint32_t expSize, const BigInt& head, uint64_t tailFactor) {
  const uint32_t headBits = bitLength(head);
  const uint64_t headMsb = headBits == 0 ? 0 : headBits - 1;
  const uint64_t adjusted = expSize <= 32
    ? headMsb
    : (tailFactor * (expSize - 32)) + headMsb;
  return std::max<uint64_t>(adjusted, 1);
}

uint64_t multiplicationComplexity(uint32_t baseSize, uint32_t modSize) {
  const uint32_t maxSize = std::max(baseSize, modSize);
  const uint64_t words = (maxSize + 7) / 8;
  return words * words;
}

uint256_t gasRequired(uint32_t baseSize, uint32_t modSize, uint32_t expSize,
                      const BigInt& head, Profile profile) {
  const uint64_t complexity = multiplicationComplexity(baseSize, modSize);
  if (profile == Profile::Osaka) {
    const uint64_t osakaComplexity = std::max(baseSize, modSize) <= 32 ? 16 : 2 * complexity;
    return uint256_t(std::max<uint64_t>(500, osakaComplexity * adjustedExponentLength(expSize, head, 16)));
  }
  const uint64_t count = adjustedExponentLength(expSize, head, 8);
  const uint64_t cost = std::max<uint64_t>(200, complexity * count / 3);
  return uint256_t(cost);
}

Bytes executeModexp(View<Bytes> input, Gas& gas, Profile profile) {
  const bool osaka = profile == Profile::Osaka;
  const Sizes sizes = [&] {
    try {
      return decodeSizes(input, osaka ? kOsakaMaxOperandSize : kMaxOperandSize);
    } catch (const std::invalid_argument&) {
      if (!osaka) throw;
      gas = Gas(0);
      throw PrecompileFailure{};
    }
  }();

  // Charge from the header and exponent head before importing any operand,
  // exponentiating or allocating the output. Declared lengths may be large;
  // an unaffordable call must fail without touching that much memory.
  const BigInt expHead = readExponentHead(input, sizes.base, sizes.exp);
  gas.use(gasRequired(sizes.base, sizes.mod, sizes.exp, expHead, profile));

  if (sizes.mod == 0) {
    return {}; // empty output
  }

  const BigInt base = readOperand(input, 0, sizes.base);
  const BigInt exp = readOperand(input, static_cast<uint64_t>(sizes.base), sizes.exp);
  const BigInt mod = readOperand(input,
                                 static_cast<uint64_t>(sizes.base) + sizes.exp,
                                 sizes.mod);

  if (mod == 0 || mod == 1) {
    return Bytes(sizes.mod, 0); // zero modulus or modulus one: no remainder
  }

  BigInt result = 1;
  BigInt value = base % mod;
  BigInt exponent = exp;

  while (exponent > 0) {
    if ((exponent & 1) != 0) {
      result = (result * value) % mod;
    }

    exponent >>= 1;
    value = (value * value) % mod;
  }

  // Emit exactly modSize big-endian bytes: the magnitude is right-aligned and
  // the remaining leading bytes stay zero.
  Bytes magnitude;
  while (result > 0) {
    const BigInt byte = result & 0xff;
    magnitude.push_back(static_cast<uint8_t>(byte.convert_to<unsigned>()));
    result >>= 8;
  }
  std::reverse(magnitude.begin(), magnitude.end());

  Bytes output(sizes.mod, 0);
  std::copy(magnitude.begin(), magnitude.end(),
            output.begin() + (sizes.mod - magnitude.size()));
  return output;
}
} // namespace

Bytes precompiles::modexp(View<Bytes> input, Gas& gas) {
  return executeModexp(input, gas, Profile::Legacy);
}

Bytes precompiles::modexpOsaka(View<Bytes> input, Gas& gas) {
  return executeModexp(input, gas, Profile::Osaka);
}
