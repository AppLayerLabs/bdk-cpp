/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracles for native payouts: every native payout made
// by a contract (DEXV2Router02 native legs, NativeWrapper::withdraw and
// SystemContract::unstake) must be measured, and the checked effects must never
// be committed when the delivery to the recipient fails.
//
// The fixtures below deploy a small EVM account that acts as an intermediary
// caller / recipient:
//   - non-empty calldata: forwards the call and its value to the target encoded
//     in the first 20 bytes of calldata (so the same deployed account can call
//     the ERC20 approve() and then the router, with msg.sender being the EVM
//     account itself), returns the callee returndata on success and bubbles the
//     callee revert on failure.
//   - empty calldata (how a native payout reaches an EVM account): either
//     forwards its whole balance to a sink (value-swallowing receiver) or
//     reverts (rejecting receiver).
//
// A value-swallowing receiver keeps the delivery *successful* while the
// recipient's measured balance does not increase. That is exactly the case a
// payout which is not measured cannot notice, so these oracles fail on the
// unmeasured baseline for a behavioural reason (the pair/token/native movement
// or the burn/stake debit commits) and pass once the payout is measured and the
// whole frame is rolled back.
//
// Every section also runs a positive control with a plain EOA recipient that
// must be IncludedSucceeded, which proves the calldata/fixture is valid and
// guards against a vacuous "nothing happened" pass.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/common.h"
#include "contract/contractmanager.h"
#include "contract/templates/dexv2/dexv2factory.h"
#include "contract/templates/dexv2/dexv2pair.h"
#include "contract/templates/dexv2/dexv2router02.h"
#include "contract/templates/nativewrapper.h"
#include "contract/templates/standards/erc20.h"
#include "contract/templates/systemcontract.h"

#include "utils/db.h"
#include "utils/options.h"

#include "core/state.h"

#include "../sdktestsuite.hpp"

#include <chrono>
#include <string>
#include <tuple>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Minimal EVM bytecode assembler with forward-label patching.
// ---------------------------------------------------------------------------
struct HpAsm {
  Bytes code;

  void op(uint8_t byte) { code.push_back(byte); }

  void push1(uint8_t value) {
    code.push_back(0x60);
    code.push_back(value);
  }

  void push20(const Address& address) {
    code.push_back(0x73);
    code.insert(code.end(), address.begin(), address.end());
  }

  /// PUSH13 2^96, used to extract a 20-byte address from the first calldata
  /// word (target << 96 | first 12 calldata bytes) with DIV.
  void push13TwoPow96() {
    code.push_back(0x6c);
    code.push_back(0x01);
    for (int i = 0; i < 12; ++i) code.push_back(0x00);
  }

  size_t pos() const { return code.size(); }

  void patchPush1(size_t operandPos, size_t label) {
    code[operandPos] = static_cast<uint8_t>(label);
  }
};

/// Deploy-code prefix: CODECOPY the runtime that follows the 12-byte prologue
/// and RETURN it. Runtime length must fit in a single PUSH1.
Bytes hpDeploy(const Bytes& runtime) {
  const uint8_t n = static_cast<uint8_t>(runtime.size());
  Bytes out{0x60, n, 0x60, 0x0c, 0x60, 0x00, 0x39, 0x60, n, 0x60, 0x00, 0xf3};
  out.insert(out.end(), runtime.begin(), runtime.end());
  return out;
}

enum class HpMode { Swallow, Reject };

/// See the file header. Empty calldata -> swallow to `sink` or revert.
Bytes hpRelayRuntime(const Address& sink, HpMode mode) {
  HpAsm a;
  a.op(0x36);                 // CALLDATASIZE
  a.push1(0);                 // nonEmpty label (patched below)
  const size_t nonEmptyOperand = a.pos() - 1;
  a.op(0x57);                 // JUMPI
  if (mode == HpMode::Swallow) {
    a.push1(0);               // retLength
    a.push1(0);               // retOffset
    a.push1(0);               // argsLength
    a.push1(0);               // argsOffset
    a.op(0x47);               // SELFBALANCE (value, includes the delivery)
    a.push20(sink);
    a.op(0x5a); a.op(0xf1);   // GAS, CALL
    a.op(0x50);               // POP
    a.op(0x00);               // STOP
  } else {
    a.push1(0); a.push1(0);
    a.op(0xfd);               // REVERT(0,0)
  }
  const size_t nonEmpty = a.pos();
  a.patchPush1(nonEmptyOperand, nonEmpty);

  a.op(0x5b);                 // JUMPDEST
  a.op(0x36);                 // CALLDATASIZE
  a.push1(0); a.push1(0);
  a.op(0x37);                 // CALLDATACOPY(0, 0, CALLDATASIZE)
  a.push1(0);                 // retLength
  a.push1(0);                 // retOffset
  a.push1(0x14); a.op(0x36); a.op(0x03); // argsLength = CALLDATASIZE - 20
  a.push1(0x14);              // argsOffset = 20 (skip the target)
  a.op(0x34);                 // CALLVALUE (forward the value)
  a.push13TwoPow96();
  a.push1(0); a.op(0x35); a.op(0x04);    // CALLDATALOAD(0) / 2^96 = target
  a.op(0x5a); a.op(0xf1);     // GAS, CALL
  a.op(0x15);                 // ISZERO
  a.push1(0);                 // revert label (patched below)
  const size_t revertOperand = a.pos() - 1;
  a.op(0x57);                 // JUMPI
  a.op(0x3d); a.push1(0); a.push1(0); a.op(0x3e); // RETURNDATACOPY(0,0,size)
  a.op(0x3d); a.push1(0); a.op(0xf3);             // RETURN(0,size)
  const size_t revertLabel = a.pos();
  a.patchPush1(revertOperand, revertLabel);
  a.op(0x5b);                 // JUMPDEST
  a.op(0x3d); a.push1(0); a.push1(0); a.op(0x3e); // RETURNDATACOPY(0,0,size)
  a.op(0x3d); a.push1(0); a.op(0xfd);             // REVERT(0,size)
  return a.code;
}

