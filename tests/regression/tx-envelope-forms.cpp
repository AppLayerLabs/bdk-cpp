// Supported type-2 access-list forms and unsupported
// envelopes for the selected execution profile.
//
// Every signed form is encoded and signed here with an independent RLP encoder
// (EIP-1559 / EIP-2930 field order) and only then handed to the product. The gas
// oracle is computed from the protocol constants:
//   type-2 intrinsic = 21000 + 4/zero calldata byte + 16/nonzero byte
//                      + 2400/access-list address + 1900/storage key
//                      + 2/initcode word (top-level CREATE)
//   emitter runtime  = PUSH0 CALLDATALOAD PUSH0 PUSH0 LOG1 STOP
//                    = 2 + 3 + 2 + 2 + (375 + 375) + 0 = 759
//   CREATE           = 100000 BDK creation charge + 0 deposit for empty runtime
// Used gas: heights <= 10 keep the documented flat 21000 base (coarse
// profile); height >= 11 takes the full intrinsic once (standard gas
// rules). From height 11 the sender pays the declared limit and gasUsed reports
// it; the used gas is the separate executionGasUsed. Price is the fixed 2.5 gwei gross price.
//
// Only type-2 envelopes are supported; every other envelope is rejected
// before mutation at eth_sendRawTransaction, CheckTx, ProcessProposal,
// FinalizeBlock and the finalized-block retrieval decoders.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "libs/base64.hpp"
#include "net/http/jsonrpc/call.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace Envelope {

constexpr uint64_t price = 2'500'000'000ULL;
constexpr uint64_t epochSeconds = 1'700'000'000;
constexpr uint64_t emitterExecution = 759;

