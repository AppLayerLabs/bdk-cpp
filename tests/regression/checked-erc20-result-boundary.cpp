/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/templates/erc20wrapper.h" // erc20.h
#include "contract/templates/dexv2/dexv2pair.h"
#include "contract/templates/dexv2/dexv2factory.h"
#include "contract/templates/dexv2/dexv2router02.h"
#include "contract/templates/nativewrapper.h"
#include "contract/templates/orderbook/orderbook.h"

#include "../sdktestsuite.hpp"

#include <chrono>
#include <string>
#include <tuple>
#include <vector>

// Standard Solidity ERC20 fixture from tests/integration/contract/evm.cpp.
namespace TEVM {
  extern Bytes erc20bytecode;
}

namespace {
  // Prefix init code that installs `runtime` verbatim and returns it.
  Bytes initCode(const Bytes& runtime) {
    const uint8_t n = static_cast<uint8_t>(runtime.size());
    Bytes code{0x60, n, 0x60, 0x0c, 0x60, 0x00, 0x39, 0x60, n, 0x60, 0x00, 0xf3};
    code.insert(code.end(), runtime.begin(), runtime.end());
    return code;
  }

  // Runtime that ignores calldata and returns canonical false.
  Bytes falseRuntime() {
    return Bytes{0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3};
  }

  // Runtime that returns zero-length returndata.
  Bytes emptyRuntime() {
    return Bytes{0x60, 0x00, 0x60, 0x00, 0xf3};
  }

  // Runtime that returns 31 bytes (short word) of zeroes.
  Bytes shortRuntime() {
    return Bytes{0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x1f, 0x60, 0x00, 0xf3};
  }

  // Runtime that reverts with empty reason.
  Bytes revertRuntime() {
    return Bytes{0x60, 0x00, 0x60, 0x00, 0xfd};
  }

  // Runtime that returns canonical true only for transferFrom(address,address,uint256)
  // (calldata size 100), leaving the reserve reported by balanceOf at zero.
  Bytes transferFromWithoutMovementRuntime() {
    return Bytes{
      0x36, 0x60, 0x64, 0x14, 0x60, 0x11, 0x57,
      0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x01, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3
    };
  }

  // The reserve fixture used by the ERC20Wrapper selective-false payout test.
  // balanceOf reads the stored reserve, transferFrom adds the requested amount,
  // and transfer returns false without changing that reserve.
  Bytes depositThenFalseTransferRuntime() {
    return Bytes{
      0x36, 0x60, 0x24, 0x14, 0x60, 0x18, 0x57, // balanceOf
      0x36, 0x60, 0x64, 0x14, 0x60, 0x24, 0x57, // transferFrom
      0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x00, 0x54, 0x60, 0x44, 0x35, 0x01, 0x60, 0x00, 0x55,
      0x60, 0x01, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3
    };
  }

  // Runtime that answers balanceOf with a large word (so escrow balance checks
  // pass) and answers transfer/transferFrom (calldata sizes 68 and 100) with
  // either canonical false or an empty revert.
  Bytes hugeBalanceDispatchRuntime(const bool revertOnTransfer) {
    Bytes code{
      0x36, 0x60, 0x44, 0x14, 0x60, 0x1f, 0x57,
      0x36, 0x60, 0x64, 0x14, 0x60, 0x1f, 0x57,
      0x67,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b
    };
    const Bytes tail = revertOnTransfer
      ? Bytes{0x60, 0x00, 0x60, 0x00, 0xfd}
      : Bytes{0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3};
    code.insert(code.end(), tail.begin(), tail.end());
    return code;
  }

