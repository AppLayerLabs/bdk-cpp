// SPDX-License-Identifier: MIT
//
// ERC721 rows in snapshots. The snapshot loader demanded 8-byte
// ERC721 token ids and balances, but the writer stores the shortest form
// (token 5 is one byte, token 0 is empty). Every snapshot with a minted
// ERC721Test token was refused and the node silently used an older one.
//
//   [snapshot-roundtrip]           signed blocks, snapshot, load in a new node,
//                                  save again: the same rows and the same views,
//                                  and the restored node executes the next block
//                                  like the original
//   [snapshot-rows]                the row rule itself: every shortest form is
//                                  accepted, everything else is rejected

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contractmanager.h"
#include "contract/templates/erc721test.h"
#include "contract/templates/pebble.h"
#include "core/blockchain.h"
#include "utils/db.h"
#include "utils/ecdsa.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifndef BUILD_TESTNET

namespace snapshot_persistence {

// Test-only access to the private row check of the loader.
struct RowCheck {
  using Function = void (*)(const std::string&, const Address&, const DB&);
  friend Function rowCheck(RowCheck);
};
template <RowCheck::Function Check> struct RowCheckAccess {
  friend RowCheck::Function rowCheck(RowCheck) { return Check; }
};
template struct RowCheckAccess<&ContractManager::validatePersistedNestedRows>;

const PrivKey signingKey(Hash(uint256_t(0x5042)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signingKey));
const Address nft = generateContractAddress(uint64_t(0), sender);
const Address pebble = generateContractAddress(uint64_t(1), sender);
const Address holder(Bytes(20, 0x44));
const Address approved(Bytes(20, 0x55));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

using Rows = std::map<Bytes, Bytes>;

Rows rowsAt(const std::string& path, const Bytes& prefix = Bytes()) {
  DB db(path, DB::OpenMode::ReadOnly);
  Rows out;
  for (const auto& row : db.getBatch(prefix)) out.emplace(row.key, row.value);
  return out;
}

Bytes prefixOf(const Address& contract, const std::string& relation = "") {
  Bytes prefix = DBPrefix::contracts;
  Utils::appendBytes(prefix, contract);
  Utils::appendBytes(prefix, StrConv::stringToBytes(relation));
  return prefix;
}

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {}

  State& state() { return chain.state(); }

  std::unique_ptr<FinalizedBlock> block(const std::vector<std::pair<Address, Bytes>>& calls) {
    const uint64_t height = state().getHeight() + 1;
    uint64_t nonce = state().getNativeNonce(sender);
    std::vector<std::shared_ptr<TxBlock>> txs;
    for (const auto& [to, data] : calls) {
      const TxBlock tx(to, sender, data, options.getChainID(), nonce++, 0, 0, 2'500'000'000, 5'000'000, signingKey, {});
      txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    }
    return std::make_unique<FinalizedBlock>(
      Address(Comet::getCometAddressFromPubKey(validator)),
      Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height)), Hash{});
  }

  void apply(const FinalizedBlock& block) {
    std::vector<bool> succeeded;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(block, succeeded, gas, updates);
    REQUIRE(succeeded == std::vector<bool>(block.getTxs().size(), true));
  }

  std::string snapshot(const std::string& name) {
    const auto path = root + "/" + name;
    state().saveSnapshot(path);
    return path;
  }

  Bytes view(const Address& to, const Bytes& input) {
    Gas gas(10'000'000);
    EncodedStaticCallMessage message(sender, to, gas, input);
    return state().ethCall(message);
  }
};

std::optional<std::string> loadError(Node& node, const std::string& path) {
  try {
    node.state().loadSnapshot(path);
    return std::nullopt;
  } catch (const std::exception& error) {
    return std::string(error.what());
  }
}

std::optional<std::string> rowError(const std::string& type, const std::string& relation, const Bytes& key,
                                    const Bytes& value) {
  static uint64_t sequence = 0;
  const std::string path = SDKTestSuite::createTestDumpPath("snapshotRows" + std::to_string(++sequence));
  DB db(path);
  DBBatch batch;
  batch.push_back(key, value, prefixOf(nft, relation));
  REQUIRE(db.putBatch(batch));
  try {
    rowCheck(RowCheck{})(type, nft, db);
    return std::nullopt;
  } catch (const DynamicException& error) {
    return std::string(error.what());
  }
}

} // namespace snapshot_persistence

