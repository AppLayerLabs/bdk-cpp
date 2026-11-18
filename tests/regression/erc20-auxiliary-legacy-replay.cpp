#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#ifndef BUILD_TESTNET
namespace {

using Rows = std::map<Bytes, Bytes>;

const PrivKey key(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address token = generateContractAddress(uint64_t(0), sender);
const Address first(Hex::toBytes("0x000000000000000000000000000000000000a801"));
const Address second(Hex::toBytes("0x000000000000000000000000000000000000a802"));

Bytes calldata(const std::string& signature, const Bytes& args = {}) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes result(digest.begin(), digest.begin() + 4);
  Utils::appendBytes(result, args);
  return result;
}

Bytes joined(const auto& prefix, const auto& suffix) {
  return Utils::makeBytes(bytes::join(prefix, suffix));
}

const Bytes tokenPrefix = joined(DBPrefix::contracts, token);
const Bytes auxPrefix = joined(tokenPrefix, StrConv::stringToBytes("erc20_aux_"));
const Bytes markerKey = joined(auxPrefix, Bytes{'M'});

Bytes metadata(const std::string& keyName) {
  return joined(DBPrefix::snapshotMetadata, StrConv::stringToBytes(keyName));
}

Rows readRows(const std::string& path, const Bytes& prefix = {}) {
  DB db(path, DB::OpenMode::ReadOnly);
  Rows rows;
  for (const auto& entry : db.getBatch(prefix)) rows.emplace(entry.key, entry.value);
  return rows;
}

void writeRows(const std::string& path, const Rows& rows) {
  DB db(path);
  DBBatch batch;
  for (const auto& [keyBytes, value] : rows) batch.push_back(DBEntry(keyBytes, value));
  db.putBatch(batch);
}

bool hasPrefix(const Bytes& keyBytes, const Bytes& prefix) {
  return keyBytes.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), keyBytes.begin());
}

void writeLegacy(const std::string& path, Rows rows) {
  REQUIRE(rows.contains(markerKey));
  const auto countsPrefix = metadata("count.");
  std::erase_if(rows, [&](const auto& entry) {
    return hasPrefix(entry.first, auxPrefix) || hasPrefix(entry.first, countsPrefix);
  });
  for (const auto* name : {"schema_", "activation_", "rows_", "digest_"}) {
    REQUIRE(rows.erase(metadata(name)) == 1);
  }
  writeRows(path, rows);
}

Bytes beWord(uint64_t value, std::size_t size) {
  Bytes word(size, 0);
  for (auto it = word.rbegin(); it != word.rend() && value != 0; ++it) {
    *it = static_cast<uint8_t>(value);
    value >>= 8;
  }
  return word;
}

Bytes relationKey(uint64_t index, const Address& address) {
  return joined(joined(Bytes{'V'}, beWord(index, 32)), address);
}

Rows expectedAux(unsigned char provenance, bool generated, uint64_t additions) {
  Bytes marker{'B', 'D', 'K', '2', 2, provenance};
  Utils::appendBytes(marker, beWord(generated ? 2 : 0, 8));
  Utils::appendBytes(marker, beWord(generated ? 2 : 0, 8));
  Utils::appendBytes(marker, beWord(generated ? (additions == 0 ? 2 : 4) : 0, 8));
  Rows rows{{Bytes{'M'}, marker}};
  if (generated) {
    rows.emplace(joined(Bytes{'A'}, beWord(0, 8)), first.asBytes());
    rows.emplace(joined(Bytes{'A'}, beWord(1, 8)), second.asBytes());
    rows.emplace(relationKey(2, first), beWord(0, 32));
    rows.emplace(relationKey(2, second), beWord(0, 32));
    if (additions != 0) {
      rows.emplace(relationKey(0, first), beWord(additions, 32));
      rows.emplace(relationKey(1, second), beWord(additions, 32));
    }
  }
  return rows;
}

Options traceOptions(const std::string& root) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), IndexingMode::RPC_TRACE, base.getCometBFT());
}

struct Outcome {
  uint64_t gas;
  bool success;
  Bytes output;
  bool operator==(const Outcome&) const = default;
};

struct Replay {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Replay(const std::string& name)
    : root(SDKTestSuite::createTestDumpPath(name)), options(traceOptions(root)), chain(options, name) {}

  State& state() { return chain.state(); }

