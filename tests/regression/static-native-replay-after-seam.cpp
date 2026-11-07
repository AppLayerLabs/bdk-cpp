/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "core/blockchain.h"
#include "core/state.h"
#include "utils/db.h"
#include "utils/hex.h"
#include "utils/uintconv.h"
#include "utils/utils.h"

#include "../integration/contract/staticcapabilityprobe.h"
#include "../sdktestsuite.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

Bytes selectorBytes(const char* function) {
  const auto selector = UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<>(function).value);
  return Bytes(selector.begin(), selector.end());
}

// The 12-byte init program copies a short runtime into the deployed account.
Bytes initCode(const Bytes& runtime) {
  REQUIRE(runtime.size() <= 255);
  Bytes init{0x60, uint8_t(runtime.size()), 0x60, 0x0c, 0x60, 0x00,
             0x39, 0x60, uint8_t(runtime.size()), 0x60, 0x00, 0xf3};
  init.insert(init.end(), runtime.begin(), runtime.end());
  return init;
}

// CALL with value 0 and a 4-byte selector. Leaves the call status on the stack.
Bytes callSelector(const Address& target, const char* function) {
  const Bytes selector = selectorBytes(function);
  Bytes code{0x63};
  code.insert(code.end(), selector.begin(), selector.end());
  code.insert(code.end(), {0x60, 0xe0, 0x1b, 0x5f, 0x52,
                           0x5f, 0x5f, 0x60, 0x04, 0x5f, 0x5f, 0x73});
  code.insert(code.end(), target.begin(), target.end());
  code.insert(code.end(), {0x5a, 0xf1});
  return code;
}

// STATICCALL with a 4-byte selector. The EVM STATICCALL opcode leaves 1 on
// success and 0 on failure, so callers must treat 1 as accepted.
Bytes staticSelector(const Address& target, const char* function) {
  const Bytes selector = selectorBytes(function);
  Bytes code{0x63};
  code.insert(code.end(), selector.begin(), selector.end());
  code.insert(code.end(), {0x60, 0xe0, 0x1b, 0x5f, 0x52,
                           0x5f, 0x5f, 0x60, 0x04, 0x5f, 0x73});
  code.insert(code.end(), target.begin(), target.end());
  code.insert(code.end(), {0x5a, 0xfa});
  return code;
}

// Runtime that CALLs the mutable target's enroll() (its transient host pointer
// unwinds on return), then STATICCALLs exactly one public capability entry point
// on the same target. The STATICCALL result is consumed by a real JUMPI:
//   * rejected attempt -> STATICCALL yields 0 -> ISZERO yields 1 -> JUMPI to
//     the REVERT block, so the outer transaction is included but fails and BDK
//     rolls the earlier mutable write back;
//   * accepted attempt -> STATICCALL yields 1 -> ISZERO yields 0 -> JUMPI is
//     not taken -> STOP, so the outer transaction would succeed.
// The REVERT block is reachable code, not a dead fallthrough.
Bytes attackBridge(const Address& target, const char* attack) {
  Bytes code;
  const auto append = [&code](const Bytes& part) {
    code.insert(code.end(), part.begin(), part.end());
  };
  append(callSelector(target, "enroll"));
  code.push_back(0x50); // POP the CALL status.
  append(staticSelector(target, attack));
  code.push_back(0x15); // ISZERO: 1 when the capability attempt was rejected.
  const std::size_t pushAt = code.size();
  code.push_back(0x61); // PUSH2 <reject label>
  code.push_back(0x00);
  code.push_back(0x00);
  code.push_back(0x57); // JUMPI
  code.push_back(0x00); // STOP on an unexpected acceptance.
  const std::size_t label = code.size();
  code.push_back(0x5b); // JUMPDEST
  code.push_back(0x60);
  code.push_back(0x00);
  code.push_back(0x60);
  code.push_back(0x00);
  code.push_back(0xfd); // REVERT
  code[pushAt + 1] = static_cast<uint8_t>((label >> 8) & 0xff);
  code[pushAt + 2] = static_cast<uint8_t>(label & 0xff);
  return code;
}

