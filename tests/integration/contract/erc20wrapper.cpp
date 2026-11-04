/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/templates/erc20wrapper.h" // erc20.h

#include "../../sdktestsuite.hpp"

namespace {
  // Prefix init code that installs `runtime` verbatim and returns it.
  Bytes initCode(const Bytes& runtime) {
    const uint8_t n = static_cast<uint8_t>(runtime.size());
    Bytes code{0x60, n, 0x60, 0x0c, 0x60, 0x00, 0x39, 0x60, n, 0x60, 0x00, 0xf3};
    code.insert(code.end(), runtime.begin(), runtime.end());
    return code;
  }

  // Runtime that ignores calldata and returns a single 32-byte word 0 or 1.
  Bytes boolRuntime(const bool value) {
    if (value) {
      return Bytes{0x60, 0x01, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3};
    }
    return Bytes{0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3};
  }

  // Runtime that returns 31 bytes (short word) of zeroes.
  Bytes shortRuntime() {
    return Bytes{0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x1f, 0x60, 0x00, 0xf3};
  }

  // Runtime that reverts with empty reason.
  Bytes revertRuntime() {
    return Bytes{0x60, 0x00, 0x60, 0x00, 0xfd};
  }

  // balanceOf() (calldata size 36) returns SLOAD(0). transferFrom() (calldata
  // size 100) returns canonical true but only increases SLOAD(0) by value - 1,
  // so the reserve movement observed by the wrapper is short by exactly one wei.
  // This makes a deposit credit a claim that the reserve does not back.
  Bytes shortDepositRuntime() {
    return Bytes{
      0x36, 0x60, 0x24, 0x14, 0x60, 0x18, 0x57,
      0x36, 0x60, 0x64, 0x14, 0x60, 0x24, 0x57,
      0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x00, 0x54,
      0x60, 0x44, 0x35,
      0x60, 0x01, 0x90, 0x03,
      0x01,
      0x60, 0x00, 0x55,
      0x60, 0x01, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3
    };
  }

  // balanceOf() (calldata size 36) returns SLOAD(0). transferFrom() (calldata
  // size 100) increases SLOAD(0) by the full value and returns canonical true.
  // transfer() (calldata size 68) returns canonical true but does not move
  // SLOAD(0), so a payout observes a short reserve movement while the token
  // reports success.
  Bytes shortTransferRuntime() {
    return Bytes{
      0x36, 0x60, 0x24, 0x14, 0x60, 0x1f, 0x57,
      0x36, 0x60, 0x64, 0x14, 0x60, 0x2b, 0x57,
      0x36, 0x60, 0x44, 0x14, 0x60, 0x40, 0x57,
      0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x00, 0x54,
      0x60, 0x44, 0x35,
      0x01,
      0x60, 0x00, 0x55,
      0x60, 0x01, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x01, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3
    };
  }

  // balanceOf() returns SLOAD(0). transferFrom() increases SLOAD(0) by the full
  // value and returns canonical true. transfer() falls through to canonical
  // false, so a payout is rejected after the wrapper prepared it (selective
  // false). Used to prove the claim decrement cannot escape rollback.
  Bytes depositThenFalseTransferRuntime() {
    return Bytes{
      0x36, 0x60, 0x24, 0x14, 0x60, 0x18, 0x57,
      0x36, 0x60, 0x64, 0x14, 0x60, 0x24, 0x57,
      0x60, 0x00, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
      0x5b,
      0x60, 0x00, 0x54,
      0x60, 0x44, 0x35,
      0x01,
      0x60, 0x00, 0x55,
      0x60, 0x01, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3
    };
  }