/// See the file header. Empty calldata (a native payout) -> reenter `system`
/// once with `nestedCall` and ignore the nested result, then forward the whole
/// remaining balance (the outer payout included) to `sink` and report success.
/// A caller using this fixture tries to settle the nested call *and* keep the
/// outer value, which is exactly the multi-caller reentrancy/value attack.
Bytes hpReenteringSwallowRuntime(
  const Address& system, const Bytes& nestedCall, const Address& sink
) {
  HpAsm a;
  a.op(0x36);                 // CALLDATASIZE
  a.push1(0);                 // nonEmpty label (patched below)
  const size_t nonEmptyOperand = a.pos() - 1;
  a.op(0x57);                 // JUMPI

  // CODECOPY(destOffset=0, offset=dataOffset, length=nestedLen)
  a.push1(static_cast<uint8_t>(nestedCall.size()));
  a.push1(0);                 // dataOffset (patched below)
  const size_t copyOffsetOperand = a.pos() - 1;
  a.push1(0);                 // destOffset
  a.op(0x39);                 // CODECOPY

  // CALL(gas, system, 0, 0, nestedLen, 0, 0)
  a.push1(0);                 // retLength
  a.push1(0);                 // retOffset
  a.push1(static_cast<uint8_t>(nestedCall.size())); // argsLength
  a.push1(0);                 // argsOffset
  a.push1(0);                 // value
  a.push20(system);
  a.op(0x5a); a.op(0xf1);     // GAS, CALL
  a.op(0x50);                 // POP (a rejected nested call is caught here)

  // Forward the whole balance (outer payout included) to the sink.
  a.push1(0);                 // retLength
  a.push1(0);                 // retOffset
  a.push1(0);                 // argsLength
  a.push1(0);                 // argsOffset
  a.op(0x47);                 // SELFBALANCE (value)
  a.push20(sink);
  a.op(0x5a); a.op(0xf1);     // GAS, CALL
  a.op(0x50);                 // POP
  a.op(0x00);                 // STOP

  const size_t nonEmpty = a.pos();
  a.patchPush1(nonEmptyOperand, nonEmpty);

  a.op(0x5b);                 // JUMPDEST
  a.op(0x36);                 // CALLDATASIZE
  a.push1(0); a.push1(0);
  a.op(0x37);                 // CALLDATACOPY(0, 0, CALLDATASIZE)
  a.push1(0);                 // retLength
  a.push1(0);                 // retOffset
  a.push1(0x14); a.op(0x36); a.op(0x03); // argsLength = CALLDATASIZE - 20
  a.push1(0x14);              // argsOffset = 20 (skip the target)
  a.op(0x34);                 // CALLVALUE (forward the value)
  a.push13TwoPow96();
  a.push1(0); a.op(0x35); a.op(0x04);    // CALLDATALOAD(0) / 2^96 = target
  a.op(0x5a); a.op(0xf1);     // GAS, CALL
  a.op(0x15);                 // ISZERO
  a.push1(0);                 // revert label (patched below)
  const size_t revertOperand = a.pos() - 1;
  a.op(0x57);                 // JUMPI
  a.op(0x3d); a.push1(0); a.push1(0); a.op(0x3e); // RETURNDATACOPY(0,0,size)
  a.op(0x3d); a.push1(0); a.op(0xf3);             // RETURN(0,size)
  const size_t revertLabel = a.pos();
  a.patchPush1(revertOperand, revertLabel);
  a.op(0x5b);                 // JUMPDEST
  a.op(0x3d); a.push1(0); a.push1(0); a.op(0x3e); // RETURNDATACOPY(0,0,size)
  a.op(0x3d); a.push1(0); a.op(0xfd);             // REVERT(0,size)

  const size_t dataOffset = a.pos();
  a.patchPush1(copyOffsetOperand, dataOffset);
  a.code.insert(a.code.end(), nestedCall.begin(), nestedCall.end());
  return a.code;
}

uint256_t hpDeadline() {
  const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  return uint256_t(static_cast<uint64_t>(now)) + uint256_t(60000000);
}