// Runtime that STATICCALLs enrolled() on a second native contract with a
// 32-byte return buffer, loads the returned word and uses a real JUMPI to STOP
// only when the read both succeeded and returned exactly 1; otherwise it
// REVERTs. This exercises the positive cross-owner read through the EVM bridge.
Bytes positiveReadBridge(const Address& target) {
  Bytes code;
  const Bytes selector = selectorBytes("enrolled");
  code.push_back(0x63);
  code.insert(code.end(), selector.begin(), selector.end());
  code.insert(code.end(), {0x60, 0xe0, 0x1b, 0x5f, 0x52});
  // STATICCALL retSize=32, retOffset=0, argsSize=4, argsOffset=0.
  code.insert(code.end(), {0x60, 0x20, 0x5f, 0x60, 0x04, 0x5f, 0x73});
  code.insert(code.end(), target.begin(), target.end());
  code.insert(code.end(), {0x5a, 0xfa});
  code.push_back(0x15); // ISZERO: 1 when the read failed.
  const std::size_t failPush = code.size();
  code.insert(code.end(), {0x61, 0x00, 0x00, 0x57}); // PUSH2 <fail>; JUMPI
  code.insert(code.end(), {0x5f, 0x51, 0x60, 0x01, 0x14}); // MLOAD(0) == 1
  const std::size_t okPush = code.size();
  code.insert(code.end(), {0x61, 0x00, 0x00, 0x57}); // PUSH2 <ok>; JUMPI
  const std::size_t failLabel = code.size();
  code.push_back(0x5b); // JUMPDEST
  code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0xfd}); // REVERT
  const std::size_t okLabel = code.size();
  code.push_back(0x5b); // JUMPDEST
  code.push_back(0x00); // STOP
  code[failPush + 1] = static_cast<uint8_t>((failLabel >> 8) & 0xff);
  code[failPush + 2] = static_cast<uint8_t>(failLabel & 0xff);
  code[okPush + 1] = static_cast<uint8_t>((okLabel >> 8) & 0xff);
  code[okPush + 2] = static_cast<uint8_t>(okLabel & 0xff);
  return code;
}

bool samePrefix(const DB& expected, const DB& actual, const Bytes& prefix) {
  const auto lhs = expected.getBatch(prefix);
  const auto rhs = actual.getBatch(prefix);
  if (lhs.size() != rhs.size()) return false;
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    if (lhs[i].key != rhs[i].key || lhs[i].value != rhs[i].value) return false;
  }
  return true;
}

struct ReplayWitnessChain : Blockchain {
  Hash watchedTx;
  std::atomic<unsigned> replayed{0};

  ReplayWitnessChain(const Options& options, const Hash& tx)
    : Blockchain(options, ""), watchedTx(tx) {}

  void incomingBlock(std::unique_ptr<CometBlock> block, Bytes& appHash,
                     std::vector<CometExecTxResult>& txResults,
                     std::vector<CometValidatorUpdate>& validators) override {
    bool sawTx = false;
    for (const auto& rawTx : block->txs) {
      if (Utils::sha3(rawTx) == watchedTx) sawTx = true;
    }
    Blockchain::incomingBlock(std::move(block), appHash, txResults, validators);
    if (sawTx) replayed.fetch_add(1, std::memory_order_release);
  }
};

} // namespace

