/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// What a node records about calls must not grow far
// beyond the memory the transaction paid for.
//
//   * the call trace keeps the input and output of every call. A contract can
//        pass the same megabyte of memory on again and again for about 100 gas, so
//        one transaction could fill the node's memory. A trace above 16 MiB is now
//        dropped. eth_call and eth_estimateGas do not collect one at all.
//   * the error text of a failed call contained the whole input and the whole
//        reason, and every later failing call copied it. After the last legacy
//        height both are cut and end with their full size. The revert data that a
//        contract or a wallet reads stays complete.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/activation.h"
#include "contract/calltracer.h"
#include "contract/common.h"
#include "contract/contracthost.h"
#include "contract/encodedmessages.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/ecdsa.h"
#include "utils/tx.h"

#if __has_include("contract/errortext.h")
#include "contract/errortext.h"
#define HAS_ERROR_TEXT 1
#else
#define HAS_ERROR_TEXT 0
#endif

#include "evmone/evmone.h"

#include "../sdktestsuite.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace trace_and_errors {

constexpr uint64_t kLegacy = static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
constexpr uint64_t kPrice = 2'500'000'000;
constexpr uint64_t kEpochSeconds = 1'700'000'000;
constexpr size_t kMiB = size_t{1024} * 1024;
constexpr size_t kLimit = 16 * kMiB;