/// 4-byte selector of a no-argument function.
Bytes hpSelector(const std::string& name) {
  const uint32_t selector = ABI::FunctorEncoder::encode<>(name).value;
  Bytes data;
  data.push_back(static_cast<uint8_t>((selector >> 24) & 0xff));
  data.push_back(static_cast<uint8_t>((selector >> 16) & 0xff));
  data.push_back(static_cast<uint8_t>((selector >> 8) & 0xff));
  data.push_back(static_cast<uint8_t>(selector & 0xff));
  return data;
}

template <typename... Args>
Bytes hpCalldata(const std::string& name, const Args&... args) {
  const uint32_t selector = ABI::FunctorEncoder::encode<Args...>(name).value;
  Bytes data;
  data.push_back(static_cast<uint8_t>((selector >> 24) & 0xff));
  data.push_back(static_cast<uint8_t>((selector >> 16) & 0xff));
  data.push_back(static_cast<uint8_t>((selector >> 8) & 0xff));
  data.push_back(static_cast<uint8_t>(selector & 0xff));
  const Bytes encoded = ABI::Encoder::encodeData<Args...>(args...);
  data.insert(data.end(), encoded.begin(), encoded.end());
  return data;
}

/// Calldata for the relay: 20-byte target followed by the real calldata.
Bytes hpRelayInput(const Address& target, const Bytes& callData) {
  Bytes input(target.begin(), target.end());
  input.insert(input.end(), callData.begin(), callData.end());
  return input;
}

struct HpTxResult {
  bool included = false;
  bool succeeded = false;
};

/// Submit a raw transaction from the chain owner and report its receipt.
///
/// The transaction is built directly instead of through createNewTx(): that
/// helper's gas estimator executes the call, so a payout rejection raised by
/// the contract would surface as a construction-time C++ exception before any
/// block was included. Every acceptance point here concerns an included
/// transaction whose execution failed and rolled back, so pin an explicit gas
/// limit and let the block record the failure (matching the pattern used in
/// tests/integration/contract/dexv2.cpp).
HpTxResult hpSend(
  SDKTestSuite& sdk, const Address& to, const uint256_t& value, const Bytes& data
) {
  HpTxResult out;
  auto owner = sdk.getChainOwnerAccount();
  TxBlock tx(
    to,
    owner.address,
    data,
    sdk.getOptions().getChainID(),
    sdk.getState().getNativeNonce(owner.address),
    value,
    uint256_t(1000000000),
    uint256_t(1000000000),
    uint256_t(9000000),
    owner.privKey
  );
  const auto results = sdk.advanceChainWithStatus({tx});
  if (results.size() != 1) return out;
  out.included = results.front().status != SDKTestSuite::AdvanceChainTxStatus::NotIncluded;
  out.succeeded = results.front().status == SDKTestSuite::AdvanceChainTxStatus::IncludedSucceeded;
  return out;
}

// ---------------------------------------------------------------------------
// DEX native-leg fixtures.
// ---------------------------------------------------------------------------
struct HpDexState {
  uint256_t reserve0;
  uint256_t reserve1;
  uint256_t pairToken;
  uint256_t pairWrapped;
  uint256_t wrappedNative;
  uint256_t wrappedSupply;
  uint256_t receiverNative;
  uint256_t sinkNative;
  uint256_t ownerToken;
  uint256_t ownerWrapped;
};

HpDexState hpCapture(
  SDKTestSuite& sdk, const Address& pair, const Address& token, const Address& wrapped,
  const Address& receiver, const Address& sink, const Address& owner
) {
  HpDexState state;
  std::tuple<uint256_t, uint256_t, uint256_t> reserves =
    sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
  state.reserve0 = std::get<0>(reserves);
  state.reserve1 = std::get<1>(reserves);
  state.pairToken = sdk.callViewFunction(token, &ERC20::balanceOf, pair);
  state.pairWrapped = sdk.callViewFunction(wrapped, &ERC20::balanceOf, pair);
  state.wrappedNative = sdk.getNativeBalance(wrapped);
  state.wrappedSupply = sdk.callViewFunction(wrapped, &NativeWrapper::totalSupply);
  state.receiverNative = sdk.getNativeBalance(receiver);
  state.sinkNative = sdk.getNativeBalance(sink);
  state.ownerToken = sdk.callViewFunction(token, &ERC20::balanceOf, owner);
  state.ownerWrapped = sdk.callViewFunction(wrapped, &ERC20::balanceOf, owner);
  return state;
}

void hpAssertSame(const HpDexState& actual, const HpDexState& expected) {
  CHECK(actual.reserve0 == expected.reserve0);
  CHECK(actual.reserve1 == expected.reserve1);
  CHECK(actual.pairToken == expected.pairToken);
  CHECK(actual.pairWrapped == expected.pairWrapped);
  CHECK(actual.wrappedNative == expected.wrappedNative);
  CHECK(actual.wrappedSupply == expected.wrappedSupply);
  CHECK(actual.receiverNative == expected.receiverNative);
  CHECK(actual.sinkNative == expected.sinkNative);
  CHECK(actual.ownerToken == expected.ownerToken);
  CHECK(actual.ownerWrapped == expected.ownerWrapped);
}

