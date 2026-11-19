#include "precompiledcontractexecutor.h"
#include "precompiles/precompiles.h"
#include "bytes/hex.h"
#include <evmone_precompiles/bls.hpp>
#include <evmone_precompiles/bn254.hpp>
#include <evmone_precompiles/kzg.hpp>
#include <algorithm>
#include <array>
#include <span>
#include <ranges>

constexpr Address RANDOM_GENERATOR_ADDRESS = bytes::hex("0x1000000000000000000000000000100000000001");

Bytes PrecompiledContractExecutor::execute(EncodedStaticCallMessage& msg) {
  if (msg.to() == RANDOM_GENERATOR_ADDRESS) {  
    return Utils::makeBytes(UintConv::uint256ToBytes(std::invoke(randomGen_)));
  }

  // assuming isPrecompiled() was already called
  switch (msg.to()[19]) {
    case 0x01:
      return precompiles::ecrecover(msg.input(), msg.gas());

    case 0x02:
      return precompiles::sha256(msg.input(), msg.gas());

    case 0x03:
      return ABI::Encoder::encodeData(Address(precompiles::ripemd160(msg.input(), msg.gas())));

    case 0x04: {
      const uint64_t dynamicGasCost = ((msg.input().size() + 31) / 32) * 3;
      msg.gas().use(15 + dynamicGasCost);
      return Bytes(msg.input());
      return Bytes(msg.input());
    }

    case 0x05: 
      return precompiles::modexp(msg.input(), msg.gas());

    case 0x09:
      return precompiles::blake2f(msg.input(), msg.gas());

    default:
      throw DynamicException("Precompiled contract not found");
  }
}

Bytes PrecompiledContractExecutor::execute(EncodedCallCodeMessage& msg) {
  // A call code message runs the code at codeAddress in the recipient's
  // context. The precompile is therefore selected by codeAddress, never by
  // the recipient (to()) which only owns storage and balance here.
  msg.gas().use(CPP_CONTRACT_CALL_COST);
  EncodedStaticCallMessage encodedMessage(msg.from(), msg.codeAddress(), msg.gas(), msg.input());
  return this->execute(encodedMessage);
}

bool PrecompiledContractExecutor::isPrecompiled(View<Address> address) const {
  if (address == RANDOM_GENERATOR_ADDRESS) {
    return true;
  }

  if (std::ranges::any_of(address | std::views::take(19), [] (Byte b) { return b != 0; })) {
    return false;
  }

  return (address[19] >= 0x01 && address[19] <= 0x05) || address[19] == 0x09;
}