  std::shared_ptr<FinalizedBlock> next(const Address& target, const Bytes& input) {
    const auto height = state().getHeight() + 1;
    const TxBlock tx(target, sender, input, options.getChainID(), state().getNativeNonce(sender),
                     0, FeeProfile::price, FeeProfile::price, 1'000'000, key, {});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID())};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      height == 1 ? Hash{} : Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height)), Hash{});
  }

  Outcome apply(const FinalizedBlock& block) {
    std::vector<bool> status;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(block, status, gas, updates);
    REQUIRE(status == std::vector<bool>{true});
    REQUIRE(gas.size() == 1);
    CHECK(gas.front() > 0);
    const auto hash = block.getTxs().front()->hash();
    const auto receipt = chain.storage().getTxAdditionalData(hash);
    REQUIRE(receipt.has_value());
    CHECK(receipt->hash == hash);
    CHECK(receipt->gasUsed == gas.front());
    CHECK(receipt->succeeded == status.front());
    const auto trace = chain.storage().getCallTrace(hash);
    REQUIRE(trace.has_value());
    CHECK(trace->status == trace::CallStatus::SUCCEEDED);
    return {gas.front(), status.front(), trace->output};
  }

  std::string save(const std::string& label) {
    const auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }

  void createToken() {
    state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
    state().setBalance(sender, uint256_t("1000000000000000000000"));
    const auto create = calldata("createNewERC20Contract(string,string,uint8,uint256)",
      ABI::Encoder::encodeData(std::string("Replay"), std::string("RPL"), uint8_t(18), uint256_t(100)));
    apply(*next(ProtocolContractAddresses.at("ContractManager"), create));
    REQUIRE_FALSE(state().getContractCode(token).empty());
  }
};

bool rejectFirstAuxAddress(const Bytes& keyBytes, const Bytes&) {
  return keyBytes == joined(auxPrefix, joined(Bytes{'A'}, beWord(0, 8)));
}

struct ScopedPublicationFault {
  ScopedPublicationFault() { State::setSnapshotWriteFaultPredicateForTest(&rejectFirstAuxAddress); }
  ~ScopedPublicationFault() { State::clearSnapshotWriteFaultPredicateForTest(); }
};

} // namespace

TEST_CASE("ERC20 auxiliary history survives signed replay from an earlier complete snapshot",
          "[regression][erc20-aux-legacy-replay]") {
  Replay live("ERC20AuxLive");
  live.createToken();
  const auto origin = live.save("before-work");
  const auto originRows = readRows(origin);
  CHECK(readRows(origin, auxPrefix) == expectedAux(0, false, 0));
  const auto legacyEmpty = live.root + "/legacy-empty";
  writeLegacy(legacyEmpty, originRows);
  CHECK(readRows(legacyEmpty, auxPrefix).empty());

  const auto generate = live.next(token, calldata("generate(address[])", ABI::Encoder::encodeData(
    std::vector<Address>{first, second})));
  const auto generated = live.apply(*generate);
  CHECK(generated.output.empty());
  const auto add = live.next(token, calldata("addall()"));
  const auto added = live.apply(*add);
  CHECK(added.output.empty());
  const auto checkpoint = live.save("after-work");
  const auto checkpointRows = readRows(checkpoint);
  CHECK(readRows(checkpoint, auxPrefix) == expectedAux(0, true, 1));
  const auto legacyNonempty = live.root + "/legacy-nonempty";
  writeLegacy(legacyNonempty, checkpointRows);
  CHECK(readRows(legacyNonempty, auxPrefix).empty());

  const auto transfer = live.next(token, calldata("transfer(address,uint256)",
    ABI::Encoder::encodeData(first, uint256_t(7))));
  const auto transferred = live.apply(*transfer);
  CHECK(transferred.output == beWord(1, 32));
  const auto addAgain = live.next(token, calldata("addall()"));
  const auto addedAgain = live.apply(*addAgain);
  CHECK(addedAgain.output.empty());
  const auto tip = live.save("tip");
  const auto tipRows = readRows(tip);
  CHECK(readRows(tip, auxPrefix) == expectedAux(0, true, 2));
  CHECK(tipRows.at(joined(joined(tokenPrefix, StrConv::stringToBytes("balances_")), first)) == Bytes{7});

  Replay replay("ERC20AuxReplay");
  replay.state().loadSnapshot(origin);
  CHECK(replay.apply(*generate) == generated);
  CHECK(replay.apply(*add) == added);
  CHECK(replay.apply(*transfer) == transferred);
  CHECK(replay.apply(*addAgain) == addedAgain);
  CHECK(readRows(replay.save("tip")) == tipRows);

  Replay legacy("ERC20AuxLegacy");
  legacy.state().loadSnapshot(origin);
  CHECK_THROWS_WITH(legacy.state().loadSnapshot(legacyEmpty),
    Catch::Matchers::ContainsSubstring("missing publication schema metadata"));
  CHECK_THROWS_WITH(legacy.state().loadSnapshot(legacyNonempty),
    Catch::Matchers::ContainsSubstring("missing publication schema metadata"));
  CHECK(readRows(legacy.save("after-rejection")) == originRows);

  // The caller supplies the matching certified block context to isolate the
  // legacy state import. The normal recovery loader rejects both old images.
  legacy.state().loadOldSnapshot(legacyEmpty);
  CHECK(readRows(legacy.save("empty-import"), auxPrefix) == expectedAux(1, false, 0));
  CHECK(legacy.apply(*generate) == generated);
  CHECK(legacy.apply(*add) == added);
  CHECK(legacy.apply(*transfer) == transferred);
  CHECK(legacy.apply(*addAgain) == addedAgain);
  const auto emptyReplayPath = legacy.save("empty-import-tip");
  CHECK(readRows(emptyReplayPath, auxPrefix) == expectedAux(1, true, 2));
  auto legacyRows = readRows(emptyReplayPath);
  auto completeRows = tipRows;
  REQUIRE(legacyRows.erase(markerKey) == 1);
  REQUIRE(completeRows.erase(markerKey) == 1);
  REQUIRE(legacyRows.erase(metadata("digest_")) == 1);
  REQUIRE(completeRows.erase(metadata("digest_")) == 1);
  CHECK(legacyRows == completeRows);

  Replay lossy("ERC20AuxLossy");
  lossy.state().loadSnapshot(checkpoint);
  lossy.state().loadOldSnapshot(legacyNonempty);
  CHECK(readRows(lossy.save("nonempty-import"), auxPrefix) == expectedAux(1, false, 0));
  CHECK(lossy.apply(*transfer) == transferred);
  CHECK(lossy.apply(*addAgain) == addedAgain);
  CHECK(readRows(lossy.save("nonempty-import-tip"), auxPrefix) == expectedAux(1, false, 0));
  CHECK(readRows(origin) == originRows);
  CHECK(readRows(checkpoint) == checkpointRows);
}