  uint256_t futureDeadline() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::system_clock::now().time_since_epoch()
    ).count() + 60000000;
  }

  // Runtime that writes SSTORE(0, 1) and then returns canonical false for
  // transfer/transferFrom, while answering totalSupply() with SLOAD(0) and
  // balanceOf() with a healthy word. It proves that the checked boundary
  // rejects the decoded false result before the token's self-mutation (and the
  // caller's own pending writes) can persist.
  Bytes mutatingFalseRuntime() {
    return Bytes{
      // CALLDATASIZE == 68 (transfer) -> mutate
      0x36, 0x60, 0x44, 0x14, 0x60, 0x44, 0x57,
      // CALLDATASIZE == 100 (transferFrom) -> mutate
      0x36, 0x60, 0x64, 0x14, 0x60, 0x44, 0x57,
      // CALLDATASIZE == 4 (totalSupply) -> readSlot
      0x36, 0x60, 0x04, 0x14, 0x60, 0x26, 0x57,
      // CALLDATASIZE == 36 (balanceOf) -> huge
      0x36, 0x60, 0x24, 0x14, 0x60, 0x32, 0x57,
      // default: return canonical false (32-byte zero)
      0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      // readSlot: return SLOAD(0)
      0x5b,
      0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      // huge: return 0xffffffffffffffff
      0x5b,
      0x67, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      // mutate: SSTORE(0, 1) then return canonical false
      0x5b,
      0x60, 0x01, 0x60, 0x00, 0x55,
      0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3
    };
  }

  // Same dispatch as mutatingFalseRuntime, but balanceOf() also answers with
  // SLOAD(0) instead of a constant word. The wrapper exposes the token balance
  // through getContractBalance(), so this variant lets the wrapper oracle
  // observe that the token's SSTORE(0, 1) was rolled back (the balance reads
  // zero again) instead of asserting against a stub constant. The pair, router
  // and OrderBook sections keep mutatingFalseRuntime() because their pre-checks
  // need a positive balanceOf word to reach the rejected transfer call.
  Bytes mutatingFalseObservableBalanceRuntime() {
    return Bytes{
      // CALLDATASIZE == 68 (transfer) -> mutate
      0x36, 0x60, 0x44, 0x14, 0x60, 0x32, 0x57,
      // CALLDATASIZE == 100 (transferFrom) -> mutate
      0x36, 0x60, 0x64, 0x14, 0x60, 0x32, 0x57,
      // CALLDATASIZE == 4 (totalSupply) -> readSlot
      0x36, 0x60, 0x04, 0x14, 0x60, 0x26, 0x57,
      // CALLDATASIZE == 36 (balanceOf) -> readSlot
      0x36, 0x60, 0x24, 0x14, 0x60, 0x26, 0x57,
      // default: return canonical false (32-byte zero)
      0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      // readSlot (0x26): return SLOAD(0)
      0x5b,
      0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      // mutate (0x32): SSTORE(0, 1) then return canonical false
      0x5b,
      0x60, 0x01, 0x60, 0x00, 0x55,
      0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3
    };
  }

  // ABI calldata for ERC20Wrapper::deposit(address,uint256) so a test can
  // drive the same function through State::estimateGas (the simulation path).
  Bytes depositCalldata(const Address& token, const uint256_t& amount) {
    ERC20Wrapper::registerContract();
    const auto functor = ABI::FunctorEncoder::encode<Address, uint256_t>(
      ContractReflectionInterface::getFunctionName(&ERC20Wrapper::deposit));
    Bytes data;
    Utils::appendBytes(data, UintConv::uint32ToBytes(functor.value));
    Utils::appendBytes(data, ABI::Encoder::encodeData<Address, uint256_t>(token, amount));
    return data;
  }
}