struct HpDexEnv {
  SDKTestSuite& sdk;
  Address owner;
  Address token;
  Address wrapped;
  Address factory;
  Address router;
  Address pair;
};

/// Deploys a token/wrapped-native pair through the router and seeds it with
/// 500e18 token / 100e18 native, so the pair is live and the owner holds LP.
HpDexEnv hpDeployDex(SDKTestSuite& sdk) {
  HpDexEnv env{sdk, Address(), Address(), Address(), Address(), Address(), Address()};
  env.owner = env.sdk.getChainOwnerAccount().address;
  env.token = env.sdk.deployContract<ERC20>(
    std::string("Token"), std::string("TKN"), uint8_t(18),
    uint256_t("10000000000000000000000"));
  env.wrapped = env.sdk.deployContract<NativeWrapper>(
    std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
  env.factory = env.sdk.deployContract<DEXV2Factory>(env.owner);
  env.router = env.sdk.deployContract<DEXV2Router02>(env.factory, env.wrapped);
  env.sdk.callFunction(env.factory, &DEXV2Factory::createPair, env.token, env.wrapped);
  env.pair = env.sdk.callViewFunction(env.factory, &DEXV2Factory::getPair, env.token, env.wrapped);
  env.sdk.callFunction(
    env.token, &ERC20::approve, env.router, uint256_t("10000000000000000000000"));
  env.sdk.callFunction(
    env.router, uint256_t("100000000000000000000"), &DEXV2Router02::addLiquidityNative,
    env.token, uint256_t("500000000000000000000"), uint256_t(0), uint256_t(0),
    env.owner, hpDeadline());
  return env;
}

/// A fresh, never-funded plain EOA. The label argument is documentation only.
Address hpAddress(const char* /*label*/) { return TestAccount::newRandomAccount().address; }

} // namespace

// ---------------------------------------------------------------------------
// Swap legs that deliver native to an explicit `to`.
// ---------------------------------------------------------------------------
TEST_CASE("DEX native swap payout cannot settle to a value-swallowing receiver",
          "[native-payout-dex-swap-native]") {
  SECTION("swapTokensForExactNative") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("dexSwapTokensForExactNative");
    HpDexEnv env = hpDeployDex(sdk);
    std::vector<Address> path = {env.token, env.wrapped};

    // Positive control: the same call with a plain EOA recipient must deliver
    // exactly amountOut, proving the fixture and calldata are valid.
    Address eoa = hpAddress("0x00000000000000000000000000000000000000a1");
    const uint256_t eoaBefore = env.sdk.getNativeBalance(eoa);
    const HpTxResult control = hpSend(env.sdk, env.router, uint256_t(0),
      hpCalldata<uint256_t, uint256_t, std::vector<Address>, Address, uint256_t>(
        "swapTokensForExactNative", uint256_t("1000000000000000000"),
        uint256_t("6000000000000000000"), path, eoa, hpDeadline()));
    CHECK(control.included);
    CHECK(control.succeeded);
    CHECK(env.sdk.getNativeBalance(eoa) == eoaBefore + uint256_t("1000000000000000000"));

    // Negative: the recipient forwards the delivered value to a sink.
    Address sink = hpAddress("0x00000000000000000000000000000000000000aa");
    Address relay = env.sdk.deployBytecode(hpDeploy(hpRelayRuntime(sink, HpMode::Swallow)));
    const HpDexState before =
      hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner);
    const HpTxResult payout = hpSend(env.sdk, env.router, uint256_t(0),
      hpCalldata<uint256_t, uint256_t, std::vector<Address>, Address, uint256_t>(
        "swapTokensForExactNative", uint256_t("1000000000000000000"),
        uint256_t("6000000000000000000"), path, relay, hpDeadline()));
    CHECK(payout.included);
    hpAssertSame(
      hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner), before);
  }

  SECTION("swapExactTokensForNative") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("dexSwapExactTokensForNative");
    HpDexEnv env = hpDeployDex(sdk);
    std::vector<Address> path = {env.token, env.wrapped};

    Address eoa = hpAddress("0x00000000000000000000000000000000000000a2");
    const uint256_t eoaBefore = env.sdk.getNativeBalance(eoa);
    const HpTxResult control = hpSend(env.sdk, env.router, uint256_t(0),
      hpCalldata<uint256_t, uint256_t, std::vector<Address>, Address, uint256_t>(
        "swapExactTokensForNative", uint256_t("1000000000000000000"), uint256_t(0),
        path, eoa, hpDeadline()));
    CHECK(control.included);
    CHECK(control.succeeded);
    CHECK(env.sdk.getNativeBalance(eoa) > eoaBefore);

    Address sink = hpAddress("0x00000000000000000000000000000000000000ab");
    Address relay = env.sdk.deployBytecode(hpDeploy(hpRelayRuntime(sink, HpMode::Swallow)));
    const HpDexState before =
      hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner);
    const HpTxResult payout = hpSend(env.sdk, env.router, uint256_t(0),
      hpCalldata<uint256_t, uint256_t, std::vector<Address>, Address, uint256_t>(
        "swapExactTokensForNative", uint256_t("1000000000000000000"), uint256_t(0),
        path, relay, hpDeadline()));
    CHECK(payout.included);
    hpAssertSame(
      hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner), before);
  }
}