TEST_CASE("ERC20 auxiliary snapshot faults preserve the last complete image and allow retry",
          "[regression][erc20-aux-legacy-replay]") {
  Replay live("ERC20AuxFault");
  live.createToken();
  const auto origin = live.save("before-work");
  const auto originRows = readRows(origin);

  const auto generate = live.next(token, calldata("generate(address[])", ABI::Encoder::encodeData(
    std::vector<Address>{first, second})));
  const auto generated = live.apply(*generate);
  const auto publication = live.root + "/published";
  {
    ScopedPublicationFault fault;
    CHECK_THROWS_WITH(live.state().saveSnapshot(publication),
      Catch::Matchers::ContainsSubstring("injected write fault prevented publication"));
  }
  CHECK_FALSE(std::filesystem::exists(publication));
  CHECK(readRows(origin) == originRows);

  live.state().saveSnapshot(publication);
  CHECK(readRows(publication, auxPrefix) == expectedAux(0, true, 0));
  const auto publishedRows = readRows(publication);
  auto corruptRows = publishedRows;
  REQUIRE(corruptRows.erase(joined(auxPrefix, joined(Bytes{'A'}, beWord(0, 8)))) == 1);
  const auto corrupt = live.root + "/mismatched-aux-count";
  writeRows(corrupt, corruptRows);

  Replay retry("ERC20AuxRetry");
  retry.state().loadSnapshot(origin);
  CHECK_THROWS_WITH(retry.state().loadSnapshot(corrupt),
    Catch::Matchers::ContainsSubstring("logical row count mismatch"));
  CHECK_THROWS_WITH(retry.state().loadOldSnapshot(corrupt),
    Catch::Matchers::ContainsSubstring("ERC20 auxiliary snapshot address count mismatch"));
  CHECK(readRows(retry.save("still-at-origin")) == originRows);
  CHECK(retry.apply(*generate) == generated);
  CHECK(readRows(retry.save("retried-block")) == publishedRows);
  retry.state().loadSnapshot(publication);
  const auto next = live.next(token, calldata("addall()"));
  CHECK(retry.apply(*next) == live.apply(*next));
  const auto replayedTip = retry.save("replayed-tip");
  CHECK(readRows(replayedTip, auxPrefix) == expectedAux(0, true, 1));
  CHECK(readRows(replayedTip) == readRows(live.save("tip")));
  CHECK(readRows(origin) == originRows);
  CHECK(readRows(publication) == publishedRows);
}
#endif
