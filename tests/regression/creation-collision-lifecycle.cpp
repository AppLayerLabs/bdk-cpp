#include "libs/catch2/catch_amalgamated.hpp"

#include "bytes/hex.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"

#include <cryptopp/keccak.h>
#include <array>
#include <map>

namespace {

constexpr uint64_t price = 2'500'000'000;
constexpr uint64_t funding = 1'000'000'000'000'000'000;
constexpr uint64_t gasLimit = 1'000'000;
const PrivKey key(Hash(uint256_t(4)));
const Address signer = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Address parent = bytes::hex("0x060cc26038e69d73552679103271eca6e37d4ce6");
const Address createChild = bytes::hex("0x2d879b405b7a86b674ff5256e84ad905b95b4e72");
const Address beneficiary = bytes::hex("0x6a00000000000000000000000000000000000090");
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

std::array<uint8_t, 32> digest(const Bytes& input) {
  std::array<uint8_t, 32> result{};
  CryptoPP::Keccak_256 keccak;
  keccak.CalculateDigest(result.data(), input.data(), input.size());
  return result;
}

Address expectedCreate2(const Bytes& childInitcode) {
  Bytes preimage{0xff};
  Utils::appendBytes(preimage, parent);
  Bytes salt(32, 0);
  salt.back() = 7;
  Utils::appendBytes(preimage, salt);
  const auto initHash = digest(childInitcode);
  preimage.insert(preimage.end(), initHash.begin(), initHash.end());
  const auto addressHash = digest(preimage);
  return Address(Bytes(addressHash.end() - ADDRESS_SIZE, addressHash.end()));
}

Bytes childCode() {
  Bytes init{0x60, 7, 0x5f, 0x55, 0x73};
  Utils::appendBytes(init, beneficiary);
  init.push_back(0xff);
  return init;
}

Bytes constructor(const Bytes& child, bool create2, bool cancelled) {
  REQUIRE(child.size() < 128);
  const auto size = static_cast<uint8_t>(child.size());
  Bytes init{0x60, size, 0x60, 0, 0x5f, 0x39};
  if (create2) Utils::appendBytes(init, Bytes{0x60, 7});
  // Retain the returned child address at parent slot zero as a witness of
  // successful nested creation. Finalization may subsequently remove it.
  Utils::appendBytes(init, Bytes{0x60, size, 0x5f, 0x60, 11,
    static_cast<uint8_t>(create2 ? 0xf5 : 0xf0), 0x5f, 0x55});
  if (cancelled) {
    Utils::appendBytes(init, Bytes{0x5f, 0x5f, 0xfd});
  } else {
    // The returned one-byte runtime witnesses the balance credited by the
    // child during construction, including within temporary simulation.
    init.push_back(0x73);
    Utils::appendBytes(init, beneficiary);
    Utils::appendBytes(init, Bytes{0x31, 0x5f, 0x53, 0x60, 1, 0x5f, 0xf3});
  }
  REQUIRE(init.size() < 128);
  init[3] = static_cast<uint8_t>(init.size());
  Utils::appendBytes(init, child);
  return init;
}

using Rows = std::map<Bytes, Bytes>;

Rows readRows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  Rows rows;
  for (const auto& row : db.getBatch(Bytes{})) rows.emplace(row.key, row.value);
  return rows;
}

Bytes slotZero(const std::string& path, const Address& address) {
  DB db(path, DB::OpenMode::ReadOnly);
  auto key = Utils::makeBytes(address);
  key.resize(ADDRESS_SIZE + 32, 0);
  return db.get(key, DBPrefix::vmStorage);
}

struct Chain {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Chain(const std::string& name)
    : root(SDKTestSuite::createTestDumpPath(name)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {}

  State& state() { return chain.state(); }

  std::string snapshot(const std::string& name) {
    const auto path = root + '/' + name;
    state().saveSnapshot(path);
    return path;
  }

  std::pair<Hash, uint64_t> apply(uint64_t height, const Bytes& init, bool cancelled) {
    const TxBlock tx(std::nullopt, signer, init, options.getChainID(), 0, 20, 0,
                     price, gasLimit, key, {});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID())};
    const FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height, height,
      std::move(txs), Hash(uint256_t(height)), Hash{});
    std::vector<bool> succeeded;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(block, succeeded, gas, updates);
    REQUIRE(succeeded == std::vector<bool>{!cancelled});
    REQUIRE(gas.size() == 1);
    REQUIRE(gas.front() > 0);
    return {tx.hash(), gas.front()};
  }
};

} // namespace