// Regression oracle for static native calls and their replay.
//
// The test-target-only fixture seam deploys StaticCapabilityProbe into a live
// State. This test drives three separately named signed type-2 outer
// transactions, one per public capability entry point (commit, revert,
// enableRegister). Each transaction CALLs the native target's enroll() (which
// releases the transient host pointer on return) and then reaches the same
// native target through a real EVM STATICCALL bridge that consumes the
// STATICCALL result with a JUMPI: a rejected attempt REVERTs the outer
// transaction (whole-body rollback), an accepted attempt would STOP and
// succeed. A fourth signed transaction uses a value-checked STATICCALL bridge
// to perform a positive cross-owner read of a second native contract's
// enrolled() view.
//
// The test then replays retained finalized blocks from a pre-attack State
// snapshot and repeats through the bounded Comet restart/replay scaffold. On
// the old behavior State::loadSnapshot reconstructs contracts only from the
// fixed PersistedContractTypes tuple, so it throws
// "Read corrupt snapshot; unknown contract: StaticCapabilityProbe" and the
// replay section fails behaviorally. After the fix the installed fixture
// registry reconstructs the probe and the replay, receipt, index and decoded
// DB-prefix comparisons pass.
TEST_CASE("Signed EVM static bridge rejects native capability attacks and replays after the seam",
          "[static-native-replay-after-seam]") {
  const std::string root =
    SDKTestSuite::createTestDumpPath("staticNativeReplayAfterSeam");

  std::unique_ptr<Options> options;
  Address probe1;
  Address probe2;
  Address commitBridge;
  Address revertBridge;
  Address enableBridge;
  Address readBridge;
  uint64_t beforeHeight = 0;
  uint64_t attackHeight = 0;
  uint64_t afterHeight = 0;
  uint64_t attackGasUsed = 0;
  uint64_t attackBlockIndex = 0;
  Hash attackHash;
  std::string beforePath;
  std::string expectedPath;

  struct AttackInfo {
    Hash hash;
    uint64_t height;
    uint64_t index;
    uint64_t gas;
  };
  std::vector<AttackInfo> attacks;

  {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(root);
    probe1 = sdk.deployContract<StaticCapabilityProbe>();
    probe2 = sdk.deployContract<StaticCapabilityProbe>();
    REQUIRE(probe1 != Address());
    REQUIRE(probe2 != Address());
    REQUIRE(probe1 != probe2);

    // Ordinary mutable sibling: a distinct successful signed transaction.
    sdk.callFunction(probe2, &StaticCapabilityProbe::enroll);
    REQUIRE(sdk.callViewFunction<uint256_t>(probe2, &StaticCapabilityProbe::enrolled) == 1);
    REQUIRE(sdk.callViewFunction<uint256_t>(probe1, &StaticCapabilityProbe::enrolled) == 0);

    commitBridge = sdk.deployBytecode(initCode(attackBridge(probe1, "attackCommit")));
    revertBridge = sdk.deployBytecode(initCode(attackBridge(probe1, "attackRevert")));
    enableBridge = sdk.deployBytecode(initCode(attackBridge(probe1, "attackEnableRegister")));
    readBridge = sdk.deployBytecode(initCode(positiveReadBridge(probe2)));
    REQUIRE(commitBridge != Address());
    REQUIRE(revertBridge != Address());
    REQUIRE(enableBridge != Address());
    REQUIRE(readBridge != Address());
    REQUIRE(sdk.callViewFunction<uint256_t>(probe1, &StaticCapabilityProbe::registrationFlags) == 0);

    options = std::make_unique<Options>(sdk.getOptions());
    beforePath = SDKTestSuite::createTestDumpPath("staticNativeReplayBefore");
    sdk.getState().saveSnapshot(beforePath);
    {
      const DB before(beforePath);
      beforeHeight = UintConv::bytesToUint64(
        before.get(std::string("height_"), DBPrefix::snapshotMetadata));
      REQUIRE_FALSE(before.get(Bytes(probe1.begin(), probe1.end()),
                               DBPrefix::nativeAccounts).empty());
      REQUIRE_FALSE(before.get(Bytes(probe2.begin(), probe2.end()),
                               DBPrefix::nativeAccounts).empty());
    }

    // The bounded Comet restart scaffold reloads only pre-attack snapshots.
    sdk.saveSnapshot();
    const auto savedRoot = std::filesystem::path(options->getRootPath()) / "snapshots";
    REQUIRE(std::filesystem::is_directory(savedRoot));
    uint64_t snapshotHeight = 0;
    for (const auto& entry : std::filesystem::directory_iterator(savedRoot)) {
      if (entry.is_directory()) snapshotHeight = std::stoull(entry.path().filename().string());
    }
    REQUIRE(snapshotHeight > 0);
    REQUIRE(snapshotHeight <= beforeHeight + 1000);

    const auto& owner = sdk.getChainOwnerAccount();
    const uint64_t nonceBefore = sdk.getNativeNonce(owner.address);
    auto sendSigned = [&](const Address& to) {
      const uint64_t nonce = sdk.getNativeNonce(owner.address);
      TxBlock tx(to, owner.address, Bytes{}, sdk.getOptions().getChainID(),
                 nonce, 0, 1'000'000'000, 1'000'000'000, 6'000'000, owner.privKey);
      const Hash hash = tx.hash();
      sdk.advanceChain({tx});
      return std::pair<Hash, uint64_t>(hash, nonce);
    };
    auto expectRejected = [&](const std::pair<Hash, uint64_t>& sent, uint64_t nonceAfter) {
      const auto receipt = sdk.getStorage().getTxAdditionalData(sent.first);
      REQUIRE(receipt.has_value());
      CHECK_FALSE(receipt->succeeded);
      CHECK(receipt->hash == sent.first);
      CHECK(receipt->gasUsed > 0);
      CHECK(sdk.getNativeNonce(owner.address) == nonceAfter);
      CHECK(sdk.getEvents(sent.first).empty());
    };

    // Three separately named signed outer calls, one per capability entry point.
    const auto commitTx = sendSigned(commitBridge);
    expectRejected(commitTx, nonceBefore + 1);
    const auto revertTx = sendSigned(revertBridge);
    expectRejected(revertTx, nonceBefore + 2);
    const auto enableTx = sendSigned(enableBridge);
    expectRejected(enableTx, nonceBefore + 3);

    // Immediate pre-effect rejection and whole-body rollback: the CALL
    // enroll() write inside each failed attack transaction is gone.
    CHECK(sdk.callViewFunction<uint256_t>(probe1, &StaticCapabilityProbe::enrolled) == 0);
    CHECK(sdk.callViewFunction<uint256_t>(probe1, &StaticCapabilityProbe::disabled) == 0);
    CHECK(sdk.callViewFunction<uint256_t>(probe1, &StaticCapabilityProbe::registrationFlags) == 0);
    CHECK(sdk.callViewFunction<uint256_t>(probe2, &StaticCapabilityProbe::enrolled) == 1);

    for (const auto& sent : {commitTx, revertTx, enableTx}) {
      const auto info = sdk.getTx(sent.first);
      REQUIRE(info.txBlockPtr != nullptr);
      const auto receipt = sdk.getStorage().getTxAdditionalData(sent.first);
      REQUIRE(receipt.has_value());
      attacks.push_back({sent.first, info.blockHeight, info.blockIndex, receipt->gasUsed});
    }
    attackHash = attacks[0].hash;
    attackHeight = attacks[0].height;
    attackBlockIndex = attacks[0].index;
    attackGasUsed = attacks[0].gas;
    REQUIRE(attackHeight > beforeHeight);

    // SafeUint256 copy_ nonresidue: the next mutation starts from the committed
    // value, so a leaked pending copy would make this 2 instead of 1.
    sdk.callFunction(probe1, &StaticCapabilityProbe::enroll);
    CHECK(sdk.callViewFunction<uint256_t>(probe1, &StaticCapabilityProbe::enrolled) == 1);
    CHECK(sdk.getNativeNonce(owner.address) == nonceBefore + 4);

    // Positive cross-owner read through the EVM STATICCALL bridge: the bridge
    // loads the returned word and only succeeds when it is exactly 1.
    const auto readTx = sendSigned(readBridge);
    const auto readReceipt = sdk.getStorage().getTxAdditionalData(readTx.first);
    REQUIRE(readReceipt.has_value());
    CHECK(readReceipt->succeeded);
    CHECK(readReceipt->hash == readTx.first);
    CHECK(readReceipt->gasUsed > 0);
    CHECK(sdk.getNativeNonce(owner.address) == nonceBefore + 5);

    expectedPath = SDKTestSuite::createTestDumpPath("staticNativeReplayExpected");
    sdk.getState().saveSnapshot(expectedPath);
    {
      const DB expected(expectedPath);
      afterHeight = UintConv::bytesToUint64(
        expected.get(std::string("height_"), DBPrefix::snapshotMetadata));
    }
    REQUIRE(afterHeight >= attackHeight);

    // The attack blocks were not present in the pre-attack snapshot set.
    for (const auto& entry : std::filesystem::directory_iterator(savedRoot)) {
      if (!entry.is_directory()) continue;
      CHECK(std::stoull(entry.path().filename().string()) < attackHeight);
    }

    std::vector<std::shared_ptr<const FinalizedBlock>> blocks;
    for (uint64_t height = beforeHeight + 1; height <= afterHeight; ++height) {
      auto block = sdk.getBlock(height);
      REQUIRE(block != nullptr);
      blocks.push_back(std::move(block));
    }

    // Direct replay of retained finalized blocks from the pre-attack snapshot.
    // The old behavior throws here for the unknown fixture contract.
    const std::string replayRoot = SDKTestSuite::createTestDumpPath("staticNativeReplayChain");
    const Options replayOptions = SDKTestSuite::getOptionsForTest(replayRoot);
    Blockchain replay(replayOptions, replayRoot);
    replay.state().loadSnapshot(beforePath);
    for (const auto& block : blocks) {
      std::vector<bool> succeeded;
      std::vector<uint64_t> gasUsed;
      std::vector<CometValidatorUpdate> validators;
      replay.state().processBlock(*block, succeeded, gasUsed, validators);
      for (const auto& attack : attacks) {
        if (block->getNHeight() != attack.height) continue;
        REQUIRE(attack.index < succeeded.size());
        CHECK_FALSE(succeeded[attack.index]);
        REQUIRE(attack.index < gasUsed.size());
        CHECK(gasUsed[attack.index] == attack.gas);
      }
    }

    const auto replayReceipt = replay.storage().getTxAdditionalData(attackHash);
    REQUIRE(replayReceipt.has_value());
    CHECK_FALSE(replayReceipt->succeeded);
    CHECK(replayReceipt->gasUsed == attackGasUsed);
    CHECK(replay.storage().events().getEvents(
            {.fromBlock = attackHeight, .toBlock = attackHeight},
            replayOptions.getEventLogCap()).empty());

    const std::string replayPath = SDKTestSuite::createTestDumpPath("staticNativeReplaySnapshot");
    replay.state().saveSnapshot(replayPath);
    const DB expected(expectedPath);
    const DB replayed(replayPath);
    for (const Bytes& prefix : {DBPrefix::nativeAccounts, DBPrefix::contracts,
                                DBPrefix::contractManager, DBPrefix::vmStorage,
                                DBPrefix::evmContracts, DBPrefix::validatorSets,
                                DBPrefix::snapshotMetadata}) {
      CAPTURE(Hex::fromBytes(prefix).get());
      CHECK(samePrefix(expected, replayed, prefix));
    }
  }

  // Bounded Comet restart/replay from the pre-attack snapshot.
  ReplayWitnessChain comet(*options, attackHash);
  comet.start();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while ((comet.replayed.load(std::memory_order_acquire) == 0 ||
          comet.state().getHeight() < afterHeight) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  REQUIRE(comet.replayed.load(std::memory_order_acquire) == 1);
  REQUIRE(comet.state().getHeight() >= afterHeight);

  const auto cometReceipt = comet.storage().getTxAdditionalData(attackHash);
  REQUIRE(cometReceipt.has_value());
  CHECK_FALSE(cometReceipt->succeeded);
  CHECK(cometReceipt->gasUsed == attackGasUsed);
  CHECK(comet.storage().events().getEvents(
          {.fromBlock = attackHeight, .toBlock = attackHeight},
          options->getEventLogCap()).empty());

  const std::string cometPath = SDKTestSuite::createTestDumpPath("staticNativeReplayComet");
  comet.state().saveSnapshot(cometPath);
  const DB expected(expectedPath);
  const DB actual(cometPath);
  for (const Bytes& prefix : {DBPrefix::nativeAccounts, DBPrefix::contracts,
                              DBPrefix::contractManager, DBPrefix::vmStorage,
                              DBPrefix::evmContracts}) {
    CAPTURE(Hex::fromBytes(prefix).get());
    CHECK(samePrefix(expected, actual, prefix));
  }
  comet.stop();
}
