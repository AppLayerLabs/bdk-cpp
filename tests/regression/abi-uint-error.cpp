// SPDX-License-Identifier: MIT
//
// An out-of-range uintN argument is
// rejected with the ABI error type of the other noncanonical words.
//
// Which words are accepted does not change at any height. The text of the
// error does: a native failure reaches an EVM caller as Error(string) return
// data, the caller can branch on it, and that changes the gas the transaction
// uses. Heights up to lastLegacyHeight therefore keep the old text.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/activation.h"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"

#include "../sdktestsuite.hpp"

#include <evmone/evmone.h>

#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace abi_uint {

constexpr int64_t kLegacy = ContractActivation::lastLegacyHeight;
constexpr int64_t kActive = ContractActivation::lastLegacyHeight + 1;
constexpr uint64_t kGas = 1'000'000;
const uint256_t kMax = std::numeric_limits<uint256_t>::max();
// The conversion's text for uint8_t. Wider types have their own, see conversionText().
const std::string kOldText = "Could not convert to the target type - -value is out of range.";
const std::string kNewText = "ABI: noncanonical uint word";

std::string expectedText(int64_t height) { return height > kLegacy ? kNewText : kOldText; }

Bytes joined(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const auto& part : parts) Utils::appendBytes(out, part);
  return out;
}

Bytes wordOf(const uint256_t& value) { return ABI::Encoder::encodeData(value); }

// The rejection as (is std::invalid_argument, text); empty when the word is accepted.
template <typename Decode> std::optional<std::pair<bool, std::string>> rejection(Decode decode) {
  try {
    decode();
    return std::nullopt;
  } catch (const std::exception& error) {
    return std::pair{dynamic_cast<const std::invalid_argument*>(&error) != nullptr, std::string(error.what())};
  }
}

// The text of the plain conversion the decoder has always used.
template <typename T> std::string conversionText(const uint256_t& value) {
  const auto refused = rejection([&] { (void)static_cast<T>(value); });
  REQUIRE(refused.has_value());
  return refused->second;
}

template <typename T> void range(unsigned bits) {
  const uint256_t maximum = (uint256_t(1) << bits) - 1;
  for (const int64_t height : {int64_t(0), kLegacy, kActive, kActive + 1000}) {
    INFO("uint" << bits << " height " << height);
    for (const uint256_t& value : {uint256_t(0), uint256_t(1), maximum}) {
      CHECK(uint256_t(std::get<0>(ABI::Decoder::decodeDataAtHeight<T>(wordOf(value), height))) == value);
    }
    for (const uint256_t& value : {uint256_t(maximum + 1), uint256_t(uint256_t(1) << 255), kMax}) {
      INFO("value " << value.str());
      const auto refused = rejection([&] { ABI::Decoder::decodeDataAtHeight<T>(wordOf(value), height); });
      REQUIRE(refused.has_value());
      CHECK(refused->first);
      CHECK(refused->second == (height > kLegacy ? kNewText : conversionText<T>(value)));
    }
  }
  // Persisted data is decoded without a height and keeps the old text.
  const auto refused = rejection([&] { ABI::Decoder::decodeData<T>(wordOf(maximum + 1)); });
  REQUIRE(refused.has_value());
  CHECK(refused->first);
  CHECK(refused->second == conversionText<T>(maximum + 1));
}

Address at(uint8_t last) {
  Bytes raw(20, 0);
  raw[18] = 0xe7;
  raw[19] = last;
  return Address(raw);
}

const Address kSender = at(1);
const Address kProbe = at(2);
const Address kCatcher = at(3);

class UintProbe final : public DynamicContract {
  public:
    uint64_t calls = 0;

    UintProbe(const Address& self, const Address& creator, uint64_t chain)
      : DynamicContract("AbiUintErrorProbe", self, creator, chain) {
      registerMemberFunctions(std::make_tuple("small", &UintProbe::small, FunctionTypes::NonPayable, this));
    }
    void small(const uint8_t&) { ++calls; }
};

// calldata: target word, expected hash word, child input. CALLs the target,
// ignores its status, and hashes the return data. Stops when the hash is the
// expected one and otherwise burns all gas with INVALID.
const Bytes kCatcherCode = Hex::toBytes("604036038060405f375f5f825f5f5f355af1503d5f5f3e3d5f2060203514602257fe5b00");

struct Result {
  std::optional<std::string> error;
  uint64_t used = 0;
};

