#include "libs/catch2/catch_amalgamated.hpp"

#include "bytes/hex.h"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"

#include <algorithm>
#include <initializer_list>
#include <map>
#include <optional>

namespace {

const PrivKey key(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Address beneficiary = bytes::hex("0x00000000000000000000000000000000000000b0");
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

Bytes selfdestructTo(const Address& target) {
  Bytes code{0x73}; // PUSH20 beneficiary, SELFDESTRUCT.
  Utils::appendBytes(code, target);
  code.push_back(0xff);
  return code;
}

Bytes initialStorage() {
  return Bytes{0x60, 7, 0x5f, 0x55}; // Store 7 at slot 0.
}

Bytes deploy(const Bytes& runtime, Bytes init = {}) {
  REQUIRE(runtime.size() < 246);
  REQUIRE(init.size() < 246);
  const auto length = static_cast<uint8_t>(runtime.size());
  const auto start = static_cast<uint8_t>(init.size() + 10);
  Utils::appendBytes(init, Bytes{0x60, length, 0x60, start, 0x5f, 0x39,
                                0x60, length, 0x5f, 0xf3});
  Utils::appendBytes(init, runtime);
  return init;
}

Bytes cancelAfterCall(const Address& callee) {
  Bytes code{0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x73};
  Utils::appendBytes(code, callee);
  Utils::appendBytes(code, Bytes{0x5a, 0xf1, 0x50, 0x5f, 0x5f, 0xfd});
  return code;
}

struct Call {
  std::optional<Address> recipient;
  Bytes data;
  uint64_t nonce;
  uint64_t value = 0;
};

struct Chain {
  std::string root;
  Options options;
  Blockchain blockchain;

  explicit Chain(const std::string& name)
    : root(SDKTestSuite::createTestDumpPath(name)), options(SDKTestSuite::getOptionsForTest(root)),
      blockchain(options, root) {}

  void init(uint64_t baseHeight) {
    state().initChain(baseHeight, 1'700'000'000ULL, {{validator, 10}});
    state().setBalance(sender, uint256_t("1000000000000000000000"));
  }

  State& state() { return blockchain.state(); }

  void apply(uint64_t height, std::initializer_list<Call> calls,
             const std::vector<bool>& expected) {
    CAPTURE(height);
    std::vector<std::shared_ptr<TxBlock>> txs;
    for (const auto& call : calls) {
      const TxBlock tx(call.recipient, sender, call.data, options.getChainID(), call.nonce,
                       call.value, 0, FeeProfile::price, 1'000'000, key, {});
      txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    }
    const FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height, height,
      std::move(txs), Hash(uint256_t(height)), Hash{});
    std::vector<bool> succeeded;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(block, succeeded, gas, updates);
    REQUIRE(succeeded == expected);
    REQUIRE(gas.size() == expected.size());
  }

  std::string snapshot(const std::string& name) {
    const auto path = root + '/' + name;
    state().saveSnapshot(path);
    return path;
  }
};

std::map<Bytes, Bytes> snapshotRows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> rows;
  for (const auto& row : db.getBatch(Bytes{})) rows.emplace(row.key, row.value);
  return rows;
}

bool snapshotContainsAccount(const std::string& path, const Address& address) {
  DB db(path, DB::OpenMode::ReadOnly);
  const auto accounts = db.getBatch(DBPrefix::nativeAccounts);
  return std::ranges::any_of(accounts, [&](const auto& row) {
    return row.key == Utils::makeBytes(address);
  });
}

std::optional<Hash> snapshotStorageAt(const std::string& path, const Address& address, const Hash& slot) {
  DB db(path, DB::OpenMode::ReadOnly);
  auto key = Utils::makeBytes(address);
  Utils::appendBytes(key, slot);
  for (const auto& row : db.getBatch(DBPrefix::vmStorage)) {
    if (row.key == key) return Hash(row.value);
  }
  return std::nullopt;
}

std::optional<Hash> snapshotStorageAtZero(const std::string& path, const Address& address) {
  return snapshotStorageAt(path, address, Hash{});
}

} // namespace