TEST_CASE("Nested initcode destruction preserves creation status across activation simulation and replay",
          "[regression][creation-collision-lifecycle]") {
  REQUIRE(signer == bytes::hex("0x1eff47bc3a10a45d4b230b5d10e37751fe6aa718"));
  const auto childInit = childCode();
  for (const uint64_t height : {10, 11, 12}) {
    for (const bool create2 : {false, true}) {
      for (const bool cancelled : {false, true}) {
        DYNAMIC_SECTION("height " << height << ", CREATE2=" << create2 << ", cancelled=" << cancelled) {
          const auto label = std::to_string(height) + (create2 ? "Salt" : "Plain") + (cancelled ? "Cancel" : "Success");
          Chain fixture("creationLifecycle" + label);
          fixture.state().initChain(height - 1, 1'700'000'000ULL, {{validator, 10}});
          fixture.state().setBalance(signer, uint256_t(funding));
          const auto init = constructor(childInit, create2, cancelled);
          const auto child = create2 ? expectedCreate2(childInit) : createChild;
          const auto before = fixture.snapshot("before");
          const auto indexes = readRows(fixture.root + "/blocksDb/");
          Gas callGas(gasLimit);
          Gas estimateGas(gasLimit);
          const EncodedMessageVariant call{EncodedCreateMessage(signer, callGas, uint256_t(20), init)};
          const EncodedMessageVariant estimate{EncodedCreateMessage(signer, estimateGas, uint256_t(20), init)};
          if (cancelled) {
            CHECK_THROWS_AS(fixture.state().ethCall(call), VMExecutionError);
            CHECK_THROWS_AS(fixture.state().estimateGas(estimate), VMExecutionError);
          } else {
            const Bytes temporaryRuntime{static_cast<uint8_t>(height > 11 ? 11 : 0)};
            CHECK(fixture.state().ethCall(call) == temporaryRuntime);
            CHECK(fixture.state().estimateGas(estimate) > 0);
          }
          CHECK(readRows(fixture.snapshot("after-simulation")) == readRows(before));
          CHECK(readRows(fixture.root + "/blocksDb/") == indexes);
          CHECK_FALSE(fixture.chain.storage().getCallTrace(Hash{}).has_value());

          const auto [tx, gas] = fixture.apply(height, init, cancelled);
          CHECK(fixture.state().getNativeNonce(signer) == 1);
          CHECK(fixture.state().getNativeBalance(signer) + uint256_t(gas) * price + (cancelled ? 0 : 20) == funding);
          CHECK(fixture.state().getNativeNonce(parent) == (cancelled ? 0 : 2));
          CHECK(fixture.state().getNativeBalance(parent) == (cancelled ? 0 : 9));
          const bool childSurvives = height == 10 && !cancelled;
          CHECK(fixture.state().getNativeNonce(child) == (childSurvives ? 1 : 0));
          CHECK(fixture.state().getNativeBalance(child) == (childSurvives ? 11 : 0));
          CHECK(fixture.state().getNativeBalance(beneficiary) == (!cancelled && height >= 11 ? 11 : 0));
          CHECK(fixture.state().getContractCode(child).empty());
          const auto trace = fixture.chain.storage().getCallTrace(tx);
          REQUIRE(trace.has_value());
          CHECK(trace->status == (cancelled ? trace::CallStatus::EXECUTION_REVERTED : trace::CallStatus::SUCCEEDED));
          CHECK(trace->to == (cancelled ? Address{} : parent));
          REQUIRE(trace->calls.size() == 1);
          CHECK(trace->calls.front().status == trace::CallStatus::SUCCEEDED);
          CHECK(trace->calls.front().from == parent);
          CHECK(trace->calls.front().to == child);

          const auto after = fixture.snapshot("after");
          Bytes addressWord(12, 0);
          Utils::appendBytes(addressWord, child);
          Bytes storageWord(32, 0);
          storageWord.back() = 7;
          CHECK(slotZero(after, parent) == (cancelled ? Bytes{} : addressWord));
          CHECK(slotZero(after, child) == (childSurvives ? storageWord : Bytes{}));
          Chain replay("creationLifecycleReplay" + label);
          REQUIRE_NOTHROW(replay.state().loadSnapshot(before, false));
          CHECK(replay.apply(height, init, cancelled) == std::make_pair(tx, gas));
          CHECK(readRows(replay.snapshot("replayed")) == readRows(after));
        }
      }
    }
  }
}

TEST_CASE("Fixed-price admission preserves the initcode size and intrinsic gas boundary",
          "[regression][creation-collision-lifecycle]") {
  // The transaction enters block height + 1.
  for (const uint64_t height : {9, 10, 11}) {
    CAPTURE(height);
    Chain fixture("creationAdmission" + std::to_string(height));
    fixture.state().initChain(height, 1'700'000'000ULL, {{validator, 10}});
    fixture.state().setBalance(signer, uint256_t(funding));
    const auto checks = [&](std::optional<Address> to, size_t zeros, uint64_t gas, bool admitted) {
      CAPTURE(zeros, gas, admitted);
      const TxBlock tx(to, signer, Bytes(zeros, 0), fixture.options.getChainID(), 0,
                       0, 0, price, gas, key, {});
      const TxBlock canonical(tx.rlpSerialize(), fixture.options.getChainID());
      MempoolModel model;
      CHECK(fixture.state().validateTransaction(canonical, true, &model) == admitted);
      CHECK(model.empty() == !admitted);
      CHECK(fixture.state().getNativeNonce(signer) == 0);
      CHECK(fixture.state().getNativeBalance(signer) == funding);
      CHECK(fixture.state().getHeight() == height);
    };
    // The BDK profile charges 21,000 base, 4 per zero byte and 2 per
    // initcode word. The oversized payload is still valid CALL calldata.
    if (height == 9) {
      checks(std::nullopt, 49'152, 220'680, true);
      checks(std::nullopt, 49'152, 220'679, false);
      checks(std::nullopt, 49'153, 221'000, false);
      checks(beneficiary, 49'153, 221'000, true);
    } else {
      // From block 11 the EIP-7623 floor is larger:
      // 21,000 + 10 per zero byte.
      checks(std::nullopt, 49'152, 512'520, true);
      checks(std::nullopt, 49'152, 512'519, false);
      checks(std::nullopt, 49'153, 512'530, false);
      checks(beneficiary, 49'153, 512'530, true);
      checks(beneficiary, 49'153, 512'529, false);
    }
  }
}