namespace {
namespace bls = evmone::crypto::bls;
namespace bn = evmone::crypto::bn254;
namespace crypto = evmone::crypto;

// EIP-2537 discount schedules as used by evmone v0.24.0.
constexpr uint16_t g1Discounts[] = {1000, 949, 848, 797, 764, 750, 738, 728, 719, 712, 705,
        698, 692, 687, 682, 677, 673, 669, 665, 661, 658, 654, 651, 648, 645, 642, 640, 637, 635,
        632, 630, 627, 625, 623, 621, 619, 617, 615, 613, 611, 609, 608, 606, 604, 603, 601, 599,
        598, 596, 595, 593, 592, 591, 589, 588, 586, 585, 584, 582, 581, 580, 579, 577, 576, 575,
        574, 573, 572, 570, 569, 568, 567, 566, 565, 564, 563, 562, 561, 560, 559, 558, 557, 556,
        555, 554, 553, 552, 551, 550, 549, 548, 547, 547, 546, 545, 544, 543, 542, 541, 540, 540,
        539, 538, 537, 536, 536, 535, 534, 533, 532, 532, 531, 530, 529, 528, 528, 527, 526, 525,
        525, 524, 523, 522, 522, 521, 520, 520, 519};
constexpr uint16_t g2Discounts[] = {1000, 1000, 923, 884, 855, 832, 812, 796, 782, 770,
        759, 749, 740, 732, 724, 717, 711, 704, 699, 693, 688, 683, 679, 674, 670, 666, 663, 659,
        655, 652, 649, 646, 643, 640, 637, 634, 632, 629, 627, 624, 622, 620, 618, 615, 613, 611,
        609, 607, 606, 604, 602, 600, 598, 597, 595, 593, 592, 590, 589, 587, 586, 584, 583, 582,
        580, 579, 578, 576, 575, 574, 573, 571, 570, 569, 568, 567, 566, 565, 563, 562, 561, 560,
        559, 558, 557, 556, 555, 554, 553, 552, 552, 551, 550, 549, 548, 547, 546, 545, 545, 544,
        543, 542, 541, 541, 540, 539, 538, 537, 537, 536, 535, 535, 534, 533, 532, 532, 531, 530,
        530, 529, 528, 528, 527, 526, 526, 525, 524, 524};

uint16_t precompileIndex(View<Address> address) {
  return uint16_t((uint16_t(address[18]) << 8) | address[19]);
}

[[noreturn]] void failPrecompile(Gas& gas) {
  gas = Gas(0);
  throw PrecompileFailure{};
}

Bytes booleanResult(bool value) {
  Bytes result(32, 0);
  result.back() = value ? 1 : 0;
  return result;
}

template<size_t N>
std::array<uint8_t, N> rightPadded(View<Bytes> input) {
  std::array<uint8_t, N> padded{};
  if (!input.empty()) std::copy_n(input.begin(), std::min(N, input.size()), padded.begin());
  return padded;
}

void requireSize(View<Bytes> input, size_t expected, Gas& gas) {
  if (input.size() != expected) failPrecompile(gas);
}

void chargeMsm(View<Bytes> input, size_t pointSize, uint64_t price,
               std::span<const uint16_t> discounts, Gas& gas) {
  const size_t width = pointSize + 32;
  const size_t points = input.size() / width;
  if (points == 0 || input.size() % width != 0) failPrecompile(gas);
  gas.use(uint256_t(price) * discounts[std::min(points, discounts.size()) - 1] * points / 1000);
}
} // namespace

bool PrecompiledContractExecutor::isOsakaPrecompile(View<Address> address) {
  if (std::ranges::any_of(address | std::views::take(18), [](Byte value) { return value != 0; })) {
    return false;
  }
  const auto index = precompileIndex(address);
  return (index >= 1 && index <= 0x11) || index == 0x100;
}