// ---------------------------------------------------------------------------
// addLiquidityNative: the unused native is refunded to msg.sender.
// ---------------------------------------------------------------------------
TEST_CASE("DEX native add-liquidity refund cannot settle to a value-swallowing caller",
          "[native-payout-dex-add-liquidity-refund]") {
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("dexAddLiquidityNativeRefund");
  HpDexEnv env = hpDeployDex(sdk);

  // Positive control: the owner is an EOA, so the excess refund is a plain
  // ledger transfer and the call must succeed.
  const HpTxResult control = hpSend(env.sdk, env.router,
    uint256_t("5000000000000000000"),
    hpCalldata<Address, uint256_t, uint256_t, uint256_t, Address, uint256_t>(
      "addLiquidityNative", env.token, uint256_t("1000000000000000000"),
      uint256_t(0), uint256_t(0), env.owner, hpDeadline()));
  CHECK(control.included);
  CHECK(control.succeeded);

  // Negative: the caller is an EVM account that must be funded and must approve
  // the router itself, so the refund recipient is the swallowing account.
  Address sink = hpAddress("0x00000000000000000000000000000000000000ae");
  Address relay = env.sdk.deployBytecode(hpDeploy(hpRelayRuntime(sink, HpMode::Swallow)));
  env.sdk.callFunction(
    env.token, &ERC20::transfer, relay, uint256_t("1000000000000000000"));
  const HpTxResult approve = hpSend(env.sdk, relay, uint256_t(0),
    hpRelayInput(env.token, hpCalldata<Address, uint256_t>(
      "approve", env.router, uint256_t("1000000000000000000000"))));
  REQUIRE(approve.succeeded);
  REQUIRE(env.sdk.callViewFunction(env.token, &ERC20::allowance, relay, env.router)
          == uint256_t("1000000000000000000000"));

  const HpDexState before =
    hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner);
  const HpTxResult refund = hpSend(env.sdk, relay, uint256_t("5000000000000000000"),
    hpRelayInput(env.router,
      hpCalldata<Address, uint256_t, uint256_t, uint256_t, Address, uint256_t>(
        "addLiquidityNative", env.token, uint256_t("1000000000000000000"),
        uint256_t(0), uint256_t(0), env.owner, hpDeadline())));
  CHECK(refund.included);
  hpAssertSame(
    hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner), before);
}

// ---------------------------------------------------------------------------
// swapNativeForExactTokens: the unused native is refunded to msg.sender.
// ---------------------------------------------------------------------------
TEST_CASE("DEX native excess refund cannot settle to a value-swallowing caller",
          "[native-payout-dex-refund]") {
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("dexNativeRefund");
  HpDexEnv env = hpDeployDex(sdk);
  std::vector<Address> path = {env.wrapped, env.token};

  // Positive control: the EOA caller receives the exact amountOut and the
  // excess native comes back, so the call must succeed.
  const uint256_t ownerTokenBefore = env.sdk.callViewFunction(env.token, &ERC20::balanceOf, env.owner);
  const HpTxResult control = hpSend(env.sdk, env.router,
    uint256_t("5000000000000000000"),
    hpCalldata<uint256_t, uint256_t, std::vector<Address>, Address, uint256_t>(
      "swapNativeForExactTokens", uint256_t("1000000000000000000"),
      uint256_t("5000000000000000000"), path, env.owner, hpDeadline()));
  CHECK(control.included);
  CHECK(control.succeeded);
  CHECK(env.sdk.callViewFunction(env.token, &ERC20::balanceOf, env.owner)
        == ownerTokenBefore + uint256_t("1000000000000000000"));

  // Negative: the caller forwards the refund to a sink.
  Address sink = hpAddress("0x00000000000000000000000000000000000000ac");
  Address relay = env.sdk.deployBytecode(hpDeploy(hpRelayRuntime(sink, HpMode::Swallow)));
  const HpDexState before =
    hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner);
  const HpTxResult refund = hpSend(env.sdk, relay, uint256_t("5000000000000000000"),
    hpRelayInput(env.router,
      hpCalldata<uint256_t, uint256_t, std::vector<Address>, Address, uint256_t>(
        "swapNativeForExactTokens", uint256_t("1000000000000000000"),
        uint256_t("5000000000000000000"), path, env.owner, hpDeadline())));
  CHECK(refund.included);
  hpAssertSame(
    hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner), before);
}