const PrivKey signerKey(Hash(uint256_t(9)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Address emitter = generateContractAddress(uint64_t(0), sender);
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Bytes runtime{0x5f, 0x35, 0x5f, 0x5f, 0xa1, 0x00};

// ---- Independent RLP / EIP-1559 encoder ----
Bytes rlpHeader(size_t length, uint8_t offset) {
  if (length <= 55) return Bytes{static_cast<uint8_t>(offset + length)};
  Bytes width;
  for (size_t rest = length; rest > 0; rest >>= 8) width.insert(width.begin(), static_cast<uint8_t>(rest & 0xff));
  Bytes out{static_cast<uint8_t>(offset + 55 + width.size())};
  out.insert(out.end(), width.begin(), width.end());
  return out;
}
Bytes rlpString(const Bytes& value) {
  if (value.size() == 1 && value[0] < 0x80) return value;
  Bytes out = rlpHeader(value.size(), 0x80);
  out.insert(out.end(), value.begin(), value.end());
  return out;
}
Bytes rlpList(const std::vector<Bytes>& items) {
  Bytes payload;
  for (const auto& item : items) payload.insert(payload.end(), item.begin(), item.end());
  Bytes out = rlpHeader(payload.size(), 0xc0);
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}
Bytes minimal(uint64_t value) {
  Bytes out;
  for (; value > 0; value >>= 8) out.insert(out.begin(), static_cast<uint8_t>(value & 0xff));
  return out;
}
Bytes stripped(const Bytes& value) {
  size_t start = 0;
  while (start < value.size() && value[start] == 0) ++start;
  return Bytes(value.begin() + static_cast<std::ptrdiff_t>(start), value.end());
}
Bytes addressBytes(const Address& address) { return Bytes(address.data(), address.data() + address.size()); }

struct Entry {
  Address address;
  std::vector<Bytes> keys;
};

Bytes rlpAccessList(const std::vector<Entry>& list) {
  std::vector<Bytes> entries;
  for (const auto& entry : list) {
    std::vector<Bytes> keys;
    for (const auto& key : entry.keys) keys.push_back(rlpString(key));
    entries.push_back(rlpList({rlpString(addressBytes(entry.address)), rlpList(keys)}));
  }
  return rlpList(entries);
}

struct Form {
  std::string label;
  std::optional<Address> to;
  Bytes data;
  std::vector<Entry> accessList;
};

std::vector<Bytes> unsignedFields(uint64_t chainId, uint64_t nonce, uint64_t gas, const Form& form) {
  return {
    rlpString(minimal(chainId)), rlpString(minimal(nonce)), rlpString(Bytes{}), rlpString(minimal(price)),
    rlpString(minimal(gas)), rlpString(form.to ? addressBytes(*form.to) : Bytes{}), rlpString(Bytes{}),
    rlpString(form.data), rlpAccessList(form.accessList)};
}

Bytes typed(const Bytes& list) {
  Bytes out{0x02};
  out.insert(out.end(), list.begin(), list.end());
  return out;
}

struct Signed {
  Bytes raw;
  Signature signature;
};

Signed signForm(uint64_t chainId, uint64_t nonce, uint64_t gas, const Form& form) {
  auto fields = unsignedFields(chainId, nonce, gas, form);
  const Signature signature = Secp256k1::sign(Utils::sha3(typed(rlpList(fields))), signerKey);
  const auto r = signature.view(0, 32);
  const auto s = signature.view(32, 32);
  fields.push_back(rlpString(minimal(signature[64])));
  fields.push_back(rlpString(stripped(Bytes(r.begin(), r.end()))));
  fields.push_back(rlpString(stripped(Bytes(s.begin(), s.end()))));
  return {typed(rlpList(fields)), signature};
}

// Same signature over a different access list: the authorization must not transfer.
Bytes tamperedAccessList(uint64_t chainId, uint64_t nonce, uint64_t gas, Form form, const Signature& signature) {
  if (form.accessList.empty()) form.accessList.push_back(Entry{emitter, {}});
  else if (form.accessList.front().keys.empty()) form.accessList.front().keys.push_back(Bytes(32, 0x5a));
  else form.accessList.front().keys.front()[31] ^= 0x01;
  auto fields = unsignedFields(chainId, nonce, gas, form);
  const auto r = signature.view(0, 32);
  const auto s = signature.view(32, 32);
  fields.push_back(rlpString(minimal(signature[64])));
  fields.push_back(rlpString(stripped(Bytes(r.begin(), r.end()))));
  fields.push_back(rlpString(stripped(Bytes(s.begin(), s.end()))));
  return typed(rlpList(fields));
}

uint64_t intrinsicOf(const Form& form) {
  uint64_t gas = 21'000;
  for (const auto byte : form.data) gas += (byte == 0) ? 4 : 16;
  if (!form.to) gas += 2 * ((uint64_t(form.data.size()) + 31) / 32);
  for (const auto& entry : form.accessList) gas += 2'400 + 1'900 * uint64_t(entry.keys.size());
  return gas;
}

uint64_t executedGas(const Form& form, uint64_t height) {
  const uint64_t base = height >= 11 ? intrinsicOf(form) : 21'000;
  return form.to ? base + emitterExecution : base + 100'000;
}

std::string hexOf(const Bytes& bytes) {
  static const char* digits = "0123456789abcdef";
  std::string out = "0x";
  for (const auto byte : bytes) { out += digits[byte >> 4]; out += digits[byte & 0x0f]; }
  return out;
}
std::string quantity(uint64_t value) {
  if (value == 0) return "0x0";
  static const char* digits = "0123456789abcdef";
  std::string out;
  for (; value > 0; value >>= 4) out.insert(out.begin(), digits[value & 0x0f]);
  return "0x" + out;
}

json expectedAccessListJson(const std::vector<Entry>& list) {
  json out = json::array();
  for (const auto& entry : list) {
    json keys = json::array();
    for (const auto& key : entry.keys) keys.push_back(hexOf(key));
    out.push_back(json{{"address", hexOf(addressBytes(entry.address))}, {"storageKeys", keys}});
  }
  return out;
}

Bytes topicWord(uint8_t id) {
  Bytes word(32, 0x00);
  word[31] = id;
  return word;
}

const Address alpha(Hex::toBytes("0xa1000000000000000000000000000000000000a1"));
const Address beta(Hex::toBytes("0xb2000000000000000000000000000000000000b2"));

std::vector<Form> forms() {
  const Bytes k1(32, 0x11);
  Bytes k2(32, 0x00);
  k2[31] = 0x22;
  return {
    Form{"empty list", emitter, topicWord(1), {}},
    Form{"one address no keys", emitter, topicWord(2), {Entry{alpha, {}}}},
    Form{"one address two keys", emitter, topicWord(3), {Entry{alpha, {k1, k2}}}},
    Form{"two addresses", emitter, topicWord(4), {Entry{alpha, {k1}}, Entry{beta, {}}}},
    Form{"duplicate address and key", emitter, topicWord(5), {Entry{alpha, {k1, k1}}, Entry{alpha, {k1}}}},
    Form{"target is a listed address", emitter, topicWord(6), {Entry{emitter, {topicWord(0)}}}},
    Form{"create with list", std::nullopt, Bytes{0x00}, {Entry{beta, {k2}}}},
  };
}

CometBlock blockAt(uint64_t height, std::vector<Bytes> transactions) {
  transactions.emplace_back(32, 0);
  return CometBlock{
    .height = height,
    .timeNanos = epochSeconds * 1'000'000'000 + height * 1'000,
    .proposerAddr = Comet::getCometAddressFromPubKey(validator),
    .txs = std::move(transactions),
    .hash = Hash(uint256_t(height)).asBytes(),
    .prevHash = Hash(uint256_t(height - 1)).asBytes(),
  };
}

void finalize(Blockchain& chain, const CometBlock& block, std::vector<CometExecTxResult>& results) {
  Bytes appHash;
  std::vector<CometValidatorUpdate> updates;
  chain.incomingBlock(std::make_unique<CometBlock>(block), appHash, results, updates);
}

json byHash(const Hash& hash) { return json{{"params", json::array({hash.hex(true).get()})}}; }
json logsAt(uint64_t height) {
  return json{{"method", "eth_getLogs"},
              {"params", json::array({json{{"fromBlock", quantity(height)}, {"toBlock", quantity(height)}}})}};
}
json rawRequest(const Bytes& raw) {
  return json{{"jsonrpc", "2.0"}, {"id", 56}, {"method", "eth_sendRawTransaction"},
              {"params", json::array({hexOf(raw)})}};
}

std::map<Bytes, Bytes> rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> result;
  for (const auto& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
  return result;
}

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;
  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {}
  State& state() { return chain.state(); }
  uint64_t chainId() const { return options.getChainID(); }
  std::string snapshot(const std::string& label) {
    const auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }
};

// A CometBFT block RPC payload carrying `raw` plus the trailing randomness item.
json rpcBlockWith(uint64_t height, const Bytes& raw) {
  const Bytes randomness(32, 0);
  json rpcBlock;
  rpcBlock["result"]["block_id"]["hash"] = std::string(64, 'a');
  rpcBlock["result"]["block"]["header"]["height"] = std::to_string(height);
  rpcBlock["result"]["block"]["header"]["time"] = std::string("2025-01-15T16:46:34.326703208Z");
  rpcBlock["result"]["block"]["header"]["proposer_address"] = std::string(40, 'b');
  rpcBlock["result"]["block"]["header"]["last_block_id"]["hash"] = std::string();
  rpcBlock["result"]["block"]["data"]["txs"] = json::array({
    base64::encode_into<std::string>(raw.begin(), raw.end()),
    base64::encode_into<std::string>(randomness.begin(), randomness.end())});
  return rpcBlock;
}

json rpcError(Blockchain& chain, const Bytes& raw) {
  const json response = jsonrpc::call(rawRequest(raw), chain);
  REQUIRE_FALSE(response.contains("result"));
  REQUIRE(response.contains("error"));
  return response.at("error");
}

} // namespace Envelope