TEST_CASE(
  "Checked ERC20 result boundary rejects canonical false in every consumer",
  "[checked-erc20-result-boundary]"
) {
  const uint256_t amount("500000000000000000");

  // ---------------------------------------------------------------------------
  // ERC20Wrapper
  // ---------------------------------------------------------------------------

  SECTION("wrapper: native ERC20 canonical true still deposits and withdraws") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20WrapperNativeControl");
    Address erc20 = sdk.deployContract<ERC20>(
      std::string("TestToken"), std::string("TST"), uint8_t(18),
      uint256_t("1000000000000000000"));
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    Address owner = sdk.getChainOwnerAccount().address;

    sdk.callFunction(erc20, &ERC20::approve, wrapper, amount);
    sdk.callFunction(wrapper, &ERC20Wrapper::deposit, erc20, amount);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == amount);
    sdk.callFunction(wrapper, &ERC20Wrapper::withdraw, erc20, amount / 2);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == amount - amount / 2);
  }

  SECTION("wrapper: canonical false transferFrom is rejected before the credit") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20WrapperFalseDeposit");
    Address falseToken = sdk.deployBytecode(initCode(falseRuntime()));
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    Address owner = sdk.getChainOwnerAccount().address;

    REQUIRE_THROWS(
      sdk.callFunction(wrapper, &ERC20Wrapper::deposit, falseToken, amount));
    // The wrapper must not publish a claim for a transferFrom that returned false.
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, falseToken, owner) == 0);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, falseToken) == 0);

    // A rejected false token must not poison later legitimate deposits.
    Address goodToken = sdk.deployContract<ERC20>(
      std::string("GoodToken"), std::string("GDT"), uint8_t(18), amount);
    sdk.callFunction(goodToken, &ERC20::approve, wrapper, amount);
    sdk.callFunction(wrapper, &ERC20Wrapper::deposit, goodToken, amount);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, goodToken, owner) == amount);
  }

  SECTION("wrapper: false transfer is rejected and preserves the funded claim") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20WrapperRollback");
    Address dispatchToken = sdk.deployBytecode(initCode(depositThenFalseTransferRuntime()));
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    Address owner = sdk.getChainOwnerAccount().address;
    Address recipient = TestAccount::newRandomAccount().address;

    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, dispatchToken) == 0);
    const Hash deposit = sdk.callFunction(wrapper, &ERC20Wrapper::deposit, dispatchToken, amount);
    const auto receipt = sdk.getStorage().getTxAdditionalData(deposit);
    REQUIRE(receipt.has_value());
    REQUIRE(receipt->succeeded);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, dispatchToken, owner) == amount);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, dispatchToken) == amount);

    REQUIRE_THROWS_WITH(
      sdk.callFunction(wrapper, &ERC20Wrapper::withdraw, dispatchToken, amount / 2),
      Catch::Matchers::ContainsSubstring("Contract call returned false"));
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, dispatchToken, owner) == amount);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, dispatchToken) == amount);

    REQUIRE_THROWS_WITH(
      sdk.callFunction(wrapper, &ERC20Wrapper::transferTo, dispatchToken, recipient, amount / 2),
      Catch::Matchers::ContainsSubstring("Contract call returned false"));
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, dispatchToken, owner) == amount);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, dispatchToken) == amount);
  }

  SECTION("wrapper: canonical true from an external token still credits") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20WrapperCanonicalTrue");
    Address trueToken = sdk.deployBytecode(TEVM::erc20bytecode);
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    Address owner = sdk.getChainOwnerAccount().address;

    const auto openingBalance = sdk.callViewFunction(trueToken, &ERC20::balanceOf, owner);
    REQUIRE(openingBalance == uint256_t("10000000000000000000000"));
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, trueToken) == 0);
    sdk.callFunction(trueToken, &ERC20::approve, wrapper, amount);
    const Hash deposit = sdk.callFunction(wrapper, &ERC20Wrapper::deposit, trueToken, amount);
    const auto receipt = sdk.getStorage().getTxAdditionalData(deposit);
    REQUIRE(receipt.has_value());
    REQUIRE(receipt->succeeded);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, trueToken, owner) == amount);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, trueToken) == amount);
    REQUIRE(sdk.callViewFunction(trueToken, &ERC20::balanceOf, wrapper) == amount);
    REQUIRE(sdk.callViewFunction(trueToken, &ERC20::balanceOf, owner) == openingBalance - amount);
  }

  SECTION("wrapper: canonical true without reserve movement is rejected") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20WrapperNoReserveMovement");
    Address token = sdk.deployBytecode(initCode(transferFromWithoutMovementRuntime()));
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    Address owner = sdk.getChainOwnerAccount().address;

    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, token) == 0);
    REQUIRE_THROWS_WITH(
      sdk.callFunction(wrapper, &ERC20Wrapper::deposit, token, amount),
      Catch::Matchers::ContainsSubstring("ERC20Wrapper: Reserve movement does not match deposit amount"));
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, token, owner) == 0);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, token) == 0);
  }

  SECTION("wrapper: revert returndata is still rejected") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20WrapperRevert");
    Address revertToken = sdk.deployBytecode(initCode(revertRuntime()));
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    REQUIRE_THROWS(
      sdk.callFunction(wrapper, &ERC20Wrapper::deposit, revertToken, amount));
  }

  SECTION("wrapper: empty returndata is still rejected") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20WrapperEmpty");
    Address emptyToken = sdk.deployBytecode(initCode(emptyRuntime()));
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    REQUIRE_THROWS(
      sdk.callFunction(wrapper, &ERC20Wrapper::deposit, emptyToken, amount));
  }

  SECTION("wrapper: short returndata is still rejected") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20WrapperShort");
    Address shortToken = sdk.deployBytecode(initCode(shortRuntime()));
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    REQUIRE_THROWS(
      sdk.callFunction(wrapper, &ERC20Wrapper::deposit, shortToken, amount));
  }

  // ---------------------------------------------------------------------------
  // DEXV2Pair
  // ---------------------------------------------------------------------------

  SECTION("pair: canonical false transfer from a pool token is rejected") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20PairFalse");
    Address falseToken = sdk.deployBytecode(initCode(hugeBalanceDispatchRuntime(false)));
    Address normalToken = sdk.deployContract<ERC20>(
      std::string("PairGood"), std::string("PGR"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address factory = sdk.deployContract<DEXV2Factory>(Address());
    Address owner = sdk.getChainOwnerAccount().address;

    sdk.callFunction(factory, &DEXV2Factory::createPair, falseToken, normalToken);
    Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, falseToken, normalToken);
    REQUIRE(pair != Address());

    REQUIRE_THROWS(sdk.callFunction(pair, &DEXV2Pair::skim, owner));
    const auto reserves = sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
    REQUIRE(std::get<0>(reserves) == 0);
    REQUIRE(std::get<1>(reserves) == 0);
    REQUIRE(sdk.callViewFunction(normalToken, &ERC20::balanceOf, pair) == 0);
  }

  SECTION("pair: canonical true transfer moves the pool excess") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20PairTrue");
    Address tokenA = sdk.deployContract<ERC20>(
      std::string("PairA"), std::string("PRA"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address tokenB = sdk.deployContract<ERC20>(
      std::string("PairB"), std::string("PRB"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address factory = sdk.deployContract<DEXV2Factory>(Address());
    Address recipient = TestAccount::newRandomAccount().address;

    sdk.callFunction(factory, &DEXV2Factory::createPair, tokenA, tokenB);
    Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);
    sdk.callFunction(tokenA, &ERC20::transfer, pair, uint256_t(100));
    sdk.callFunction(pair, &DEXV2Pair::skim, recipient);
    REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, recipient) == uint256_t(100));
    REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, pair) == 0);
    REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, pair) == 0);
  }

  SECTION("pair: revert returndata from a pool token is still rejected") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20PairRevert");
    Address revertToken = sdk.deployBytecode(initCode(hugeBalanceDispatchRuntime(true)));
    Address normalToken = sdk.deployContract<ERC20>(
      std::string("PairRevertGood"), std::string("PRG"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address factory = sdk.deployContract<DEXV2Factory>(Address());
    Address owner = sdk.getChainOwnerAccount().address;

    sdk.callFunction(factory, &DEXV2Factory::createPair, revertToken, normalToken);
    Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, revertToken, normalToken);
    REQUIRE_THROWS(sdk.callFunction(pair, &DEXV2Pair::skim, owner));
  }

  // ---------------------------------------------------------------------------
  // DEXV2Router02
  // ---------------------------------------------------------------------------

  SECTION("router: false transferFrom of tokenA is rejected and pair creation rolls back") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20RouterFalseA");
    // tokenA returns a healthy balance but canonical false for transferFrom.
    // tokenB is a normal ERC20, so on the defective baseline tokenA's false
    // result is ignored, tokenB's transferFrom succeeds and addLiquidity
    // returns; the checked boundary must instead abort the whole call.
    Address falseToken = sdk.deployBytecode(initCode(hugeBalanceDispatchRuntime(false)));
    Address normalToken = sdk.deployContract<ERC20>(
      std::string("RouterGoodA"), std::string("RGA"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address wrapped = sdk.deployContract<NativeWrapper>(
      std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
    Address factory = sdk.deployContract<DEXV2Factory>(Address());
    Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
    Address owner = sdk.getChainOwnerAccount().address;

    // tokenB is healthy, so its transferFrom must succeed before the false
    // tokenA transferFrom aborts the call; approve the router for that path.
    sdk.callFunction(normalToken, &ERC20::approve, router, uint256_t("1000000000000000000000"));
    REQUIRE_THROWS(sdk.callFunction(
      router, &DEXV2Router02::addLiquidity,
      falseToken, normalToken, uint256_t("1000000000000000000"), uint256_t("1000000000000000000"),
      uint256_t(0), uint256_t(0), owner, futureDeadline()));
    // createPair happened before the failing transferFrom, so the whole call must
    // have rolled it back.
    REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::allPairsLength) == 0);
  }

  SECTION("router: false transferFrom of tokenB is rejected and pair creation rolls back") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20RouterFalseB");
    Address normalToken = sdk.deployContract<ERC20>(
      std::string("RouterGoodB"), std::string("RGB"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    // The false token also reports a healthy balanceOf word. A defective
    // consumer ignores the canonical false transferFrom, so the pair then mints
    // against a positive balance and the whole addLiquidity succeeds; a checked
    // consumer aborts at the tokenB transferFrom. Using a zero-balance stub
    // here would make the baseline mint throw for insufficient liquidity and
    // mask the defect.
    Address falseToken = sdk.deployBytecode(initCode(hugeBalanceDispatchRuntime(false)));
    Address wrapped = sdk.deployContract<NativeWrapper>(
      std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
    Address factory = sdk.deployContract<DEXV2Factory>(Address());
    Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
    Address owner = sdk.getChainOwnerAccount().address;

    // tokenA is the healthy token, so its transferFrom must succeed before the
    // false tokenB transferFrom aborts the call.
    sdk.callFunction(normalToken, &ERC20::approve, router, uint256_t("1000000000000000000000"));
    REQUIRE_THROWS(sdk.callFunction(
      router, &DEXV2Router02::addLiquidity,
      normalToken, falseToken, uint256_t("1000000000000000000"), uint256_t("1000000000000000000"),
      uint256_t(0), uint256_t(0), owner, futureDeadline()));
    REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::allPairsLength) == 0);
    // The successful tokenA transferFrom of 1e18 happened before the rejected
    // tokenB transferFrom, so the owner's full 1000e18 balance must be restored.
    REQUIRE(sdk.callViewFunction(normalToken, &ERC20::balanceOf, owner) == uint256_t("1000000000000000000000"));
  }

  SECTION("router: canonical true transfers still add liquidity") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20RouterTrue");
    Address tokenA = sdk.deployContract<ERC20>(
      std::string("RouterA"), std::string("RTA"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address tokenB = sdk.deployContract<ERC20>(
      std::string("RouterB"), std::string("RTB"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address wrapped = sdk.deployContract<NativeWrapper>(
      std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
    Address factory = sdk.deployContract<DEXV2Factory>(Address());
    Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
    Address owner = sdk.getChainOwnerAccount().address;

    sdk.callFunction(tokenA, &ERC20::approve, router, uint256_t("1000000000000000000000"));
    sdk.callFunction(tokenB, &ERC20::approve, router, uint256_t("1000000000000000000000"));
    sdk.callFunction(
      router, &DEXV2Router02::addLiquidity,
      tokenA, tokenB, uint256_t("1000000000000000000"), uint256_t("1000000000000000000"),
      uint256_t(0), uint256_t(0), owner, futureDeadline());
    REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::allPairsLength) == 1);
    Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);
    REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, pair) == uint256_t("1000000000000000000"));
    REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, pair) == uint256_t("1000000000000000000"));
  }

  // ---------------------------------------------------------------------------
  // OrderBook
  // ---------------------------------------------------------------------------

  SECTION("orderbook: false transferFrom for an ask is rejected and publishes no order") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20OrderBookFalse");
    Address falseToken = sdk.deployBytecode(initCode(hugeBalanceDispatchRuntime(false)));
    Address normalToken = sdk.deployContract<ERC20>(
      std::string("OrderBookGood"), std::string("OBG"), uint8_t(18),
      uint256_t("1000000000000000000000"));

    Address orderBook = sdk.deployContract<OrderBook>(
      falseToken, std::string("A_Token"), uint8_t(18),
      normalToken, std::string("B_Token"), uint8_t(18));
    REQUIRE_THROWS(sdk.callFunction(
      orderBook, &OrderBook::addAskLimitOrder, uint256_t(1), uint256_t(10)));
    REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).size() == 0);
  }

  SECTION("orderbook: canonical true transferFrom publishes the ask") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20OrderBookTrue");
    Address assetA = sdk.deployContract<ERC20>(
      std::string("A_Token"), std::string("TKA"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address assetB = sdk.deployContract<ERC20>(
      std::string("B_Token"), std::string("TKB"), uint8_t(18),
      uint256_t("1000000000000000000000"));

    Address orderBook = sdk.deployContract<OrderBook>(
      assetA, std::string("A_Token"), uint8_t(18),
      assetB, std::string("B_Token"), uint8_t(18));
    sdk.callFunction(assetA, &ERC20::approve, orderBook, uint256_t("1000000000000000000000"));
    sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t(1), uint256_t(10));
    REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).size() == 1);
  }
}