// ---------------------------------------------------------------------------
// removeLiquidityNative: the native side is delivered to an explicit `to`.
// ---------------------------------------------------------------------------
TEST_CASE("DEX native liquidity removal cannot settle to a value-swallowing receiver",
          "[native-payout-dex-remove-liquidity]") {
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("dexRemoveLiquidityNative");
  HpDexEnv env = hpDeployDex(sdk);
  env.sdk.callFunction(
    env.pair, &ERC20::approve, env.router, uint256_t("10000000000000000000000"));

  // Positive control: an EOA recipient receives the native side.
  Address eoa = hpAddress("0x00000000000000000000000000000000000000a3");
  const HpTxResult control = hpSend(env.sdk, env.router, uint256_t(0),
    hpCalldata<Address, uint256_t, uint256_t, uint256_t, Address, uint256_t>(
      "removeLiquidityNative", env.token, uint256_t("50000000000000000000"),
      uint256_t(0), uint256_t(0), eoa, hpDeadline()));
  CHECK(control.included);
  CHECK(control.succeeded);
  CHECK(env.sdk.getNativeBalance(eoa) > uint256_t(0));

  Address sink = hpAddress("0x00000000000000000000000000000000000000ad");
  Address relay = env.sdk.deployBytecode(hpDeploy(hpRelayRuntime(sink, HpMode::Swallow)));
  const HpDexState before =
    hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner);
  const HpTxResult payout = hpSend(env.sdk, env.router, uint256_t(0),
    hpCalldata<Address, uint256_t, uint256_t, uint256_t, Address, uint256_t>(
      "removeLiquidityNative", env.token, uint256_t("50000000000000000000"),
      uint256_t(0), uint256_t(0), relay, hpDeadline()));
  CHECK(payout.included);
  hpAssertSame(
    hpCapture(env.sdk, env.pair, env.token, env.wrapped, relay, sink, env.owner), before);
}