const PrivKey signerKey(Hash(uint256_t(0x5133)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address root(Hex::toBytes("0x00000000000000000000000000000000000006a1"));
const Address child(Hex::toBytes("0x00000000000000000000000000000000000006a2"));
const Address grandchild(Hex::toBytes("0x00000000000000000000000000000000000006a3"));
const Address created(Hex::toBytes("0x00000000000000000000000000000000000006a4"));

// Stands in for the execution of a message.
struct ScriptedHandler {
  std::function<Bytes(EncodedCallMessage&)> onCall;
  std::function<Address(EncodedCreateMessage&)> onCreate;

  Bytes onMessage(EncodedCallMessage msg) { return onCall(msg); }
  Address onMessage(EncodedCreateMessage msg) { return onCreate(msg); }
};
using Tracer = CallTracer<ScriptedHandler>;

struct Outcome {
  Bytes output;
  uint64_t used = 0;
};

Outcome call(Tracer& tracer, const Address& to, const Bytes& input) {
  Gas gas(1'000);
  Outcome out;
  out.output = tracer.onMessage(EncodedCallMessage(sender, to, gas, uint256_t(0), input));
  out.used = 1'000 - static_cast<uint64_t>(gas);
  return out;
}

// Reads the private tracer of a ContractHost. An explicit instantiation may name
// an inaccessible member; the product code is unchanged.
template <class Tag, typename Tag::Member Pointer> struct Grant {
  friend typename Tag::Member reveal(Tag) { return Pointer; }
};
struct TracerTag {
  using Member = CallTracer<MessageDispatcher> ContractHost::*;
  friend Member reveal(TracerTag);
};
template struct Grant<TracerTag, &ContractHost::messageHandler_>;

Bytes deployment(const Bytes& runtime) {
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60, size, 0x60, 0x0a, 0x5f, 0x39, 0x60, size, 0x5f, 0xf3};
  init.insert(init.end(), runtime.begin(), runtime.end());
  return init;
}

// Reverts with its whole calldata.
const Bytes echoRevertRuntime{0x36, 0x5f, 0x5f, 0x37, 0x36, 0x5f, 0xfd};

// Calldata word n: calls an address without code n times with 128 KiB of memory.
Bytes repeatedCallRuntime() {
  Bytes code{0x5f, 0x35, 0x5b, 0x5f, 0x5f, 0x62, 0x02, 0x00, 0x00, 0x5f, 0x5f, 0x73};
  code.insert(code.end(), child.begin(), child.end());
  const Bytes rest{0x5a, 0xf1, 0x50, 0x60, 0x01, 0x90, 0x03, 0x80, 0x60, 0x02, 0x57, 0x00};
  code.insert(code.end(), rest.begin(), rest.end());
  return code;
}

struct Node {
  const std::string path;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : path(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(path)),
      chain(options, path) {
    state().initChain(kLegacy - 3, kEpochSeconds, {{validator, 10}});
    state().setBalance(sender, uint256_t("1000000000000000000000"));
  }

  State& state() { return chain.state(); }
  uint64_t height() { return state().getHeight(); }

  void block(std::vector<Bytes> txs) {
    const uint64_t next = height() + 1;
    txs.emplace_back(32, 0);
    CometBlock body{
      .height = next,
      .timeNanos = kEpochSeconds * 1'000'000'000 + next * 1'000,
      .proposerAddr = Comet::getCometAddressFromPubKey(validator),
      .txs = std::move(txs),
      .hash = Hash(uint256_t(next)).asBytes(),
      .prevHash = Hash(uint256_t(next - 1)).asBytes(),
    };
    Bytes appHash;
    std::vector<CometExecTxResult> results;
    std::vector<CometValidatorUpdate> updates;
    chain.incomingBlock(std::make_unique<CometBlock>(std::move(body)), appHash, results, updates);
    REQUIRE(height() == next);
  }

  // One block with one successful transaction of the sender. Returns its hash.
  Hash run(const std::optional<Address>& to, const Bytes& data) {
    const Bytes raw = TxBlock(to, sender, data, options.getChainID(), state().getNativeNonce(sender), 0, 0, kPrice,
                              3'000'000, signerKey, {}).rlpSerialize();
    block({raw});
    const Hash hash = Utils::sha3(raw);
    const auto row = chain.storage().getTxAdditionalData(hash);
    REQUIRE(row.has_value());
    REQUIRE(row->succeeded);
    return hash;
  }

  json trace(const Hash& hash) {
    return chain.debug_traceTransaction(
      json{{"params", json::array({hash.hex(true).get(), json{{"tracer", "callTracer"}}})}});
  }

  // The error of an eth_call that must fail.
  VMExecutionError failure(const Address& to, const Bytes& data) {
    Gas left(5'000'000);
    try {
      (void)state().ethCall(EncodedCallMessage(sender, to, left, uint256_t(0), data));
    } catch (const VMExecutionError& error) {
      return error;
    }
    FAIL("the call did not fail");
    return VMExecutionError(0, "", Bytes());
  }
};

std::string hexOf(const Bytes& data) { return Hex::fromBytes(data, true).get(); }

// How the calldata looks in an error text after the last legacy height.
std::string cutInput(const Bytes& data) {
  return hexOf(Bytes(data.begin(), data.begin() + 256)) + "... (" + std::to_string(data.size()) + " bytes)";
}

} // namespace trace_and_errors

TEST_CASE("A call trace above 16 MiB is dropped and the calls still work",
          "[regression][call-trace]") {
  using namespace trace_and_errors;
  Tracer tracer(ScriptedHandler{}, IndexingMode::RPC_TRACE);
  const Bytes small{0x01, 0x02};
  const Bytes megabyte(kMiB, 0x5a);

  // The root call runs `step` `count` times; `steps` counts the ones that went well.
  size_t count = 0;
  size_t steps = 0;
  std::function<void(size_t)> step;
  tracer.handler().onCreate = [](EncodedCreateMessage& msg) {
    msg.gas().use(11);
    return created;
  };
  tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
    msg.gas().use(7);
    if (msg.to() == root) {
      for (size_t i = 0; i < count; ++i) step(i);
      return Bytes{0xaa};
    }
    if (msg.to() == child) return Bytes{0xbb};
    return Bytes(msg.input());
  };

  SECTION("by the input of its calls") {
    count = 20;
    step = [&](size_t) {
      const Outcome out = call(tracer, child, megabyte);
      CHECK(out.output == Bytes{0xbb});
      CHECK(out.used == 7);
      ++steps;
    };
  }
  SECTION("by the output of its calls") {
    count = 10;
    step = [&](size_t) {
      const Outcome out = call(tracer, grandchild, megabyte);
      CHECK(static_cast<bool>(out.output == megabyte));
      CHECK(out.used == 7);
      ++steps;
    };
  }
  SECTION("by the text of its errors") {
    count = 20;
    static const std::string text(kMiB, 'e'); // The handler runs after this block has ended.
    tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
      msg.gas().use(7);
      if (msg.to() != root) throw std::runtime_error(text);
      for (size_t i = 0; i < count; ++i) step(i);
      return Bytes{0xaa};
    };
    step = [&](size_t) {
      try {
        (void)call(tracer, child, small);
        FAIL_CHECK("the error was lost");
      } catch (const std::runtime_error& error) {
        CHECK(static_cast<bool>(error.what() == text));
        ++steps;
      }
    };
  }
  SECTION("by the number of its calls") {
    count = kLimit / sizeof(trace::Call) + 1;
    step = [&](size_t) {
      if (call(tracer, child, Bytes{}).output == Bytes{0xbb}) ++steps;
    };
  }
  SECTION("in the middle of nested calls") {
    // root -> child -> 20 x 1 MiB; then the child and the root go on as before.
    count = 2;
    tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
      msg.gas().use(7);
      if (msg.to() == root) {
        for (size_t i = 0; i < count; ++i) step(i);
        return Bytes{0xaa};
      }
      if (msg.to() == child) {
        for (size_t i = 0; i < 20; ++i) CHECK(call(tracer, grandchild, megabyte).output == Bytes{0xcc});
        Gas gas(1'000);
        const Bytes code{0x00};
        CHECK(tracer.onMessage(EncodedCreateMessage(sender, gas, uint256_t(0), code)) == created);
        CHECK(static_cast<uint64_t>(gas) == 989);
        return Bytes{0xbb};
      }
      return Bytes{0xcc};
    };
    step = [&](size_t) {
      CHECK(call(tracer, child, small).output == Bytes{0xbb});
      ++steps;
    };
  }

  const Outcome large = call(tracer, root, small);
  CHECK(large.output == Bytes{0xaa});
  CHECK(large.used == 7);
  CHECK(steps == count);
  CHECK_FALSE(tracer.hasCallTrace());

  // The next transaction has a complete trace of its own.
  count = 2;
  step = [&](size_t i) { (void)call(tracer, i == 0 ? child : grandchild, small); };
  tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
    msg.gas().use(9);
    if (msg.to() == root) for (size_t i = 0; i < count; ++i) step(i);
    return Bytes{0xdd};
  };
  CHECK(call(tracer, root, small).output == Bytes{0xdd});
  REQUIRE(tracer.hasCallTrace());
  const trace::Call& next = tracer.getCallTrace();
  CHECK(next.to == root);
  CHECK(next.input == small);
  CHECK(next.output == Bytes{0xdd});
  CHECK(next.gasUsed == 9);
  REQUIRE(next.calls.size() == 2);
  CHECK(next.calls[0].to == child);
  CHECK(next.calls[1].to == grandchild);
  CHECK(next.calls[1].input == small);
  CHECK(next.calls[1].output == Bytes{0xdd});
  CHECK(next.calls[1].calls.empty());
}