TEST_CASE("SELFDESTRUCT preserves height 10 replay and transfers a preexisting contract balance at height 11",
          "[regression][selfdestruct-eip6780]") {
  Chain chain("destructionBoundary");
  chain.init(8);
  const Address source = generateContractAddress(uint64_t(0), sender);
  const auto runtime = selfdestructTo(beneficiary);
  chain.apply(9, {{std::nullopt, deploy(runtime, initialStorage()), 0, 17}}, {true});
  const auto base = chain.snapshot("base");

  chain.apply(10, {{source, {}, 1}}, {true});
  CHECK(chain.state().getNativeBalance(source) == 17);
  CHECK(chain.state().getNativeBalance(beneficiary) == 0);
  CHECK(chain.state().getNativeNonce(source) == 1);
  CHECK(chain.state().getContractCode(source) == runtime);
  const auto historical = chain.snapshot("historical");
  CHECK(snapshotStorageAtZero(historical, source) == Hash(uint256_t(7)));
  Chain replay("destructionHistoricalReplay");
  REQUIRE_NOTHROW(replay.state().loadSnapshot(base, false));
  replay.apply(10, {{source, {}, 1}}, {true});
  CHECK(snapshotRows(replay.snapshot("replayed")) == snapshotRows(historical));

  chain.apply(11, {{source, {}, 2}}, {true});
  CHECK(chain.state().getNativeBalance(source) == 0);
  CHECK(chain.state().getNativeBalance(beneficiary) == 17);
  CHECK(chain.state().getNativeNonce(source) == 1);
  CHECK(chain.state().getContractCode(source) == runtime);
  const auto activated = chain.snapshot("activated");
  CHECK(snapshotContainsAccount(activated, source));
  CHECK(snapshotStorageAtZero(activated, source) == Hash(uint256_t(7)));
}

TEST_CASE("SELFDESTRUCT removes only its same-transaction creation after activation",
          "[regression][selfdestruct-eip6780]") {
  Chain chain("destructionConstructor");
  chain.init(9);
  const auto legacySource = generateContractAddress(uint64_t(0), sender);
  const auto activeSource = generateContractAddress(uint64_t(1), sender);
  auto init = initialStorage();
  Utils::appendBytes(init, selfdestructTo(beneficiary));

  chain.apply(10, {{std::nullopt, init, 0, 11}}, {true});
  CHECK(chain.state().getNativeBalance(legacySource) == 11);
  CHECK(chain.state().getNativeNonce(legacySource) == 1);
  CHECK(chain.state().getNativeBalance(beneficiary) == 0);
  const auto legacy = chain.snapshot("legacy");
  CHECK(snapshotContainsAccount(legacy, legacySource));
  CHECK(snapshotStorageAtZero(legacy, legacySource) == Hash(uint256_t(7)));

  chain.apply(11, {{std::nullopt, init, 1, 17}}, {true});
  CHECK(chain.state().getNativeBalance(beneficiary) == 17);
  CHECK(chain.state().getNativeBalance(activeSource) == 0);
  CHECK(chain.state().getNativeNonce(activeSource) == 0);
  CHECK(chain.state().getContractCode(activeSource).empty());
  const auto finalized = chain.snapshot("activated");
  CHECK_FALSE(snapshotContainsAccount(finalized, activeSource));
  CHECK_FALSE(snapshotStorageAtZero(finalized, activeSource).has_value());
  CHECK(snapshotContainsAccount(finalized, legacySource));
  CHECK(snapshotStorageAtZero(finalized, legacySource) == Hash(uint256_t(7)));
  Chain restored("destructionConstructorRestore");
  REQUIRE_NOTHROW(restored.state().loadSnapshot(finalized, false));
  CHECK(snapshotRows(restored.snapshot("restored")) == snapshotRows(finalized));
  CHECK(restored.state().getNativeBalance(legacySource) == 11);
}