Bytes PrecompiledContractExecutor::executeOsaka(View<Address> address, View<Bytes> input, Gas& gas) {
  switch (precompileIndex(address)) {
    case 0x01: return precompiles::ecrecover(input, gas);
    case 0x02: return precompiles::sha256(input, gas);
    case 0x03: return ABI::Encoder::encodeData(Address(precompiles::ripemd160(input, gas)));
    case 0x04:
      gas.use(15 + (uint256_t(input.size()) + 31) / 32 * 3);
      return Bytes(input);
    case 0x05: return precompiles::modexpOsaka(input, gas);
    case 0x06: {
      gas.use(150);
      const auto data = rightPadded<128>(input);
      const auto points = std::span{data};
      const auto first = bn::AffinePoint::from_bytes(points.first<64>());
      const auto second = bn::AffinePoint::from_bytes(points.last<64>());
      if (!first || !second || !bn::validate(*first) || !bn::validate(*second)) failPrecompile(gas);
      Bytes output(64);
      crypto::ecc::add_affine(*first, *second).to_bytes(std::span<uint8_t, 64>(output.data(), 64));
      return output;
    }
    case 0x07: {
      gas.use(6000);
      const auto data = rightPadded<96>(input);
      const auto point = bn::AffinePoint::from_bytes(std::span{data}.first<64>());
      if (!point || !bn::validate(*point)) failPrecompile(gas);
      const auto scalar = intx::be::unsafe::load<intx::uint256>(data.data() + 64);
      Bytes output(64);
      bn::mul(*point, scalar).to_bytes(std::span<uint8_t, 64>(output.data(), 64));
      return output;
    }
    case 0x08: {
      constexpr size_t width = 192;
      if (input.size() % width != 0) failPrecompile(gas);
      const size_t count = input.size() / width;
      gas.use(45'000 + uint256_t(34'000) * count);
      std::vector<std::pair<bn::AffinePoint, bn::ExtPoint>> pairs;
      pairs.reserve(count);
      for (size_t index = 0; index < count; ++index) {
        const auto* pair = input.data() + index * width;
        const auto point = bn::AffinePoint::from_bytes(std::span<const uint8_t, 64>(pair, 64));
        // The wire order puts the imaginary coefficient before the real one.
        const auto xr = bn::Fq::from_bytes(std::span<const uint8_t, 32>(pair + 96, 32));
        const auto xi = bn::Fq::from_bytes(std::span<const uint8_t, 32>(pair + 64, 32));
        const auto yr = bn::Fq::from_bytes(std::span<const uint8_t, 32>(pair + 160, 32));
        const auto yi = bn::Fq::from_bytes(std::span<const uint8_t, 32>(pair + 128, 32));
        if (!point || !xr || !xi || !yr || !yi) failPrecompile(gas);
        pairs.emplace_back(*point, bn::ExtPoint{bn::Fq2({*xr, *xi}), bn::Fq2({*yr, *yi})});
      }
      const auto result = bn::pairing_check(pairs);
      if (!result) failPrecompile(gas);
      return booleanResult(*result);
    }
    case 0x09:
      requireSize(input, 213, gas);
      if (input[212] > 1) failPrecompile(gas);
      return precompiles::blake2f(input, gas);
    case 0x0a: {
      gas.use(50'000);
      requireSize(input, 192, gas);
      const auto* data = reinterpret_cast<const std::byte*>(input.data());
      if (!crypto::kzg_verify_proof(data, data + 32, data + 64, data + 96, data + 144)) {
        failPrecompile(gas);
      }
      Bytes output(64);
      intx::be::unsafe::store(output.data(), crypto::FIELD_ELEMENTS_PER_BLOB);
      intx::be::unsafe::store(output.data() + 32, crypto::BLS_MODULUS);
      return output;
    }
    case 0x0b: {
      gas.use(375);
      requireSize(input, 256, gas);
      Bytes output(128);
      const auto* data = input.data();
      if (!bls::g1_add(output.data(), output.data() + 64, data, data + 64, data + 128, data + 192)) {
        failPrecompile(gas);
      }
      return output;
    }
    case 0x0c: {
      chargeMsm(input, 128, 12'000, g1Discounts, gas);
      Bytes output(128);
      const auto* data = input.data();
      const bool valid = input.size() == 160
        ? bls::g1_mul(output.data(), output.data() + 64, data, data + 64, data + 128)
        : bls::g1_msm(output.data(), output.data() + 64, data, input.size());
      if (!valid) failPrecompile(gas);
      return output;
    }
    case 0x0d: {
      gas.use(600);
      requireSize(input, 512, gas);
      Bytes output(256);
      const auto* data = input.data();
      if (!bls::g2_add(output.data(), output.data() + 128, data, data + 128, data + 256, data + 384)) {
        failPrecompile(gas);
      }
      return output;
    }
    case 0x0e: {
      chargeMsm(input, 256, 22'500, g2Discounts, gas);
      Bytes output(256);
      const auto* data = input.data();
      const bool valid = input.size() == 288
        ? bls::g2_mul(output.data(), output.data() + 128, data, data + 128, data + 256)
        : bls::g2_msm(output.data(), output.data() + 128, data, input.size());
      if (!valid) failPrecompile(gas);
      return output;
    }
    case 0x0f: {
      constexpr size_t width = 384;
      if (input.empty() || input.size() % width != 0) failPrecompile(gas);
      gas.use(37'700 + uint256_t(32'600) * (input.size() / width));
      Bytes output(32);
      if (!bls::pairing_check(output.data(), input.data(), input.size())) failPrecompile(gas);
      return output;
    }
    case 0x10: {
      gas.use(5'500);
      requireSize(input, 64, gas);
      Bytes output(128);
      if (!bls::map_fp_to_g1(output.data(), output.data() + 64, input.data())) failPrecompile(gas);
      return output;
    }
    case 0x11: {
      gas.use(23'800);
      requireSize(input, 128, gas);
      Bytes output(256);
      if (!bls::map_fp2_to_g2(output.data(), output.data() + 128, input.data())) failPrecompile(gas);
      return output;
    }
    case 0x100:
      gas.use(6'900);
      if (input.size() != 160 || !precompiles::p256Verify(input.data())) return {};
      return booleanResult(true);
    default: failPrecompile(gas);
  }
}