TEST_CASE("A call trace below 16 MiB is complete",
          "[regression][call-trace]") {
  using namespace trace_and_errors;
  Tracer tracer(ScriptedHandler{}, IndexingMode::RPC_TRACE);
  const Bytes megabyte(kMiB, 0x5a);
  tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
    msg.gas().use(7);
    if (msg.to() == root) for (size_t i = 0; i < 15; ++i) (void)call(tracer, child, megabyte);
    return Bytes{0xaa};
  };
  (void)call(tracer, root, Bytes{});
  REQUIRE(tracer.hasCallTrace());
  const trace::Call& trace = tracer.getCallTrace();
  REQUIRE(trace.calls.size() == 15);
  for (const auto& nested : trace.calls) {
    CHECK(static_cast<bool>(nested.input == megabyte));
    CHECK(nested.output == Bytes{0xaa});
    CHECK(nested.gasUsed == 7);
  }
}

TEST_CASE("A transaction with too large a trace succeeds and has no trace",
          "[regression][call-trace]") {
  using namespace trace_and_errors;
  Node node("traceTransaction");
  const Address target = generateContractAddress(uint64_t(0), sender);
  (void)node.run(std::nullopt, deployment(repeatedCallRuntime()));
  REQUIRE(node.state().getContractCode(target) == repeatedCallRuntime());

  // 150 x 128 KiB is more than 16 MiB. It costs about 100,000 gas.
  const Hash large = node.run(target, Hash(uint256_t(150)).asBytes());
  const bool stored = node.chain.storage().getCallTrace(large).has_value();
  CHECK_FALSE(stored);
  if (!stored) CHECK(node.trace(large).is_null());

  // A normal transaction of the same contract keeps its trace.
  const Hash normal = node.run(target, Hash(uint256_t(4)).asBytes());
  const json trace = node.trace(normal);
  REQUIRE(trace.is_object());
  REQUIRE(trace.at("calls").size() == 4);
  CHECK(trace.at("calls").at(3).at("input").get<std::string>().size() == 2 + 2 * 128 * 1024);
}