// ---------------------------------------------------------------------------
// NativeWrapper::withdraw and SystemContract::unstake: the burn / stake debit
// must not be committed when the native delivery to the caller fails.
// ---------------------------------------------------------------------------
TEST_CASE("Native payout callers restore wrapper burn and system stake when delivery fails",
          "[native-payout-wrapper-unstake-failure]") {
  SECTION("NativeWrapper withdraw to a rejecting receiver") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("wrapperRejectingReceiver");
    Address wrapper = sdk.deployContract<NativeWrapper>(
      std::string("WrappedToken"), std::string("WTKN"), uint8_t(18));
    Address owner = sdk.getChainOwnerAccount().address;

    // Positive control: an EOA withdrawal burns the wrapper balance and pays
    // the native value out (public ABI/EOA semantics preserved).
    const HpTxResult ownerDeposit = hpSend(
      sdk, wrapper, uint256_t("1000000000000000000"), hpSelector("deposit"));
    REQUIRE(ownerDeposit.succeeded);
    REQUIRE(sdk.callViewFunction(wrapper, &NativeWrapper::balanceOf, owner)
            == uint256_t("1000000000000000000"));
    sdk.callFunction(wrapper, &NativeWrapper::withdraw, uint256_t("1000000000000000000"));
    CHECK(sdk.callViewFunction(wrapper, &NativeWrapper::balanceOf, owner) == uint256_t(0));
    CHECK(sdk.callViewFunction(wrapper, &NativeWrapper::totalSupply) == uint256_t(0));
    CHECK(sdk.getNativeBalance(wrapper) == uint256_t(0));

    // Negative: a caller whose receive/fallback rejects the delivery.
    Address sink = hpAddress("0x00000000000000000000000000000000000000bb");
    Address relay = sdk.deployBytecode(hpDeploy(hpRelayRuntime(sink, HpMode::Reject)));
    const HpTxResult deposit = hpSend(sdk, relay, uint256_t("1000000000000000000"),
      hpRelayInput(wrapper, hpSelector("deposit")));
    REQUIRE(deposit.succeeded);
    REQUIRE(sdk.callViewFunction(wrapper, &NativeWrapper::balanceOf, relay)
            == uint256_t("1000000000000000000"));
    REQUIRE(sdk.getNativeBalance(wrapper) == uint256_t("1000000000000000000"));

    const HpTxResult payout = hpSend(sdk, relay, uint256_t(0),
      hpRelayInput(wrapper, hpCalldata<uint256_t>("withdraw", uint256_t("1000000000000000000"))));
    CHECK(payout.included);
    CHECK(sdk.callViewFunction(wrapper, &NativeWrapper::balanceOf, relay)
          == uint256_t("1000000000000000000"));
    CHECK(sdk.callViewFunction(wrapper, &NativeWrapper::totalSupply)
          == uint256_t("1000000000000000000"));
    CHECK(sdk.getNativeBalance(wrapper) == uint256_t("1000000000000000000"));
    CHECK(sdk.getNativeBalance(relay) == uint256_t(0));
  }

  SECTION("NativeWrapper withdraw to a value-swallowing receiver") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("wrapperSwallowingReceiver");
    Address wrapper = sdk.deployContract<NativeWrapper>(
      std::string("WrappedToken"), std::string("WTKN"), uint8_t(18));
    Address owner = sdk.getChainOwnerAccount().address;

    // Positive control: an EOA withdrawal burns the wrapper balance and pays
    // the native value out (public ABI/EOA semantics preserved).
    const HpTxResult ownerDeposit = hpSend(
      sdk, wrapper, uint256_t("1000000000000000000"), hpSelector("deposit"));
    REQUIRE(ownerDeposit.succeeded);
    REQUIRE(sdk.callViewFunction(wrapper, &NativeWrapper::balanceOf, owner)
            == uint256_t("1000000000000000000"));
    sdk.callFunction(wrapper, &NativeWrapper::withdraw, uint256_t("1000000000000000000"));
    CHECK(sdk.callViewFunction(wrapper, &NativeWrapper::balanceOf, owner) == uint256_t(0));
    CHECK(sdk.callViewFunction(wrapper, &NativeWrapper::totalSupply) == uint256_t(0));
    CHECK(sdk.getNativeBalance(wrapper) == uint256_t(0));

    // Fixture control: the receiver accepts a plain native transfer, forwards
    // the whole value to its sink and reports success, so a payout that is not
    // measured looks delivered while the caller keeps nothing.
    Address sink = hpAddress("0x00000000000000000000000000000000000000bd");
    Address relay = sdk.deployBytecode(hpDeploy(hpRelayRuntime(sink, HpMode::Swallow)));
    const HpTxResult probe = hpSend(sdk, relay, uint256_t("1000000000000000000"), Bytes());
    REQUIRE(probe.succeeded);
    REQUIRE(sdk.getNativeBalance(relay) == uint256_t(0));
    REQUIRE(sdk.getNativeBalance(sink) == uint256_t("1000000000000000000"));

    const HpTxResult deposit = hpSend(sdk, relay, uint256_t("1000000000000000000"),
      hpRelayInput(wrapper, hpSelector("deposit")));
    REQUIRE(deposit.succeeded);
    REQUIRE(sdk.callViewFunction(wrapper, &NativeWrapper::balanceOf, relay)
            == uint256_t("1000000000000000000"));
    REQUIRE(sdk.getNativeBalance(wrapper) == uint256_t("1000000000000000000"));

    // Negative: the delivery succeeds but the caller is credited nothing, so
    // the burn must not be committed.
    const HpTxResult payout = hpSend(sdk, relay, uint256_t(0),
      hpRelayInput(wrapper, hpCalldata<uint256_t>("withdraw", uint256_t("1000000000000000000"))));
    CHECK(payout.included);
    CHECK(sdk.callViewFunction(wrapper, &NativeWrapper::balanceOf, relay)
          == uint256_t("1000000000000000000"));
    CHECK(sdk.callViewFunction(wrapper, &NativeWrapper::totalSupply)
          == uint256_t("1000000000000000000"));
    CHECK(sdk.getNativeBalance(wrapper) == uint256_t("1000000000000000000"));
    CHECK(sdk.getNativeBalance(relay) == uint256_t(0));
    CHECK(sdk.getNativeBalance(sink) == uint256_t("1000000000000000000"));
  }

  SECTION("SystemContract unstake to a rejecting receiver") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("systemUnstakeRejectingReceiver");
    Address system = ProtocolContractAddresses.at("SystemContract");
    const uint256_t unit = uint256_t("1000000000");

    // Positive control: an EOA stake/unstake round trip returns the reserve.
    const uint256_t reserveBefore = sdk.getNativeBalance(system);
    const HpTxResult stake = hpSend(sdk, system, unit, hpSelector("stake"));
    REQUIRE(stake.succeeded);
    REQUIRE(sdk.getNativeBalance(system) == reserveBefore + unit);
    const HpTxResult unstake = hpSend(sdk, system, uint256_t(0),
      hpCalldata<uint256_t>("unstake", unit));
    REQUIRE(unstake.succeeded);
    REQUIRE(sdk.getNativeBalance(system) == reserveBefore);

    // Negative: the staker's receive/fallback rejects the delivery.
    Address sink = hpAddress("0x00000000000000000000000000000000000000cc");
    Address relay = sdk.deployBytecode(hpDeploy(hpRelayRuntime(sink, HpMode::Reject)));
    const HpTxResult relayStake = hpSend(sdk, relay, unit,
      hpRelayInput(system, hpSelector("stake")));
    REQUIRE(relayStake.succeeded);
    REQUIRE(sdk.getNativeBalance(system) == reserveBefore + unit);

    const HpTxResult payout = hpSend(sdk, relay, uint256_t(0),
      hpRelayInput(system, hpCalldata<uint256_t>("unstake", unit)));
    CHECK(payout.included);
    CHECK(sdk.getNativeBalance(system) == reserveBefore + unit);
    CHECK(sdk.getNativeBalance(relay) == uint256_t(0));
  }

  SECTION("SystemContract unstake to a value-swallowing receiver") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("systemUnstakeSwallowingReceiver");
    Address system = ProtocolContractAddresses.at("SystemContract");
    const uint256_t unit = uint256_t("1000000000");

    // Positive control: an EOA stake/unstake round trip returns the reserve.
    const uint256_t reserveBefore = sdk.getNativeBalance(system);
    const HpTxResult stake = hpSend(sdk, system, unit, hpSelector("stake"));
    REQUIRE(stake.succeeded);
    REQUIRE(sdk.getNativeBalance(system) == reserveBefore + unit);
    const HpTxResult unstake = hpSend(sdk, system, uint256_t(0),
      hpCalldata<uint256_t>("unstake", unit));
    REQUIRE(unstake.succeeded);
    REQUIRE(sdk.getNativeBalance(system) == reserveBefore);

    // Fixture control: the receiver accepts a plain native transfer, forwards
    // the whole value to its sink and reports success, so a payout that is not
    // measured looks delivered while the caller keeps nothing.
    Address sink = hpAddress("0x00000000000000000000000000000000000000ce");
    Address relay = sdk.deployBytecode(hpDeploy(hpRelayRuntime(sink, HpMode::Swallow)));
    const HpTxResult probe = hpSend(sdk, relay, unit, Bytes());
    REQUIRE(probe.succeeded);
    REQUIRE(sdk.getNativeBalance(relay) == uint256_t(0));
    REQUIRE(sdk.getNativeBalance(sink) == unit);

    const HpTxResult relayStake = hpSend(sdk, relay, unit,
      hpRelayInput(system, hpSelector("stake")));
    REQUIRE(relayStake.succeeded);
    REQUIRE(sdk.getNativeBalance(system) == reserveBefore + unit);

    // Negative: the delivery succeeds but the caller is credited nothing, so
    // the stake debit must not be committed.
    const HpTxResult payout = hpSend(sdk, relay, uint256_t(0),
      hpRelayInput(system, hpCalldata<uint256_t>("unstake", unit)));
    CHECK(payout.included);
    CHECK(sdk.getNativeBalance(system) == reserveBefore + unit);
    CHECK(sdk.getNativeBalance(relay) == uint256_t(0));
    CHECK(sdk.getNativeBalance(sink) == unit);
  }
}