TEST_CASE(
  "Checked ERC20 result boundary rolls back token self-mutation on canonical false",
  "[checked-erc20-mutating-false]"
) {
  const uint256_t amount("500000000000000000");

  SECTION("probe: a direct token call that mutates is observable and persists") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20MutatingFalseProbe");
    Address mutatingToken = sdk.deployBytecode(initCode(mutatingFalseRuntime()));
    Address recipient = TestAccount::newRandomAccount().address;

    REQUIRE(sdk.callViewFunction(mutatingToken, &ERC20::totalSupply) == 0);
    // A direct call to the token itself goes through no checked consumer, so the
    // SSTORE(0, 1) the stub performs before returning canonical false must
    // persist. This proves the totalSupply probe really observes slot 0.
    sdk.callFunction(mutatingToken, &ERC20::transfer, recipient, uint256_t(1));
    REQUIRE(sdk.callViewFunction(mutatingToken, &ERC20::totalSupply) == 1);
  }

  SECTION("wrapper: rejected canonical false rolls back the token SSTORE and the credit") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20MutatingFalseWrapper");
    Address mutatingToken = sdk.deployBytecode(initCode(mutatingFalseObservableBalanceRuntime()));
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    Address owner = sdk.getChainOwnerAccount().address;

    REQUIRE_THROWS(
      sdk.callFunction(wrapper, &ERC20Wrapper::deposit, mutatingToken, amount));
    // The token wrote slot 0 before returning canonical false; rejecting the
    // result must roll that write back rather than merely skip the credit.
    REQUIRE(sdk.callViewFunction(mutatingToken, &ERC20::totalSupply) == 0);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, mutatingToken, owner) == 0);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, mutatingToken) == 0);
  }

  SECTION("pair: rejected canonical false rolls back the token SSTORE and the reserves") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20MutatingFalsePair");
    Address mutatingToken = sdk.deployBytecode(initCode(mutatingFalseRuntime()));
    Address normalToken = sdk.deployContract<ERC20>(
      std::string("MutPairGood"), std::string("MPG"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address factory = sdk.deployContract<DEXV2Factory>(Address());
    Address owner = sdk.getChainOwnerAccount().address;

    sdk.callFunction(factory, &DEXV2Factory::createPair, mutatingToken, normalToken);
    Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, mutatingToken, normalToken);
    REQUIRE(pair != Address());

    REQUIRE_THROWS(sdk.callFunction(pair, &DEXV2Pair::skim, owner));
    const auto reserves = sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
    REQUIRE(std::get<0>(reserves) == 0);
    REQUIRE(std::get<1>(reserves) == 0);
    REQUIRE(sdk.callViewFunction(mutatingToken, &ERC20::totalSupply) == 0);
  }

  SECTION("router: rejected canonical false rolls back pair creation and the token SSTORE") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20MutatingFalseRouter");
    Address mutatingToken = sdk.deployBytecode(initCode(mutatingFalseRuntime()));
    Address normalToken = sdk.deployContract<ERC20>(
      std::string("MutRouterGood"), std::string("MRG"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address wrapped = sdk.deployContract<NativeWrapper>(
      std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
    Address factory = sdk.deployContract<DEXV2Factory>(Address());
    Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
    Address owner = sdk.getChainOwnerAccount().address;

    REQUIRE_THROWS(sdk.callFunction(
      router, &DEXV2Router02::addLiquidity,
      mutatingToken, normalToken, uint256_t("1000000000000000000"), uint256_t("1000000000000000000"),
      uint256_t(0), uint256_t(0), owner, futureDeadline()));
    REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::allPairsLength) == 0);
    REQUIRE(sdk.callViewFunction(mutatingToken, &ERC20::totalSupply) == 0);
  }

  SECTION("orderbook: rejected canonical false rolls back the ask and the token SSTORE") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20MutatingFalseOrderBook");
    Address mutatingToken = sdk.deployBytecode(initCode(mutatingFalseRuntime()));
    Address normalToken = sdk.deployContract<ERC20>(
      std::string("MutOBGood"), std::string("MOG"), uint8_t(18),
      uint256_t("1000000000000000000000"));
    Address orderBook = sdk.deployContract<OrderBook>(
      mutatingToken, std::string("A_Token"), uint8_t(18),
      normalToken, std::string("B_Token"), uint8_t(18));

    REQUIRE_THROWS(sdk.callFunction(
      orderBook, &OrderBook::addAskLimitOrder, uint256_t(1), uint256_t(10)));
    REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).size() == 0);
    REQUIRE(sdk.callViewFunction(mutatingToken, &ERC20::totalSupply) == 0);
  }
}

