/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <vector>

#include "utils/evmcconv.h"
#include "utils/uintconv.h"
#include "utils/strconv.h"

namespace TJsonAbi {
  TEST_CASE("EVMCConv Namespace", "[unit][utils][evmcconv]") {
    SECTION("uint256 <-> evmcUint256") {
      uint256_t i = 12345678;
      evmc::uint256be resEVMC = EVMCConv::uint256ToEvmcUint256(i);
      REQUIRE(UintConv::bytesToUint256(View<Bytes>(resEVMC.bytes, 32)) == i);
      uint256_t resUINT = EVMCConv::evmcUint256ToUint256(resEVMC);
      REQUIRE(resUINT == i);
    }

    SECTION("bytes <-> evmcUint256") {
      uint256_t i = 12345678;
      evmc::uint256be iEVMC = EVMCConv::uint256ToEvmcUint256(i);
      BytesArr<32> resBYTES = EVMCConv::evmcUint256ToBytes(iEVMC);
      REQUIRE(UintConv::bytesToUint256(resBYTES) == i);
      evmc::uint256be resEVMC = EVMCConv::bytesToEvmcUint256(resBYTES);
      REQUIRE(UintConv::bytesToUint256(View<Bytes>(resEVMC.bytes, 32)) == i);
    }

    SECTION("getFunctor") {
      evmc_message msg1;
      evmc_message msg2;
      Bytes msg1Data = Bytes{0x00, 0x00};
      Bytes msg2Data = Bytes{0x01, 0x02, 0x03, 0x04, 0xab, 0xcd, 0xef, 0xff};
      msg1.input_size = 2;
      msg1.input_data = msg1Data.data();
      msg2.input_size = 8;
      msg2.input_data = msg2Data.data();
      REQUIRE(EVMCConv::getFunctor(msg1) == Functor());
      REQUIRE(EVMCConv::getFunctor(msg2) != Functor());
      REQUIRE(Hex::fromBytes(UintConv::uint32ToBytes(EVMCConv::getFunctor(msg2).value)).get() == "01020304");
    }

    SECTION("getFunctionArgs") {
      evmc_message msg1;
      evmc_message msg2;
      Bytes msg1Data = Bytes{0x00, 0x00};
      Bytes msg2Data = Bytes{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
      msg1.input_size = 2;
      msg1.input_data = msg1Data.data();
      msg2.input_size = 16;
      msg2.input_data = msg2Data.data();
      View<Bytes> get1 = EVMCConv::getFunctionArgs(msg1);
      View<Bytes> get2 = EVMCConv::getFunctionArgs(msg2);
      std::cout << "msg1 size: " << msg1.input_size << std::endl;
      std::cout << "get1 size: " << get1.size() << std::endl;
      REQUIRE(Hex::fromBytes(get1).get() == "");
      REQUIRE(Hex::fromBytes(get2).get() == "0405060708090a0b0c0d0e0f");
    }
  }
}

namespace {
  /// Independent big-endian reference: build the integer from the bytes without
  /// using any conversion helper under test.
  uint256_t referenceBigEndian(const BytesArr<32>& in) {
    uint256_t value = 0;
    for (const Byte b : in) {
      value <<= 8;
      value += b;
    }
    return value;
  }

  /// Independent extraction of the raw big-endian bytes from an EVMC value.
  BytesArr<32> asArr(const evmc::uint256be& value) {
    BytesArr<32> out{};
    for (std::size_t i = 0; i < 32; ++i) out[i] = value.bytes[i];
    return out;
  }