// ---------------------------------------------------------------------------
// SystemContract::unstake: an EVM-contract caller reenters unstake from the
// value-receiving fallback of the payout, catches the nested rejection and
// forwards the outer value to a sink. The nested attempt must not settle a
// second time, and the measured short payout must roll back the stake debit,
// the receiver credit and the forwarded movement together.
// ---------------------------------------------------------------------------
TEST_CASE("SystemContract unstake restores the stake of a reentering value-swallowing caller",
          "[native-payout-system-unstake-reentry]") {
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("systemUnstakeReentry");
  Address system = ProtocolContractAddresses.at("SystemContract");
  const uint256_t unit = uint256_t("1000000000");
  const uint256_t reserveBefore = sdk.getNativeBalance(system);

  // Positive control: a plain EOA stake/unstake round trip is unchanged.
  const HpTxResult stake = hpSend(sdk, system, unit, hpSelector("stake"));
  REQUIRE(stake.succeeded);
  REQUIRE(sdk.getNativeBalance(system) == reserveBefore + unit);
  const HpTxResult unstake = hpSend(sdk, system, uint256_t(0),
    hpCalldata<uint256_t>("unstake", unit));
  REQUIRE(unstake.succeeded);
  REQUIRE(sdk.getNativeBalance(system) == reserveBefore);

  // Fixture control: a plain native transfer to the reentering receiver makes
  // it call unstake once while it holds no stake. The nested native call is
  // rejected and that failure poisons the whole transaction even
  // though the EVM frame POPs the nested CALL result: the delivery, the nested
  // attempt and any forwarding are rolled back together.
  Address sink = hpAddress("0x00000000000000000000000000000000000000cf");
  const Bytes nested = hpCalldata<uint256_t>("unstake", unit);
  Address relay = sdk.deployBytecode(
    hpDeploy(hpReenteringSwallowRuntime(system, nested, sink)));
  const HpTxResult probe = hpSend(sdk, relay, unit, Bytes());
  CHECK(probe.included);
  CHECK_FALSE(probe.succeeded);
  CHECK(sdk.getNativeBalance(relay) == uint256_t(0));
  CHECK(sdk.getNativeBalance(sink) == uint256_t(0));

  const HpTxResult relayStake = hpSend(sdk, relay, unit,
    hpRelayInput(system, hpSelector("stake")));
  REQUIRE(relayStake.succeeded);
  REQUIRE(sdk.getNativeBalance(system) == reserveBefore + unit);

  // Negative: the delivery succeeds, the reentrant attempt is rejected and the
  // outer value is swallowed, so the stake debit and every movement must be
  // rolled back together.
  const HpTxResult payout = hpSend(sdk, relay, uint256_t(0),
    hpRelayInput(system, hpCalldata<uint256_t>("unstake", unit)));
  CHECK(payout.included);
  CHECK_FALSE(payout.succeeded);
  CHECK(sdk.getNativeBalance(system) == reserveBefore + unit);
  CHECK(sdk.getNativeBalance(relay) == uint256_t(0));
  CHECK(sdk.getNativeBalance(sink) == uint256_t(0));
}