TEST_CASE(
  "Checked ERC20 result boundary discards simulation writes on canonical false",
  "[checked-erc20-simulation-discard]"
) {
  const uint256_t amount("500000000000000000");

  SECTION("simulation: rejected canonical false fails estimation and persists nothing") {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testCheckedERC20SimulationDiscard");
    Address mutatingToken = sdk.deployBytecode(initCode(mutatingFalseObservableBalanceRuntime()));
    Address wrapper = sdk.deployContract<ERC20Wrapper>();
    Address owner = sdk.getChainOwnerAccount().address;

    Bytes data = depositCalldata(mutatingToken, amount);
    Gas gas(10'000'000);
    // Same mutating canonical-false scenario as above, driven through the
    // simulation path (eth_estimateGas -> ContractHost::simulate). The checked
    // boundary must reject the decoded false so estimation fails, and the
    // simulated SSTORE(0, 1) and wrapper credit must be discarded.
    REQUIRE_THROWS(sdk.getState().estimateGas(
      EncodedCallMessage(owner, wrapper, gas, uint256_t(0), data)));
    REQUIRE(sdk.callViewFunction(mutatingToken, &ERC20::totalSupply) == 0);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getUserBalance, mutatingToken, owner) == 0);
    REQUIRE(sdk.callViewFunction(wrapper, &ERC20Wrapper::getContractBalance, mutatingToken) == 0);
  }
}