TEST_CASE("A snapshot with minted ERC721Test and Pebble tokens loads and saves again byte for byte",
          "[regression][snapshot][snapshot-roundtrip]") {
  using namespace snapshot_persistence;
  const Address manager = ProtocolContractAddresses.at("ContractManager");
  Node original("snapshotOriginal");
  original.state().initChain(8, 1'700'000'000ULL, {{validator, 10}});
  original.state().setBalance(sender, uint256_t("1000000000000000000000"));
  original.apply(*original.block({
    {manager, call("createNewERC721TestContract(string,string,uint64)", std::string("Token"), std::string("TOK"), uint64_t(100))},
    {manager, call("createNewPebbleContract(uint256)", uint256_t(1000))}
  }));
  std::vector<std::pair<Address, Bytes>> calls{
    {pebble, call("changeAuthorizer(address)", sender)},
    {pebble, call("addMinter(address)", sender)},
    {pebble, call("mintNFT(address,uint64)", sender, uint64_t(3))},
    {pebble, call("approve(address,uint256)", approved, uint256_t(0))},
  };
  for (int i = 0; i < 6; ++i) calls.emplace_back(nft, call("mint(address)", i == 4 ? holder : sender));
  calls.emplace_back(nft, call("approve(address,uint256)", approved, uint256_t(0)));
  calls.emplace_back(nft, call("approve(address,uint256)", approved, uint256_t(5)));
  calls.emplace_back(nft, call("setApprovalForAll(address,bool)", approved, true));
  calls.emplace_back(nft, call("burn(uint256)", uint256_t(1)));
  // Five transactions of 5,000,000 gas fit into one block.
  for (size_t from = 0; from < calls.size(); from += 5) {
    const auto last = calls.begin() + static_cast<std::ptrdiff_t>(std::min(from + 5, calls.size()));
    original.apply(*original.block({calls.begin() + static_cast<std::ptrdiff_t>(from), last}));
  }
  const auto saved = original.snapshot("saved");

  // The stored form is the one the writer has always used.
  const auto owners = rowsAt(saved, prefixOf(nft, "owners_"));
  REQUIRE(owners.contains(Bytes()));
  CHECK(owners.at(Bytes()) == sender.asBytes());
  CHECK(owners.at(Bytes{5}) == sender.asBytes());
  CHECK(rowsAt(saved, prefixOf(nft, "balances_")).at(sender.asBytes()) == Bytes{4});
  CHECK(rowsAt(saved, prefixOf(nft, "tokenApprovals_")).at(Bytes()) == approved.asBytes());
  CHECK(rowsAt(saved, prefixOf(pebble, "owners_")).at(Bytes()) == sender.asBytes());

  Node restored("snapshotRestored");
  const auto error = loadError(restored, saved);
  INFO("load error: " << error.value_or(std::string()));
  REQUIRE_FALSE(error.has_value());
  CHECK(restored.state().getHeight() == original.state().getHeight());
  CHECK(static_cast<bool>(rowsAt(restored.snapshot("again")) == rowsAt(saved)));
  for (const auto& [to, input] : std::vector<std::pair<Address, Bytes>>{
         {nft, call("ownerOf(uint256)", uint256_t(0))}, {nft, call("ownerOf(uint256)", uint256_t(4))},
         {nft, call("balanceOf(address)", sender)}, {nft, call("balanceOf(address)", holder)},
         {nft, call("getApproved(uint256)", uint256_t(0))}, {nft, call("getApproved(uint256)", uint256_t(5))},
         {nft, call("isApprovedForAll(address,address)", sender, approved)}, {nft, call("totalSupply()")},
         {pebble, call("ownerOf(uint256)", uint256_t(0))}, {pebble, call("getApproved(uint256)", uint256_t(0))},
         {pebble, call("balanceOf(address)", sender)}}) {
    CHECK(restored.view(to, input) == original.view(to, input));
  }

  // Both nodes execute the next block to the same state.
  const auto next = original.block({
    {nft, call("transferFrom(address,address,uint256)", sender, holder, uint256_t(0))},
    {nft, call("mint(address)", holder)},
    {pebble, call("transferFrom(address,address,uint256)", sender, holder, uint256_t(2))},
    {pebble, call("mintNFT(address,uint64)", holder, uint64_t(2))}
  });
  original.apply(*next);
  restored.apply(*next);
  CHECK(static_cast<bool>(rowsAt(restored.snapshot("next")) == rowsAt(original.snapshot("next"))));
}

TEST_CASE("The loader accepts the shortest form of ERC721 numbers and nothing else",
          "[regression][snapshot][snapshot-rows]") {
  using namespace snapshot_persistence;
  const std::string type = GENERATE(std::string("ERC721"), std::string("ERC721Test"),
                                    std::string("ERC721URIStorage"), std::string("Pebble"));
  CAPTURE(type);
  const Bytes account(20, 0x44);
  const std::vector<Bytes> numbers{
    {}, {1}, {0xff}, {1, 0}, {0xff, 0xff}, {1, 0, 0}, {1, 0, 0, 0, 0, 0, 0, 0}, Bytes(8, 0xff)};
  const std::vector<Bytes> malformed{
    {0}, {0, 5}, {0, 0, 0, 0, 0, 0, 0, 5}, Bytes(8, 0), {1, 0, 0, 0, 0, 0, 0, 0, 0}, Bytes(32, 0xff)};
  for (const auto& number : numbers) {
    CAPTURE(Hex::fromBytes(number).get());
    CHECK(number == Utils::uintToBytes(Utils::fromBigEndian<uint64_t>(number)));
    CHECK_FALSE(rowError(type, "owners_", number, account).has_value());
    CHECK_FALSE(rowError(type, "balances_", account, number).has_value());
    CHECK_FALSE(rowError(type, "tokenApprovals_", number, account).has_value());
  }
  const auto refused = [&](const std::string& relation, const Bytes& key, const Bytes& value) {
    CAPTURE(relation, Hex::fromBytes(key).get(), Hex::fromBytes(value).get());
    CHECK(rowError(type, relation, key, value) ==
          "Read corrupt snapshot; malformed ERC721 " + relation + " row");
  };
  for (const auto& number : malformed) {
    refused("owners_", number, account);
    refused("balances_", account, number);
    refused("tokenApprovals_", number, account);
  }
  for (const std::size_t width : {std::size_t(0), std::size_t(19), std::size_t(21)}) {
    refused("owners_", Bytes{5}, Bytes(width, 0x44));
    refused("balances_", Bytes(width, 0x44), Bytes{5});
    refused("tokenApprovals_", Bytes{5}, Bytes(width, 0x44));
  }
  CHECK_FALSE(rowError(type, "operatorAddressApprovals_", Bytes(40, 1), Bytes{1}).has_value());
  refused("operatorAddressApprovals_", Bytes(39, 1), Bytes{1});
  refused("operatorAddressApprovals_", Bytes(40, 1), Bytes{});
}

#endif // BUILD_TESTNET