TEST_CASE("SELFDESTRUCT through a cancelled enclosing frame preserves the native beneficiary and source",
          "[regression][selfdestruct-eip6780]") {
  Chain chain("destructionRollback");
  chain.init(8);
  const Address source = generateContractAddress(uint64_t(0), sender);
  const Address relay = generateContractAddress(uint64_t(1), sender);
  const auto target = ProtocolContractAddresses.at("ContractManager");
  const auto runtime = selfdestructTo(target);
  const auto nativeBalance = chain.state().getNativeBalance(target);
  const auto nativeCode = chain.state().getContractCode(target);
  REQUIRE_FALSE(nativeCode.empty());
  chain.apply(9, {{std::nullopt, deploy(runtime), 0, 17},
                  {std::nullopt, deploy(cancelAfterCall(source)), 1}}, {true, true});

  chain.apply(10, {{source, {}, 2}}, {true});
  CHECK(chain.state().getNativeBalance(source) == 17);
  CHECK(chain.state().getNativeBalance(target) == nativeBalance);
  CHECK(chain.state().getContractCode(target) == nativeCode);
  chain.apply(11, {{relay, {}, 3}}, {false});
  CHECK(chain.state().getNativeBalance(source) == 17);
  CHECK(chain.state().getNativeBalance(target) == nativeBalance);
  CHECK(chain.state().getContractCode(target) == nativeCode);

  chain.apply(12, {{source, {}, 4}}, {true});
  CHECK(chain.state().getNativeBalance(source) == 0);
  CHECK(chain.state().getNativeBalance(target) == nativeBalance + 17);
  CHECK(chain.state().getContractCode(target) == nativeCode);
  CHECK(chain.state().getContractCode(source) == runtime);
}

TEST_CASE("Eligible deletion removes untouched materialized zero slots and preserves other storage",
          "[regression][selfdestruct-eip6780][selfdestruct-zero-slot]") {
  Chain chain("destructionMaterializedZero");
  chain.init(10);
  const auto source = generateContractAddress(uint64_t(0), sender);
  const Address unrelated = bytes::hex("0x0200000000000000000000000000000000000000");
  const Hash untouchedSlot(uint256_t(9));
  const Hash unrelatedValue(uint256_t(17));

  const auto seed = chain.snapshot("seed");
  const auto legacy = chain.root + "/legacy";
  {
    DBBatch batch;
    for (const auto& row : DB(seed, DB::OpenMode::ReadOnly).getBatch(Bytes{})) batch.push_back(row);
    batch.push_back(Utils::makeBytes(bytes::join(source, untouchedSlot)), Hash{}, DBPrefix::vmStorage);
    batch.push_back(Utils::makeBytes(bytes::join(unrelated, untouchedSlot)), Hash{}, DBPrefix::vmStorage);
    batch.push_back(Utils::makeBytes(bytes::join(unrelated, Hash{})), unrelatedValue, DBPrefix::vmStorage);
    DB db(legacy);
    REQUIRE(db.putBatch(batch));
  }
  REQUIRE_NOTHROW(chain.state().loadOldSnapshot(legacy));
  const auto base = chain.snapshot("base");
  REQUIRE(snapshotStorageAt(base, source, untouchedSlot) == Hash{});
  REQUIRE(chain.state().debugStorageOccupancyCount(source) == 0);

  auto init = initialStorage();
  Utils::appendBytes(init, selfdestructTo(beneficiary));
  const Call create{std::nullopt, init, 0, 13};
  chain.apply(11, {create}, {true});
  CHECK(chain.state().getNativeBalance(beneficiary) == 13);
  CHECK(chain.state().debugStorageOccupancyMatchesMap());
  const auto finalized = chain.snapshot("finalized");
  CHECK_FALSE(snapshotContainsAccount(finalized, source));
  CHECK_FALSE(snapshotStorageAtZero(finalized, source).has_value());
  CHECK_FALSE(snapshotStorageAt(finalized, source, untouchedSlot).has_value());
  CHECK(snapshotStorageAt(finalized, unrelated, untouchedSlot) == Hash{});
  CHECK(snapshotStorageAtZero(finalized, unrelated) == unrelatedValue);

  Chain replay("destructionMaterializedZeroReplay");
  REQUIRE_NOTHROW(replay.state().loadSnapshot(base, false));
  replay.apply(11, {create}, {true});
  const auto recreated = replay.snapshot("replayed");
  CHECK_FALSE(snapshotStorageAt(recreated, source, untouchedSlot).has_value());
  CHECK(snapshotRows(recreated) == snapshotRows(finalized));
}