TEST_CASE("Every signed type-2 access-list form authorizes, executes, indexes and replays at heights 10 and 11",
          "[regression][envelope-forms]") {
  using namespace Envelope;
  Node node("envelopeForms");
  node.state().initChain(8, epochSeconds, {{validator, 10}});
  node.state().setBalance(sender, uint256_t("1000000000000000000000"));

  // Height 9: deploy the LOG1 emitter with an independently signed CREATE.
  Bytes init{0x60, uint8_t(runtime.size()), 0x60, 0x0a, 0x5f, 0x39, 0x60, uint8_t(runtime.size()), 0x5f, 0xf3};
  init.insert(init.end(), runtime.begin(), runtime.end());
  {
    std::vector<CometExecTxResult> results;
    const Form deploy{"deploy", std::nullopt, init, {}};
    REQUIRE_NOTHROW(finalize(node.chain, blockAt(9, {signForm(node.chainId(), 0, 1'000'000, deploy).raw}), results));
    REQUIRE(results.size() == 2);
    REQUIRE(results[0].code == 0);
    REQUIRE(node.state().getContractCode(emitter) == runtime);
  }
  const auto base = node.snapshot("base-9");
  const auto all = forms();
  std::vector<CometBlock> bodies;
  std::map<Hash, json> receipts;
  std::map<Hash, json> transactions;
  std::map<uint64_t, json> logs;

  for (const uint64_t height : {uint64_t(10), uint64_t(11)}) {
    INFO("height " << height);
    const uint64_t firstNonce = node.state().getNativeNonce(sender);
    const auto balanceBefore = node.state().getNativeBalance(sender);
    std::vector<Bytes> raws;
    std::vector<uint64_t> limits;
    for (size_t i = 0; i < all.size(); ++i) {
      const Form& form = all[i];
      INFO("form " << form.label);
      const uint64_t nonce = firstNonce + i;
      const uint64_t limit = intrinsicOf(form) + 200'000;
      const Signed signedForm = signForm(node.chainId(), nonce, limit, form);
      // Independent authorization: the product recovers exactly this signer,
      // hash, access list and bytes from the independently encoded envelope.
      const TxBlock parsed(signedForm.raw, node.chainId());
      CHECK(parsed.getFrom() == sender);
      CHECK(parsed.hash() == Utils::sha3(signedForm.raw));
      CHECK(parsed.rlpSerialize() == signedForm.raw);
      REQUIRE(parsed.getAccessList().size() == form.accessList.size());
      for (size_t e = 0; e < form.accessList.size(); ++e) {
        CHECK(parsed.getAccessList()[e].address == form.accessList[e].address);
        CHECK(parsed.getAccessList()[e].storageKeys == form.accessList[e].keys);
      }
      // The signature does not authorize a different access list.
      const Bytes tampered = tamperedAccessList(node.chainId(), nonce, limit, form, signedForm.signature);
      bool sameSigner = false;
      try {
        sameSigner = TxBlock(tampered, node.chainId()).getFrom() == sender;
      } catch (const std::exception&) {
        sameSigner = false;
      }
      CHECK_FALSE(sameSigner);
      int64_t wanted = 0;
      bool admitted = true;
      node.chain.checkTx(tampered, false, wanted, admitted);
      CHECK_FALSE(admitted);

      // Ingestion: eth_sendRawTransaction admits (offline relay error), CheckTx admits.
      const json relay = rpcError(node.chain, signedForm.raw);
      CHECK(relay.at("message").get<std::string>() == "Error relaying transaction via CometBFT");
      admitted = false;
      node.chain.checkTx(signedForm.raw, false, wanted, admitted);
      CHECK(admitted);
      CHECK(wanted == static_cast<int64_t>(limit));
      const json pending = node.chain.eth_getTransactionByHash(byHash(parsed.hash()));
      CHECK(pending.at("blockNumber").is_null());
      CHECK(pending.at("accessList") == expectedAccessListJson(form.accessList));
      raws.push_back(signedForm.raw);
      limits.push_back(limit);
    }

    const auto body = blockAt(height, raws);
    bool accepted = false;
    node.chain.validateBlockProposal(body, accepted);
    REQUIRE(accepted);
    std::vector<CometExecTxResult> results;
    REQUIRE_NOTHROW(finalize(node.chain, body, results));
    REQUIRE(results.size() == all.size() + 1);
    bodies.push_back(body);

    uint256_t fees = 0;
    uint64_t cumulative = 0;
    uint64_t logIndex = 0;
    for (size_t i = 0; i < all.size(); ++i) {
      const Form& form = all[i];
      INFO("form " << form.label);
      const uint64_t expected = height >= 11 ? limits[i] : executedGas(form, height);
      const Hash hash = Utils::sha3(raws[i]);
      CHECK(results[i].code == 0);
      CHECK(results[i].gasWanted == static_cast<int64_t>(limits[i]));
      CHECK(results[i].gasUsed == static_cast<int64_t>(expected));
      fees += uint256_t(expected) * price;
      cumulative += expected;

      const json tx = node.chain.eth_getTransactionByHash(byHash(hash));
      CHECK(tx.at("blockNumber") == quantity(height));
      CHECK(tx.at("blockHash") == Hash(uint256_t(height)).hex(true).get());
      CHECK(tx.at("transactionIndex") == quantity(i));
      CHECK(tx.at("hash") == hash.hex(true).get());
      CHECK(tx.at("from") == sender.hex(true).get());
      CHECK(tx.at("type") == "0x2");
      CHECK(tx.at("accessList") == expectedAccessListJson(form.accessList));
      const json byIndex = node.chain.eth_getTransactionByBlockNumberAndIndex(
        json{{"params", json::array({quantity(height), quantity(i)})}});
      CHECK(byIndex == tx);

      const json receipt = node.chain.eth_getTransactionReceipt(byHash(hash));
      CHECK(receipt.at("status") == "0x1");
      CHECK(receipt.at("gasUsed") == quantity(expected));
      CHECK(receipt.contains("executionGasUsed") == (height >= 11));
      if (height >= 11) CHECK(receipt.value("executionGasUsed", "") == quantity(executedGas(form, height)));
      CHECK(receipt.at("cumulativeGasUsed") == quantity(cumulative));
      CHECK(receipt.at("transactionIndex") == quantity(i));
      CHECK(receipt.at("blockNumber") == quantity(height));
      CHECK(receipt.at("effectiveGasPrice") == quantity(price));
      if (form.to) {
        REQUIRE(receipt.at("logs").size() == 1);
        const json& log = receipt.at("logs").at(0);
        CHECK(log.at("logIndex") == quantity(logIndex));
        CHECK(log.at("transactionIndex") == quantity(i));
        CHECK(log.at("transactionHash") == hash.hex(true).get());
        CHECK(log.at("blockNumber") == quantity(height));
        CHECK(log.at("address") == Address::checksum(emitter).get());
        REQUIRE(log.at("topics").size() == 1);
        CHECK(log.at("topics").at(0) == hexOf(form.data));
        ++logIndex;
      } else {
        CHECK(receipt.at("logs").empty());
        CHECK(receipt.at("contractAddress") ==
              generateContractAddress(firstNonce + i, sender).hex(true).get());
      }
      receipts[hash] = receipt;
      transactions[hash] = tx;
    }
    CHECK(node.state().getNativeBalance(sender) == balanceBefore - fees);
    CHECK(node.state().getNativeNonce(sender) == firstNonce + all.size());
    const json blockLogs = node.chain.eth_getLogs(logsAt(height));
    REQUIRE(blockLogs.size() == logIndex);
    for (size_t l = 0; l < blockLogs.size(); ++l) CHECK(blockLogs.at(l).at("logIndex") == quantity(l));
    logs[height] = blockLogs;
  }
  const auto after = node.snapshot("after-11");

  // Persisted replay: a node restored from the height-9 snapshot replays both
  // bodies through FinalizeBlock and serves identical receipts, transactions,
  // logs and state rows.
  Node replay("envelopeFormsReplay");
  replay.state().loadSnapshot(base, false);
  REQUIRE(replay.state().getHeight() == 9);
  for (const auto& body : bodies) {
    std::vector<CometExecTxResult> results;
    REQUIRE_NOTHROW(finalize(replay.chain, body, results));
  }
  for (const auto& [hash, receipt] : receipts) {
    CHECK(replay.chain.eth_getTransactionReceipt(byHash(hash)) == receipt);
    CHECK(replay.chain.eth_getTransactionByHash(byHash(hash)) == transactions.at(hash));
  }
  for (const auto& [height, blockLogs] : logs) CHECK(replay.chain.eth_getLogs(logsAt(height)) == blockLogs);
  const auto replayRows = rows(replay.snapshot("after-11"));
  CHECK(static_cast<bool>(replayRows == rows(after)));
}