struct World {
  const std::string path;
  const Options options;
  Blockchain chain;
  std::unique_ptr<evmc_vm, void (*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  UintProbe* probe = nullptr;

  explicit World(const std::string& name)
    : path(SDKTestSuite::createTestDumpPath(name)), options(SDKTestSuite::getOptionsForTest(path)),
      chain(options, path) {
    accounts.emplace(kSender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    auto native = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    native->contractType = ContractType::CPP;
    accounts.emplace(kProbe, std::move(native));
    auto owned = std::make_unique<UintProbe>(kProbe, kSender, options.getChainID());
    probe = owned.get();
    contracts.emplace(kProbe, std::move(owned));
    auto shared = std::make_shared<Bytes>(kCatcherCode);
    auto evm = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    evm->code = shared;
    evm->codeHash = Utils::sha3(*shared);
    evm->contractType = ContractType::EVM;
    accounts.emplace(kCatcher, std::move(evm));
    code.emplace(Utils::sha3(*shared), shared);
  }

  Result run(int64_t height, const Address& to, const Bytes& input) {
    auto context = ExecutionContext::Builder().storage(slots).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(1).txIndex(0).blockCoinbase(Address{})
      .txOrigin(kSender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), chain.storage(), Hash{}, context,
                      ContractHost::ExecutionMode::IncludedTransaction);
    Gas gas(kGas);
    Result result;
    try {
      host.stage(EncodedCallMessage(kSender, to, gas, uint256_t(0), input));
    } catch (const std::exception& failure) {
      result.error = std::string(failure.what());
    }
    result.used = kGas - static_cast<uint64_t>(gas);
    host.finalize(result.error ? ContractHost::Outcome::Failure : ContractHost::Outcome::Success);
    return result;
  }
};

Bytes smallCall(const uint256_t& value) {
  const auto hash = Utils::sha3(StrConv::stringToBytes("small(uint8)"));
  return joined({Bytes(hash.begin(), hash.begin() + 4), wordOf(value)});
}

Bytes caught(const std::string& text, const Bytes& input) {
  const auto hash = Utils::sha3(ABI::Encoder::encodeError(text));
  return joined({ABI::Encoder::encodeData(kProbe), Bytes(hash.begin(), hash.end()), input});
}

} // namespace abi_uint

TEST_CASE("Out-of-range uintN words raise the ABI error type at every height",
          "[regression][abi-uint]") {
  using namespace abi_uint;
  CHECK(conversionText<uint8_t>(0x100) == kOldText);
  range<uint8_t>(8);
  range<uint16_t>(16);
  range<uint24_t>(24);
  range<uint32_t>(32);
  range<uint40_t>(40);
  range<uint64_t>(64);
  range<uint72_t>(72);
  range<uint128_t>(128);
  range<uint136_t>(136);
  range<uint160_t>(160);
  range<uint248_t>(248);

  for (const int64_t height : {kLegacy, kActive}) {
    INFO("height " << height);
    CHECK(std::get<0>(ABI::Decoder::decodeDataAtHeight<uint256_t>(wordOf(kMax), height)) == kMax);
    // The same word as a later argument, an array element and a tuple member.
    // (std::vector<uint8_t> is `bytes` in the ABI, so the array holds uint16.)
    const Bytes bad = wordOf(uint256_t(0x100));
    const Bytes badWide = wordOf(uint256_t(0x10000));
    const std::string wideText = height > kLegacy ? kNewText : conversionText<uint16_t>(0x10000);
    const auto array = rejection([&] { ABI::Decoder::decodeDataAtHeight<std::vector<uint16_t>>(
      joined({wordOf(0x20), wordOf(2), wordOf(1), badWide}), height); });
    REQUIRE(array.has_value());
    CHECK(array->first);
    CHECK(array->second == wideText);
    const std::vector<std::optional<std::pair<bool, std::string>>> nested{
      rejection([&] { ABI::Decoder::decodeDataAtHeight<uint256_t, uint8_t>(joined({wordOf(7), bad}), height); }),
      rejection([&] { ABI::Decoder::decodeDataAtHeight<std::tuple<uint8_t, uint256_t>>(
        joined({bad, wordOf(7)}), height); }),
    };
    for (const auto& refused : nested) {
      REQUIRE(refused.has_value());
      CHECK(refused->first);
      CHECK(refused->second == expectedText(height));
    }
  }
}

TEST_CASE("An EVM caller reads the uintN rejection text, which changes only above the last legacy height",
          "[regression][abi-uint]") {
  using namespace abi_uint;
  World world("abiUintCaught");
  const Bytes bad = smallCall(0x100);
  for (const int64_t height : {kLegacy, kActive}) {
    INFO("height " << height);
    const uint64_t callsBefore = world.probe->calls;
    // Control: the maximum is accepted by the method.
    CHECK_FALSE(world.run(height, kProbe, smallCall(0xff)).error.has_value());
    CHECK(world.probe->calls == callsBefore + 1);

    // A caught native failure still fails the transaction, at both heights.
    // The caller has already seen the text by then: with the expected text it
    // stops, with the other one it burns all its gas, so the text decides how
    // much gas the transaction really uses.
    const auto& other = height > kLegacy ? kOldText : kNewText;
    const auto matched = world.run(height, kCatcher, caught(expectedText(height), bad));
    const auto mismatched = world.run(height, kCatcher, caught(other, bad));
    CHECK(matched.error == "Reverted due to C++ call failure");
    CHECK(matched.used < 100'000);
    CHECK(mismatched.error.has_value());
    CHECK(mismatched.used == kGas);
    CHECK(world.probe->calls == callsBefore + 1);
  }
}