  // The SDK's gas estimation wraps contract exceptions thrown during the
  // preflight simulation as "Internal error: <reason>". Assert the contained
  // reason (together with the unchanged state asserted by each caller) instead
  // of an exact top-level message that depends on that wrapper.
  template <typename Fn>
  std::string preflightRejection(Fn&& fn) {
    try {
      fn();
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
    FAIL("expected the call to be rejected before inclusion");
    return std::string();
  }

  bool rejectionReasonIs(const std::string& message, const char* reason) {
    return message.find(reason) != std::string::npos;
  }
}

namespace TERC20Wrapper {
  TEST_CASE("ERC20Wrapper Class", "[integration][contract][erc20wrapper][exact-reserve-accounting]") {
    SECTION("ERC20Wrapper creation") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC20WrapperCreation");
      Address erc20 = sdk.deployContract<ERC20>(
        std::string("TestToken"), std::string("TST"), uint8_t(18), uint256_t("1000000000000000000")
      );
      Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      for (const auto& [name, address] : sdk.getState().getCppContracts()) {
        if (name == "ERC20") REQUIRE(address == erc20);
        if (name == "ERC20Wrapper") REQUIRE(address == erc20Wrapper);
      }
    }

    SECTION("ERC20Wrapper deposit() and withdraw() exact-remaining boundary") {
      TestAccount randomAcc = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC20WrapperDepositAndWithdraw", {randomAcc});
      Address erc20 = sdk.deployContract<ERC20>(
        std::string("TestToken"), std::string("TST"), uint8_t(18), uint256_t("1000000000000000000")
      );
      Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      Address owner = sdk.getChainOwnerAccount().address;
      for (const auto& [name, address] : sdk.getState().getCppContracts()) {
        if (name == "ERC20") REQUIRE(address == erc20);
        if (name == "ERC20Wrapper") REQUIRE(address == erc20Wrapper);
      }

      // A deposit without allowance is rejected before any claim or reserve movement.
      uint256_t allowance = sdk.callViewFunction(erc20, &ERC20::allowance, owner, erc20Wrapper);
      REQUIRE(allowance == 0);
      const auto noAllowanceLogs = sdk.getEvents(0, sdk.getState().getHeight(), erc20, {});
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, erc20, uint256_t("500000000000000000")));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == 0);
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::allowance, owner, erc20Wrapper) == 0);
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), erc20, {}).size() == noAllowanceLogs.size());

      // Deposit 0.5 TST and require the included transaction to have succeeded.
      sdk.callFunction(erc20, &ERC20::approve, erc20Wrapper, uint256_t("500000000000000000"));
      Hash depositTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, erc20, uint256_t("500000000000000000"));
      auto depositReceipt = sdk.getStorage().getTxAdditionalData(depositTx);
      REQUIRE(depositReceipt.has_value());
      REQUIRE(depositReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t("500000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t("500000000000000000"));

      // Partial withdraw 0.25 TST.
      sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, erc20, uint256_t("250000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t("250000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t("250000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, owner) == uint256_t("750000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, erc20Wrapper) == uint256_t("250000000000000000"));

      // The exact remaining claim must be included and settle exactly (the
      // baseline rejected this because it compared `claim <= value`).
      Hash exactWithdrawTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, erc20, uint256_t("250000000000000000"));
      auto exactWithdrawReceipt = sdk.getStorage().getTxAdditionalData(exactWithdrawTx);
      REQUIRE(exactWithdrawReceipt.has_value());
      REQUIRE(exactWithdrawReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == 0);
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, owner) == uint256_t("1000000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, erc20Wrapper) == 0);

      // Repeating the payout at exact equality is rejected with no state change.
      const auto repeatLogs = sdk.getEvents(0, sdk.getState().getHeight(), erc20, {});
      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, erc20, uint256_t("250000000000000000"));
        }),
        "ERC20Wrapper: Not enough balance"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == 0);
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), erc20, {}).size() == repeatLogs.size());

      // A zero-value payout on an existing zero claim is accepted (the baseline
      // rejected it because it compared `claim <= value`).
      Hash zeroWithdrawTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, erc20, uint256_t(0));
      auto zeroWithdrawReceipt = sdk.getStorage().getTxAdditionalData(zeroWithdrawTx);
      REQUIRE(zeroWithdrawReceipt.has_value());
      REQUIRE(zeroWithdrawReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == 0);

      // Coverage for an unknown token and an unknown user.
      Address randomToken(Utils::randBytes(20));
      Address randomUser(Utils::randBytes(20));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, randomUser) == 0);
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, randomToken, uint256_t("250000000000000000")));
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, randomAcc, &ERC20Wrapper::withdraw, erc20, uint256_t("250000000000000000")));
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, erc20, uint256_t("250000000000000000")));
    }

    SECTION("ERC20Wrapper transferTo() exact-remaining boundary") {
      TestAccount randomAcc = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC20WrapperTransferTo", {randomAcc});
      Address erc20 = sdk.deployContract<ERC20>(
        std::string("TestToken"), std::string("TST"), uint8_t(18), uint256_t("1000000000000000000")
      );
      Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      Address owner = sdk.getChainOwnerAccount().address;
      Address dest(Utils::randBytes(20));
      for (const auto& [name, address] : sdk.getState().getCppContracts()) {
        if (name == "ERC20") REQUIRE(address == erc20);
        if (name == "ERC20Wrapper") REQUIRE(address == erc20Wrapper);
      }

      // A deposit without allowance is rejected before any claim or reserve movement.
      uint256_t allowance = sdk.callViewFunction(erc20, &ERC20::allowance, owner, erc20Wrapper);
      REQUIRE(allowance == 0);
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, erc20, uint256_t("500000000000000000")));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == 0);

      // Deposit 0.5 TST.
      sdk.callFunction(erc20, &ERC20::approve, erc20Wrapper, uint256_t("500000000000000000"));
      Hash depositTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, erc20, uint256_t("500000000000000000"));
      auto depositReceipt = sdk.getStorage().getTxAdditionalData(depositTx);
      REQUIRE(depositReceipt.has_value());
      REQUIRE(depositReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t("500000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t("500000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, dest) == 0);

      // Partial transfer 0.25 TST to "dest".
      sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, erc20, dest, uint256_t("250000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t("250000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t("250000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, dest) == uint256_t("250000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, erc20Wrapper) == uint256_t("250000000000000000"));

      // The exact remaining claim must be included and delivered exactly.
      Hash exactTransferTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, erc20, dest, uint256_t("250000000000000000"));
      auto exactTransferReceipt = sdk.getStorage().getTxAdditionalData(exactTransferTx);
      REQUIRE(exactTransferReceipt.has_value());
      REQUIRE(exactTransferReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == 0);
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, dest) == uint256_t("500000000000000000"));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, erc20Wrapper) == 0);

      // Repeating the payout at exact equality is rejected with no state change.
      const auto repeatLogs = sdk.getEvents(0, sdk.getState().getHeight(), erc20, {});
      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, erc20, dest, uint256_t("250000000000000000"));
        }),
        "ERC20Wrapper: Not enough balance"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == 0);
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, dest) == uint256_t("500000000000000000"));
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), erc20, {}).size() == repeatLogs.size());

      // A zero-value payout on an existing zero claim is accepted.
      Hash zeroTransferTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, erc20, dest, uint256_t(0));
      auto zeroTransferReceipt = sdk.getStorage().getTxAdditionalData(zeroTransferTx);
      REQUIRE(zeroTransferReceipt.has_value());
      REQUIRE(zeroTransferReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, dest) == uint256_t("500000000000000000"));

      // Coverage for an unknown token and an unknown user.
      Address randomToken(Utils::randBytes(20));
      Address randomUser(Utils::randBytes(20));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, randomUser) == 0);
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, randomToken, dest, uint256_t("250000000000000000")));
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, randomAcc, &ERC20Wrapper::transferTo, erc20, dest, uint256_t("250000000000000000")));
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, erc20, dest, uint256_t("250000000000000000")));
    }

    SECTION("ERC20Wrapper reserves cover every claim across zero, partial, exact and excess operations") {
      TestAccount user2 = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC20WrapperReserveCoverage", {user2});
      Address erc20 = sdk.deployContract<ERC20>(
        std::string("TestToken"), std::string("TST"), uint8_t(18), uint256_t(1000)
      );
      Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      Address owner = sdk.getChainOwnerAccount().address;
      Address dest(Utils::randBytes(20));

      sdk.callFunction(erc20, &ERC20::transfer, user2.address, uint256_t(200));
      sdk.callFunction(erc20, user2, &ERC20::approve, erc20Wrapper, uint256_t(200));

      // Zero deposit: no claim and no reserve movement.
      Hash zeroDepositTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, erc20, uint256_t(0));
      auto zeroDepositReceipt = sdk.getStorage().getTxAdditionalData(zeroDepositTx);
      REQUIRE(zeroDepositReceipt.has_value());
      REQUIRE(zeroDepositReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == 0);

      // Partial deposit by the owner.
      sdk.callFunction(erc20, &ERC20::approve, erc20Wrapper, uint256_t(200));
      Hash ownerDepositTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, erc20, uint256_t(100));
      auto ownerDepositReceipt = sdk.getStorage().getTxAdditionalData(ownerDepositTx);
      REQUIRE(ownerDepositReceipt.has_value());
      REQUIRE(ownerDepositReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t(100));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t(100));

      // Second user deposits into the same reserve.
      Hash user2DepositTx = sdk.callFunction(erc20Wrapper, user2, &ERC20Wrapper::deposit, erc20, uint256_t(100));
      auto user2DepositReceipt = sdk.getStorage().getTxAdditionalData(user2DepositTx);
      REQUIRE(user2DepositReceipt.has_value());
      REQUIRE(user2DepositReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, user2.address) == uint256_t(100));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t(200));
      REQUIRE(
        sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) ==
        sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) +
        sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, user2.address)
      );

      // Excess withdraw is rejected without touching claims, reserve or logs.
      const auto excessWithdrawLogs = sdk.getEvents(0, sdk.getState().getHeight(), erc20, {});
      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, erc20, uint256_t(101));
        }),
        "ERC20Wrapper: Not enough balance"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t(100));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t(200));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, user2.address) == uint256_t(100));
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), erc20, {}).size() == excessWithdrawLogs.size());

      // Excess transferTo is rejected without delivery or claim movement.
      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, erc20, dest, uint256_t(101));
        }),
        "ERC20Wrapper: Not enough balance"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t(100));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t(200));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, dest) == 0);

      // Excess deposit (allowance lower than the requested value) is rejected
      // and the allowance, claim and reserve are unchanged.
      sdk.callFunction(erc20, &ERC20::approve, erc20Wrapper, uint256_t(50));
      const auto excessDepositLogs = sdk.getEvents(0, sdk.getState().getHeight(), erc20, {});
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, erc20, uint256_t(51)));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::allowance, owner, erc20Wrapper) == uint256_t(50));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t(100));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t(200));
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), erc20, {}).size() == excessDepositLogs.size());

      // Partial withdraw and partial transferTo.
      sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, erc20, uint256_t(40));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t(60));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t(160));
      sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, erc20, dest, uint256_t(30));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == uint256_t(30));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t(130));
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, dest) == uint256_t(30));

      // Exact withdraw of the remaining owner claim.
      Hash exactOwnerTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, erc20, uint256_t(30));
      auto exactOwnerReceipt = sdk.getStorage().getTxAdditionalData(exactOwnerTx);
      REQUIRE(exactOwnerReceipt.has_value());
      REQUIRE(exactOwnerReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == uint256_t(100));

      // The reserve still covers the sum of every remaining claim.
      REQUIRE(
        sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) ==
        sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner) +
        sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, user2.address)
      );
      REQUIRE(
        sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) >=
        sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, user2.address)
      );

      // The second user can still exit its own untouched claim.
      Hash user2ExitTx = sdk.callFunction(erc20Wrapper, user2, &ERC20Wrapper::withdraw, erc20, uint256_t(100));
      auto user2ExitReceipt = sdk.getStorage().getTxAdditionalData(user2ExitTx);
      REQUIRE(user2ExitReceipt.has_value());
      REQUIRE(user2ExitReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, user2.address) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, erc20) == 0);
      REQUIRE(sdk.callViewFunction(erc20, &ERC20::balanceOf, user2.address) == uint256_t(200));
    }

    SECTION("ERC20Wrapper rejects false, short and reverting token results without state changes") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC20WrapperTokenResultBoundaries");
      Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      Address owner = sdk.getChainOwnerAccount().address;
      const uint256_t amount(500);

      Address falseToken = sdk.deployBytecode(initCode(boolRuntime(false)));
      Address shortToken = sdk.deployBytecode(initCode(shortRuntime()));
      Address revertToken = sdk.deployBytecode(initCode(revertRuntime()));

      // Canonical false from transferFrom is rejected by the checked boundary.
      const auto falseLogs = sdk.getEvents(0, sdk.getState().getHeight(), falseToken, {});
      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, falseToken, amount);
        }),
        "Contract call returned false"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, falseToken, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, falseToken) == 0);
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), falseToken, {}).size() == falseLogs.size());

      // Short returndata is rejected before any credit.
      const auto shortLogs = sdk.getEvents(0, sdk.getState().getHeight(), shortToken, {});
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, shortToken, amount));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, shortToken, owner) == 0);
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), shortToken, {}).size() == shortLogs.size());

      // Reverting returndata is rejected before any credit.
      const auto revertLogs = sdk.getEvents(0, sdk.getState().getHeight(), revertToken, {});
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, revertToken, amount));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, revertToken, owner) == 0);
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), revertToken, {}).size() == revertLogs.size());
    }

    SECTION("ERC20Wrapper selective-false payout rolls back claims and reserves") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC20WrapperSelectiveFalseRollback");
      Address token = sdk.deployBytecode(initCode(depositThenFalseTransferRuntime()));
      Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      Address owner = sdk.getChainOwnerAccount().address;
      Address dest(Utils::randBytes(20));
      const uint256_t amount(100);

      Hash depositTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, token, amount);
      auto depositReceipt = sdk.getStorage().getTxAdditionalData(depositTx);
      REQUIRE(depositReceipt.has_value());
      REQUIRE(depositReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, token, owner) == amount);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, token) == amount);

      // transfer() returns canonical false; the prepared claim decrement must not
      // survive the rejected payout.
      const auto withdrawLogs = sdk.getEvents(0, sdk.getState().getHeight(), token, {});
      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, token, uint256_t(50));
        }),
        "Contract call returned false"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, token, owner) == amount);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, token) == amount);
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), token, {}).size() == withdrawLogs.size());

      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, token, dest, uint256_t(50));
        }),
        "Contract call returned false"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, token, owner) == amount);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, token) == amount);
    }

    SECTION("ERC20Wrapper short transferFrom deposit is rejected before the credit") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC20WrapperShortDeposit");
      Address token = sdk.deployBytecode(initCode(shortDepositRuntime()));
      Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      Address owner = sdk.getChainOwnerAccount().address;
      const uint256_t amount(100);

      // transferFrom reports success but only moves value - 1 wei. The baseline
      // credited the full claim; the fix rejects the short observed movement.
      const auto logs = sdk.getEvents(0, sdk.getState().getHeight(), token, {});
      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, token, amount);
        }),
        "ERC20Wrapper: Reserve movement does not match deposit amount"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, token, owner) == 0);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, token) == 0);
      REQUIRE(sdk.getEvents(0, sdk.getState().getHeight(), token, {}).size() == logs.size());
    }

    SECTION("ERC20Wrapper short transfer payout is rejected and rolls back the claim") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC20WrapperShortTransfer");
      Address token = sdk.deployBytecode(initCode(shortTransferRuntime()));
      Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      Address owner = sdk.getChainOwnerAccount().address;
      Address dest(Utils::randBytes(20));
      const uint256_t amount(100);

      Hash depositTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, token, amount);
      auto depositReceipt = sdk.getStorage().getTxAdditionalData(depositTx);
      REQUIRE(depositReceipt.has_value());
      REQUIRE(depositReceipt->succeeded);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, token, owner) == amount);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, token) == amount);

      // transfer() reports success but does not reduce the reserve. The baseline
      // debited the claim and delivered nothing; the fix rejects the payout.
      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::withdraw, token, uint256_t(50));
        }),
        "ERC20Wrapper: Reserve movement does not match withdraw amount"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, token, owner) == amount);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, token) == amount);

      REQUIRE(rejectionReasonIs(
        preflightRejection([&] {
          sdk.callFunction(erc20Wrapper, &ERC20Wrapper::transferTo, token, dest, uint256_t(50));
        }),
        "ERC20Wrapper: Reserve movement does not match transfer amount"
      ));
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, token, owner) == amount);
      REQUIRE(sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, token) == amount);
    }

    SECTION("ERC20Wrapper pooled reserve covers every user claim under short transfers") {
      TestAccount user2 = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC20WrapperPooledShortDeposit", {user2});
      Address token = sdk.deployBytecode(initCode(shortDepositRuntime()));
      Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      Address owner = sdk.getChainOwnerAccount().address;
      const uint256_t amount(100);

      // Both users attempt a deposit into the same token. The baseline credited
      // both claims while the pooled reserve grew by less than the sum.
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, token, amount));
      REQUIRE_THROWS(sdk.callFunction(erc20Wrapper, user2, &ERC20Wrapper::deposit, token, amount));

      const uint256_t ownerClaim = sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, token, owner);
      const uint256_t user2Claim = sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getUserBalance, token, user2.address);
      const uint256_t reserve = sdk.callViewFunction(erc20Wrapper, &ERC20Wrapper::getContractBalance, token);
      REQUIRE(ownerClaim == 0);
      REQUIRE(user2Claim == 0);
      REQUIRE(reserve == 0);
      REQUIRE(reserve >= ownerClaim + user2Claim);
    }
  }

  TEST_CASE(
    "ERC20Wrapper estimateGas discards SafeUnorderedMap iterator mutations",
    "[integration][contract][erc20wrapper][safeunorderedmap-host-regression][exact-reserve-accounting]"
  ) {
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testERC20WrapperSafeUnorderedMapSimulationRollback"
    );
    const Address erc20 = sdk.deployContract<ERC20>(
      std::string("TestToken"), std::string("TST"), uint8_t(18), uint256_t(1'000)
    );
    const Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
    const Address owner = sdk.getChainOwnerAccount().address;

    sdk.callFunction(erc20, &ERC20::approve, erc20Wrapper, uint256_t(500));
    sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, erc20, uint256_t(500));
    REQUIRE(sdk.callViewFunction(
      erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner
    ) == uint256_t(500));

    ERC20Wrapper::registerContract();
    const Functor withdrawFunctor = ABI::FunctorEncoder::encode<Address, uint256_t>(
      ContractReflectionInterface::getFunctionName(&ERC20Wrapper::withdraw)
    );
    Bytes callData;
    Utils::appendBytes(callData, UintConv::uint32ToBytes(withdrawFunctor.value));
    Utils::appendBytes(callData, ABI::Encoder::encodeData(erc20, uint256_t(100)));
    Gas gas(1'000'000'000);

    REQUIRE_NOTHROW(sdk.getState().estimateGas(
      EncodedCallMessage(owner, erc20Wrapper, gas, uint256_t(0), callData)
    ));

    REQUIRE(sdk.callViewFunction(
      erc20Wrapper, &ERC20Wrapper::getUserBalance, erc20, owner
    ) == uint256_t(500));
    REQUIRE(sdk.callViewFunction(
      erc20, &ERC20::balanceOf, erc20Wrapper
    ) == uint256_t(500));
  }
}