TEST_CASE("Unsupported envelopes are rejected at RPC, CheckTx, ProcessProposal, FinalizeBlock and retrieval",
          "[regression][envelope-unsupported]") {
  using namespace Envelope;
  for (const uint64_t height : {uint64_t(10), uint64_t(11)}) {
    INFO("height " << height);
    Node node("envelopeUnsupported" + std::to_string(height));
    node.state().initChain(height - 1, epochSeconds, {{validator, 10}});
    node.state().setBalance(sender, uint256_t("1000000000000000000000"));
    const Form form{"transfer", alpha, Bytes{}, {Entry{beta, {Bytes(32, 0x33)}}}};
    const Signed valid = signForm(node.chainId(), 0, 50'000, form);

    std::vector<std::pair<std::string, Bytes>> unsupported;
    for (const uint8_t type : {uint8_t(0x00), uint8_t(0x01), uint8_t(0x03), uint8_t(0x04), uint8_t(0x05), uint8_t(0x7f)}) {
      Bytes tagged = valid.raw;
      tagged[0] = type;
      unsupported.emplace_back("type " + std::to_string(type), tagged);
    }
    // Legacy RLP list (no type byte) and a type-2 payload wrapped as a legacy list.
    unsupported.emplace_back("legacy list", Bytes(valid.raw.begin() + 1, valid.raw.end()));
    unsupported.emplace_back("empty", Bytes{});

    // Non-vacuity controls: the same RPC payload and Comet body shape decode the
    // valid type-2 envelope, so each rejection below is the envelope itself.
    REQUIRE_NOTHROW(FinalizedBlock::fromRPC(rpcBlockWith(height, valid.raw), node.chainId()));
    CHECK(FinalizedBlock::fromRPC(rpcBlockWith(height, valid.raw), node.chainId()).getTxs().size() == 1);
    REQUIRE_NOTHROW(FinalizedBlock::fromCometBlock(blockAt(height, {valid.raw}), node.chainId()));

    const auto balance = node.state().getNativeBalance(sender);
    for (const auto& [label, raw] : unsupported) {
      INFO(label);
      // eth_sendRawTransaction: an RPC error, no relay, no mempool or state effect.
      const json error = rpcError(node.chain, raw);
      CHECK(error.at("message").get<std::string>() != "Error relaying transaction via CometBFT");
      CHECK(node.chain.getUnconfirmedTx(Utils::sha3(raw)) == nullptr);
      // CheckTx.
      int64_t wanted = 0;
      bool admitted = true;
      REQUIRE_NOTHROW(node.chain.checkTx(raw, false, wanted, admitted));
      CHECK_FALSE(admitted);
      // ProcessProposal and FinalizeBlock of a decided body that contains it.
      const auto body = blockAt(height, {raw});
      bool accepted = true;
      REQUIRE_NOTHROW(node.chain.validateBlockProposal(body, accepted));
      CHECK_FALSE(accepted);
      std::vector<CometExecTxResult> results;
      CHECK_THROWS(finalize(node.chain, body, results));
      CHECK(results.empty());
      CHECK_THROWS(FinalizedBlock::fromCometBlock(body, node.chainId()));
      // Retrieval decoders: a finalized-block RPC payload carrying it is refused,
      // and the hash is unknown to transaction and receipt lookups.
      CHECK_THROWS(FinalizedBlock::fromRPC(rpcBlockWith(height, raw), node.chainId()));
      CHECK(node.chain.eth_getTransactionByHash(byHash(Utils::sha3(raw))).is_null());
      CHECK(node.chain.eth_getTransactionReceipt(byHash(Utils::sha3(raw))).is_null());
      CHECK(node.state().getHeight() == height - 1);
      CHECK(node.state().getNativeNonce(sender) == 0);
      CHECK(node.state().getNativeBalance(sender) == balance);
    }

    // Control: the valid type-2 envelope is admitted and included at this height.
    std::vector<CometExecTxResult> results;
    REQUIRE_NOTHROW(finalize(node.chain, blockAt(height, {valid.raw}), results));
    REQUIRE(results.size() == 2);
    CHECK(results[0].code == 0);
    CHECK(results[0].gasUsed == static_cast<int64_t>(height >= 11 ? 50'000 : 21'000));
  }
}