TEST_CASE("eth_call does not collect a trace that nobody can read",
          "[regression][call-trace]") {
  using namespace trace_and_errors;
  Node node("traceSimulation");
  REQUIRE(node.chain.storage().getIndexingMode() == IndexingMode::RPC_TRACE);
  std::unique_ptr<evmc_vm, void (*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  // eth_call and eth_estimateGas run a host in Simulation mode, a block does not.
  for (const auto mode : {ContractHost::ExecutionMode::Simulation, ContractHost::ExecutionMode::IncludedTransaction}) {
    const bool simulation = mode == ContractHost::ExecutionMode::Simulation;
    CAPTURE(simulation);
    ExecutionContext::Storage slots;
    ExecutionContext::StorageOccupancy occupancy;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts code;
    for (const auto& who : {sender, child}) {
      accounts.emplace(who, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    }
    auto context = ExecutionContext::Builder{}
      .storage(slots).storageOccupancy(occupancy).accounts(accounts).contracts(contracts).evmContracts(code)
      .blockGasLimit(30'000'000).blockNumber(kLegacy + 1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash(uint256_t(0x51)))
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), node.chain.storage(), Hash{}, context, mode);
    Gas gas(1'000'000);
    const Bytes input(1'000, 0x01);
    EncodedCallMessage message(sender, child, gas, uint256_t(0), input);
    if (simulation) CHECK(host.simulate(message).empty());
    else CHECK(host.execute(message).empty());
    CHECK((host.*reveal(TracerTag{})).hasCallTrace() == !simulation);
  }
}

TEST_CASE("Long parts of an error text are cut only after the last legacy height",
          "[regression][error-text]") {
#if HAS_ERROR_TEXT
  using namespace trace_and_errors;
  constexpr int64_t last = ContractActivation::lastLegacyHeight;
  const Bytes fits(256, 0xab);
  const Bytes tooLong(257, 0xab);
  const std::string plain = hexOf(fits).substr(2);
  for (const int64_t height : {last, last + 1}) {
    CHECK(ErrorText::input(Bytes{}, true, height) == "0x");
    CHECK(ErrorText::input(fits, true, height) == "0x" + plain);
    CHECK(ErrorText::input(fits, false, height) == plain);
    CHECK(ErrorText::reason("", height).empty());
    CHECK(ErrorText::reason(std::string(1024, 'r'), height) == std::string(1024, 'r'));
  }
  CHECK(ErrorText::input(tooLong, true, last) == "0x" + plain + "ab");
  CHECK(ErrorText::input(tooLong, true, last + 1) == "0x" + plain + "... (257 bytes)");
  CHECK(ErrorText::input(tooLong, false, last + 1) == plain + "... (257 bytes)");
  CHECK(ErrorText::reason(std::string(1025, 'r'), last) == std::string(1025, 'r'));
  CHECK(ErrorText::reason(std::string(1025, 'r'), last + 1) == std::string(1024, 'r') + "... (1025 bytes)");
#else
  FAIL("the error text of a failed call has no size limit");
#endif
}

TEST_CASE("A failed call has a short error text and its complete revert data",
          "[regression][error-text]") {
  using namespace trace_and_errors;
  Node node("errorText");
  const Address echo = generateContractAddress(uint64_t(0), sender);
  const Address token = generateContractAddress(uint64_t(1), sender);
  (void)node.run(std::nullopt, deployment(echoRevertRuntime));
  const auto selector = Utils::sha3(StrConv::stringToBytes("createNewERC20Contract(string,string,uint8,uint256)"));
  Bytes creation(selector.begin(), selector.begin() + 4);
  Utils::appendBytes(creation, ABI::Encoder::encodeData(std::string("Token"), std::string("TOK"), uint8_t(18),
                                                        uint256_t(1'000)));
  (void)node.run(ProtocolContractAddresses.at("ContractManager"), creation);

  const std::string longText(3'000, 'r');
  const Bytes longRevert = ABI::Encoder::encodeError(longText);
  const Bytes shortRevert = ABI::Encoder::encodeError("too low");
  REQUIRE(shortRevert.size() < 256);
  const Bytes unknownFunction(2'000, 0xee); // no such function in the token

  for (const bool active : {false, true}) {
    CAPTURE(active);
    while (node.height() < kLegacy + (active ? 1 : 0)) node.block({});
    REQUIRE(node.height() == kLegacy + (active ? 1 : 0));

    // An EVM contract that reverts with a long reason.
    const VMExecutionError evm = node.failure(echo, longRevert);
    const std::string evmText(evm.message());
    CHECK(static_cast<bool>(evm.data() == longRevert));
    const std::string reason = active ? longText.substr(0, 1024) + "... (3000 bytes)" : longText;
    CHECK(evmText.starts_with("EVM Contract execution failed with \"" + reason + "\" "));
    CHECK(evmText.ends_with(" and input: " + (active ? cutInput(longRevert) : hexOf(longRevert))));
    if (active) CHECK(evmText.size() < 2'500);

    // A native contract that is called with a long unknown input.
    const VMExecutionError native = node.failure(token, unknownFunction);
    const std::string nativeText(native.message());
    CHECK(nativeText.starts_with("C++ Contract execution failed with reason \""));
    CHECK(nativeText.ends_with(" and input: " + (active ? cutInput(unknownFunction) : hexOf(unknownFunction))));
    const size_t begin = nativeText.find('"') + 1;
    const std::string nativeReason = nativeText.substr(begin, nativeText.find('"', begin) - begin);
    CHECK_FALSE(nativeReason.empty());
    CHECK(static_cast<bool>(native.data() == ABI::Encoder::encodeError(nativeReason)));

    // A short text is the same at every height.
    const VMExecutionError brief = node.failure(echo, shortRevert);
    const std::string briefText(brief.message());
    CHECK(brief.data() == shortRevert);
    CHECK(briefText.starts_with("EVM Contract execution failed with \"too low\" "));
    CHECK(briefText.ends_with(" and input: " + hexOf(shortRevert)));
  }
}