  void requireBytesEqual(const BytesArr<32>& actual, const BytesArr<32>& expected) {
    for (std::size_t i = 0; i < 32; ++i) REQUIRE(actual[i] == expected[i]);
  }
}

TEST_CASE("EVMCConv::bytesToEvmcUint256 exact 32-byte width contract", "[evmcconv-u256-width][abi-consumer-activation]") {
  SECTION("rejects 0, 1, 31, 33 and 64-byte views without touching buffers") {
    for (const std::size_t width : {std::size_t{0}, std::size_t{1}, std::size_t{31},
                                    std::size_t{33}, std::size_t{64}}) {
      // Eight trailing guard bytes act as canaries: a rejected conversion must
      // not read or write through the view window or past its end.
      Bytes storage(width + 8, Byte{0xA5});
      const View<Bytes> view(storage.data(), width);
      REQUIRE_THROWS_AS(EVMCConv::bytesToEvmcUint256(view), std::invalid_argument);
      // Deterministic: the same invalid width rejects the same way every time.
      REQUIRE_THROWS_AS(EVMCConv::bytesToEvmcUint256(view), std::invalid_argument);
      for (std::size_t i = 0; i < storage.size(); ++i) REQUIRE(storage[i] == Byte{0xA5});
    }
  }

  SECTION("accepts exact 32-byte big-endian vectors unchanged") {
    // Zero.
    {
      BytesArr<32> in{};
      const uint256_t expected = referenceBigEndian(in);
      REQUIRE(expected == 0);
      const evmc::uint256be out = EVMCConv::bytesToEvmcUint256(in);
      requireBytesEqual(asArr(out), in);
      REQUIRE(EVMCConv::evmcUint256ToUint256(out) == expected);
      requireBytesEqual(EVMCConv::evmcUint256ToBytes(out), in);
      const evmc::uint256be back = EVMCConv::uint256ToEvmcUint256(expected);
      requireBytesEqual(asArr(back), in);
      REQUIRE(EVMCConv::evmcUint256ToUint256(back) == expected);
    }
    // High bit set (2^255).
    {
      BytesArr<32> in{};
      in[0] = 0x80;
      const uint256_t expected = referenceBigEndian(in);
      REQUIRE(expected == (uint256_t(1) << 255));
      const evmc::uint256be out = EVMCConv::bytesToEvmcUint256(in);
      requireBytesEqual(asArr(out), in);
      REQUIRE(EVMCConv::evmcUint256ToUint256(out) == expected);
      requireBytesEqual(EVMCConv::evmcUint256ToBytes(out), in);
      REQUIRE(EVMCConv::evmcUint256ToUint256(EVMCConv::uint256ToEvmcUint256(expected)) == expected);
    }
    // Maximum (all 0xFF).
    {
      BytesArr<32> in{};
      std::fill(in.begin(), in.end(), Byte{0xFF});
      const uint256_t expected = referenceBigEndian(in);
      REQUIRE((expected >> 255) == 1);
      const evmc::uint256be out = EVMCConv::bytesToEvmcUint256(in);
      requireBytesEqual(asArr(out), in);
      REQUIRE(EVMCConv::evmcUint256ToUint256(out) == expected);
      requireBytesEqual(EVMCConv::evmcUint256ToBytes(out), in);
      REQUIRE(EVMCConv::evmcUint256ToUint256(EVMCConv::uint256ToEvmcUint256(expected)) == expected);
    }
    // Patterned bytes.
    {
      BytesArr<32> in{};
      for (std::size_t i = 0; i < in.size(); ++i) in[i] = static_cast<Byte>((i * 37 + 11) & 0xFF);
      const uint256_t expected = referenceBigEndian(in);
      const evmc::uint256be out = EVMCConv::bytesToEvmcUint256(in);
      requireBytesEqual(asArr(out), in);
      REQUIRE(EVMCConv::evmcUint256ToUint256(out) == expected);
      requireBytesEqual(EVMCConv::evmcUint256ToBytes(out), in);
      const evmc::uint256be back = EVMCConv::uint256ToEvmcUint256(expected);
      requireBytesEqual(asArr(back), in);
      REQUIRE(EVMCConv::evmcUint256ToUint256(back) == expected);
    }
    // A 32-byte window inside a larger buffer uses exactly the view width.
    {
      Bytes storage(40, Byte{0xEE});
      BytesArr<32> expected{};
      for (std::size_t i = 0; i < 32; ++i) {
        storage[i] = static_cast<Byte>(i);
        expected[i] = static_cast<Byte>(i);
      }
      const evmc::uint256be out = EVMCConv::bytesToEvmcUint256(View<Bytes>(storage.data(), 32));
      requireBytesEqual(asArr(out), expected);
      REQUIRE(EVMCConv::evmcUint256ToUint256(out) == referenceBigEndian(expected));
    }
  }
}

