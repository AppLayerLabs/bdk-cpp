/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/templates/erc721test.h"

#include "bytes/hex.h"
#include "core/storage.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace TERC721ReceiverCallbackIdentity {

namespace {

using SafeTransferFrom = void (ERC721::*)(const Address&, const Address&, const uint256_t&);
using SafeTransferFromData =
  void (ERC721::*)(const Address&, const Address&, const uint256_t&, const Bytes&);

template <typename Fn>
std::string captureFailure(Fn&& fn) {
  try {
    fn();
  } catch (const std::exception& error) {
    return std::string(error.what());
  } catch (...) {
    return std::string("non-std exception");
  }
  return std::string();
}

/// Init code that copies `runtime` to memory and returns it as deployed code.
/// The 12-byte prefix is: PUSH1 len, PUSH1 0x0c, PUSH1 0x00, CODECOPY,
/// PUSH1 len, PUSH1 0x00, RETURN.
Bytes deployCode(const Bytes& runtime) {
  Bytes code;
  code.push_back(0x60);
  code.push_back(static_cast<uint8_t>(runtime.size()));
  code.push_back(0x60);
  code.push_back(0x0c);
  code.push_back(0x60);
  code.push_back(0x00);
  code.push_back(0x39);
  code.push_back(0x60);
  code.push_back(static_cast<uint8_t>(runtime.size()));
  code.push_back(0x60);
  code.push_back(0x00);
  code.push_back(0xf3);
  code.insert(code.end(), runtime.begin(), runtime.end());
  return code;
}

/// Test-only EVM receiver, authored independently of the contract under test.
/// It copies its callback calldata to memory, prefixes it with the 32-byte
/// CALLER word, emits that as an unindexed LOG0, and returns the literal
/// IERC721Receiver magic value 0x150b7a02. The committed log exposes
/// msg.sender plus every callback argument (operator, from, tokenId and the
/// data offset/length/payload) exactly as the token contract encoded them.
Bytes plainReceiverRuntime() {
  return Hex::toBytes(
    "0x36600061020037"      // CALLDATASIZE PUSH1 0x00 PUSH2 0x0200 CALLDATACOPY
    "336101e052"            // CALLER PUSH2 0x01e0 MSTORE
    "366020016101e0a0"      // CALLDATASIZE PUSH1 0x20 ADD PUSH2 0x01e0 LOG0
    "63150b7a0260e01b"      // PUSH4 0x150b7a02 PUSH1 0xe0 SHL
    "60005260206000f3");    // PUSH1 0x00 MSTORE PUSH1 0x20 PUSH1 0x00 RETURN
}

/// Same capture, but returns a wrong magic value so the token contract must
/// reject the transfer and discard the callback log.
Bytes wrongMagicReceiverRuntime() {
  return Hex::toBytes(
    "0x36600061020037"
    "336101e052"
    "366020016101e0a0"
    "63deadbeef60e01b"
    "60005260206000f3");
}

/// Emits an empty log and then reverts explicitly.
Bytes revertReceiverRuntime() {
  return Hex::toBytes("0x60006000a060006000fd");
}

/// Nested-reentry receiver: while handling onERC721Received it CALLs the
/// token (msg.sender / CALLER) with transferFrom(receiver, 0x..dead, tokenId 0)
/// and then returns a wrong magic value. The nested transfer is authorized
/// because the receiver owns token 0 at that moment; the outer callback then
/// rejects, so the whole transaction must roll back the nested mutation too.
Bytes nestedReentryReceiverRuntime() {
  return Hex::toBytes(
    "0x6323b872dd60e01b600052"    // mem[0x00] = transferFrom(address,address,uint256) selector
    "30600452"                    // mem[0x04] = ADDRESS (the prior owner / caller)
    "73"                          // PUSH20 fixed destination 0x0000..dead
    "000000000000000000000000000000000000"
    "dead"
    "602452"                      // mem[0x24] = destination
    "6000604452"                  // mem[0x44] = tokenId 0
    "5a3360006000606460006000f150" // CALL(gas, CALLER, 0, 0x00, 0x64, 0x00, 0x00) ; POP
    "63deadbeef60e01b"            // PUSH4 0xdeadbeef PUSH1 0xe0 SHL
    "60005260206000f3");          // return wrong magic
}

std::vector<Event> receiverLogs(SDKTestSuite& sdk, const Hash& txHash, const Address& receiver) {
  std::vector<Event> out;
  for (const auto& event : sdk.getEvents(txHash)) {
    if (event.getAddress() == receiver && event.getTopics().empty()) out.push_back(event);
  }
  return out;
}

/// Parse the raw callback calldata captured by plainReceiverRuntime() and
/// assert every field the ERC-721 receiver callback must carry.
void requireCallbackLog(
  const Event& event, const Address& expectedMsgSender, const Address& expectedOperator,
  const Address& expectedFrom, uint64_t expectedTokenId, const Bytes& expectedData
) {
  const Bytes& data = event.getData();
  // ABI::Encoder::TypeEncoder<Bytes> emits the 32-byte length word followed by
  // at least one 32-byte padded data word, so an empty payload still occupies
  // 32 bytes of padding after the length word.
  const std::size_t padded =
    std::max<std::size_t>(32, ((expectedData.size() + 31) / 32) * 32);
  REQUIRE(data.size() == 32 + 4 + 128 + 32 + padded);

  // CALLER word is left-padded to 32 bytes; the token contract is the caller.
  Address msgSender;
  std::copy(data.begin() + 12, data.begin() + 32, msgSender.begin());
  REQUIRE(msgSender == expectedMsgSender);

  // Callback selector onERC721Received(address,address,uint256,bytes).
  REQUIRE(Bytes(data.begin() + 32, data.begin() + 36) == Hex::toBytes("0x150b7a02"));

  // operator argument.
  Address operatorAddress;
  std::copy(data.begin() + 48, data.begin() + 68, operatorAddress.begin());
  REQUIRE(operatorAddress == expectedOperator);

  // from argument (the prior owner validated by transfer_).
  Address from;
  std::copy(data.begin() + 80, data.begin() + 100, from.begin());
  REQUIRE(from == expectedFrom);

  // tokenId argument (small fixture IDs occupy the low byte only).
  for (std::size_t i = 100; i < 131; ++i) REQUIRE(data[i] == 0);
  REQUIRE(data[131] == static_cast<uint8_t>(expectedTokenId));

  // bytes data offset points at the 0x80 head boundary.
  for (std::size_t i = 132; i < 163; ++i) REQUIRE(data[i] == 0);
  REQUIRE(data[163] == 0x80);

  // bytes data length and payload.
  for (std::size_t i = 164; i < 195; ++i) REQUIRE(data[i] == 0);
  REQUIRE(data[195] == static_cast<uint8_t>(expectedData.size()));
  REQUIRE(Bytes(data.begin() + 196, data.begin() + 196 + expectedData.size()) == expectedData);
  for (std::size_t i = 196 + expectedData.size(); i < data.size(); ++i) REQUIRE(data[i] == 0);
}

} // namespace

TEST_CASE("ERC721 safeTransferFrom reports the initiating operator to the receiver",
          "[erc721-receiver-callback-identity]") {
  TestAccount tokenOperator = TestAccount::newRandomAccount();
  TestAccount approvedForAll = TestAccount::newRandomAccount();
  TestAccount stranger = TestAccount::newRandomAccount();

  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
    "testERC721ReceiverCallbackIdentity", {tokenOperator, approvedForAll, stranger});
  const Address erc721Address = sdk.deployContract<ERC721Test>(
    std::string("My Test NFT!"), std::string("NFT"), uint64_t(1000));
  const TestAccount& owner = sdk.getChainOwnerAccount();

  auto mintTo = [&](const Address& to) -> uint256_t {
    const uint64_t id = sdk.callViewFunction(erc721Address, &ERC721Test::tokenIdCounter);
    sdk.callFunction(erc721Address, &ERC721Test::mint, to);
    return uint256_t(id);
  };

  // A successful safe transfer must be included with a successful receipt, pay
  // the outer nonce exactly once, emit exactly one Transfer event, and deliver
  // the operator/prior owner/tokenId/data to the receiver callback.
  auto requireAccepted = [&](
    const TestAccount& caller, const Address& from, const Address& receiver,
    const uint256_t& tokenId, const Bytes& data, bool dataOverload, const Address& expectedOperator
  ) {
    const uint64_t nonceBefore = sdk.getNativeNonce(caller.address);
    std::optional<Hash> txHash;
    const std::string failure = captureFailure([&] {
      if (dataOverload) {
        txHash = sdk.callFunction(erc721Address, caller,
          static_cast<SafeTransferFromData>(&ERC721::safeTransferFrom),
          from, receiver, tokenId, data);
      } else {
        txHash = sdk.callFunction(erc721Address, caller,
          static_cast<SafeTransferFrom>(&ERC721::safeTransferFrom),
          from, receiver, tokenId);
      }
    });
    REQUIRE(failure.empty());
    REQUIRE(txHash.has_value());

    const auto receipt = sdk.getStorage().getTxAdditionalData(*txHash);
    REQUIRE(receipt.has_value());
    REQUIRE(receipt->succeeded);
    REQUIRE(receipt->gasUsed > decltype(receipt->gasUsed)(0));
    REQUIRE(sdk.getNativeNonce(caller.address) == nonceBefore + 1);

    const auto logs = receiverLogs(sdk, *txHash, receiver);
    REQUIRE(logs.size() == 1);
    requireCallbackLog(logs[0], erc721Address, expectedOperator, from,
                       static_cast<uint64_t>(tokenId), data);

    REQUIRE(sdk.getEventsEmittedByTx(*txHash, &ERC721Test::Transfer).size() == 1);
  };

  // A rejected safe transfer either never enters the chain (outer nonce
  // unchanged) or is included and fails (nonce settles exactly once, gas is
  // charged, and neither the Transfer event nor the receiver callback log is
  // published). Both outcomes are observed instead of being merged.
  auto requireRejected = [&](
    const TestAccount& caller, const Address& from, const Address& to,
    const uint256_t& tokenId, const Bytes& data, bool dataOverload
  ) {
    const uint64_t nonceBefore = sdk.getNativeNonce(caller.address);
    std::optional<Hash> txHash;
    const std::string failure = captureFailure([&] {
      if (dataOverload) {
        txHash = sdk.callFunction(erc721Address, caller,
          static_cast<SafeTransferFromData>(&ERC721::safeTransferFrom),
          from, to, tokenId, data);
      } else {
        txHash = sdk.callFunction(erc721Address, caller,
          static_cast<SafeTransferFrom>(&ERC721::safeTransferFrom),
          from, to, tokenId);
      }
    });
    if (!failure.empty()) {
      REQUIRE(sdk.getNativeNonce(caller.address) == nonceBefore);
      return;
    }
    REQUIRE(txHash.has_value());
    const auto receipt = sdk.getStorage().getTxAdditionalData(*txHash);
    REQUIRE(receipt.has_value());
    REQUIRE_FALSE(receipt->succeeded);
    REQUIRE(receipt->gasUsed > decltype(receipt->gasUsed)(0));
    REQUIRE(sdk.getNativeNonce(caller.address) == nonceBefore + 1);
    REQUIRE(sdk.getEvents(*txHash).empty());
  };

  SECTION("owner-initiated safeTransferFrom without data reports operator=owner and from=owner") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    requireAccepted(owner, owner.address, receiver, tokenId, Bytes(), false, owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == receiver);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 1);
  }

  SECTION("owner-initiated data overload with an empty payload uses the shared callback path") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    requireAccepted(owner, owner.address, receiver, tokenId, Bytes(), true, owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == receiver);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 1);
  }

  SECTION("token-approved operator reports itself as operator and the prior owner as from") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    sdk.callFunction(erc721Address, owner, &ERC721Test::approve, tokenOperator.address, tokenId);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) ==
            tokenOperator.address);
    requireAccepted(tokenOperator, owner.address, receiver, tokenId,
                    Hex::toBytes("0xdeadbeef"), true, tokenOperator.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == receiver);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) == Address());
  }

  SECTION("approved-for-all operator reports itself as operator and the prior owner as from") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    sdk.callFunction(erc721Address, owner, &ERC721Test::setApprovalForAll,
                     approvedForAll.address, true);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::isApprovedForAll,
                                 owner.address, approvedForAll.address));
    requireAccepted(approvedForAll, owner.address, receiver, tokenId, Bytes(), false,
                    approvedForAll.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == receiver);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) == Address());
  }

  SECTION("receiver returning the wrong magic value is rejected and publishes nothing") {
    const Address receiver = sdk.deployBytecode(deployCode(wrongMagicReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    requireRejected(owner, owner.address, receiver, tokenId, Bytes(), true);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) == Address());
  }

  SECTION("explicitly reverting receiver is rejected, discards its log and rolls back") {
    const Address receiver = sdk.deployBytecode(deployCode(revertReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    requireRejected(owner, owner.address, receiver, tokenId, Bytes(), false);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) == Address());
  }

  SECTION("nested receiver reentry is rolled back together with the outer rejection") {
    const Address receiver = sdk.deployBytecode(deployCode(nestedReentryReceiverRuntime()));
    // Token 0 is minted to the receiver so the nested transferFrom is authorized;
    // token 1 is the outer token transferred to the receiver.
    const uint256_t receiverToken = mintTo(receiver);
    const uint256_t transferredToken = mintTo(owner.address);
    REQUIRE(receiverToken == 0);
    REQUIRE(transferredToken == 1);
    requireRejected(owner, owner.address, receiver, transferredToken, Bytes(), false);
    // Outer rollback must also undo the nested transfer of receiverToken.
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, transferredToken) ==
            owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, receiverToken) == receiver);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, transferredToken) ==
            Address());
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, receiverToken) ==
            Address());
  }

  SECTION("unauthorized operator cannot move an approved token") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    // The token really is approved to a distinct operator, so the rejection
    // below proves an unauthorized third party cannot spend that approval and
    // that the approval itself survives the rejected call.
    sdk.callFunction(erc721Address, owner, &ERC721Test::approve, tokenOperator.address, tokenId);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) ==
            tokenOperator.address);
    requireRejected(stranger, owner.address, receiver, tokenId, Bytes(), true);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) ==
            tokenOperator.address);
  }

  SECTION("wrong supplied from is rejected") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    requireRejected(owner, stranger.address, receiver, tokenId, Bytes(), false);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 1);
  }

  SECTION("nonexistent token is rejected") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    requireRejected(owner, owner.address, receiver, uint256_t(424242), Bytes(), false);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 0);
  }

  SECTION("zero destination is rejected") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    requireRejected(owner, owner.address, Address(), tokenId, Bytes(), true);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 1);
  }

  SECTION("EOA destination is transferred without a receiver callback") {
    const uint256_t tokenId = mintTo(owner.address);
    std::optional<Hash> txHash;
    const std::string failure = captureFailure([&] {
      txHash = sdk.callFunction(erc721Address, owner,
        static_cast<SafeTransferFromData>(&ERC721::safeTransferFrom),
        owner.address, stranger.address, tokenId, Bytes{0x01});
    });
    REQUIRE(failure.empty());
    REQUIRE(txHash.has_value());
    const auto receipt = sdk.getStorage().getTxAdditionalData(*txHash);
    REQUIRE(receipt.has_value());
    REQUIRE(receipt->succeeded);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == stranger.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, stranger.address) == 1);
    // Only the ERC-721 Transfer event; no receiver log was emitted.
    REQUIRE(sdk.getEvents(*txHash).size() == 1);
    REQUIRE(sdk.getEventsEmittedByTx(*txHash, &ERC721Test::Transfer).size() == 1);
  }

  SECTION("ordinary transferFrom never invokes the receiver callback") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    std::optional<Hash> txHash;
    const std::string failure = captureFailure([&] {
      txHash = sdk.callFunction(erc721Address, owner, &ERC721::transferFrom,
                                owner.address, receiver, tokenId);
    });
    REQUIRE(failure.empty());
    REQUIRE(txHash.has_value());
    const auto receipt = sdk.getStorage().getTxAdditionalData(*txHash);
    REQUIRE(receipt.has_value());
    REQUIRE(receipt->succeeded);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == receiver);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 1);
    REQUIRE(sdk.getEvents(*txHash).size() == 1);
    REQUIRE(sdk.getEventsEmittedByTx(*txHash, &ERC721Test::Transfer).size() == 1);
  }
}

TEST_CASE("ERC721 safeTransferFrom preserves a pre-existing token approval across rejected transfers",
          "[erc721-receiver-callback-identity][erc721-receiver-callback-identity-approval-rollback]") {
  TestAccount tokenOperator = TestAccount::newRandomAccount();
  TestAccount stranger = TestAccount::newRandomAccount();

  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
    "testERC721ReceiverCallbackApprovalRollback", {tokenOperator, stranger});
  const Address erc721Address = sdk.deployContract<ERC721Test>(
    std::string("My Test NFT!"), std::string("NFT"), uint64_t(1000));
  const TestAccount& owner = sdk.getChainOwnerAccount();

  auto mintTo = [&](const Address& to) -> uint256_t {
    const uint64_t id = sdk.callViewFunction(erc721Address, &ERC721Test::tokenIdCounter);
    sdk.callFunction(erc721Address, &ERC721Test::mint, to);
    return uint256_t(id);
  };

  // Establish a non-zero token approval and prove it is observable before the
  // rejected transfer, so the post-rejection equality assertion is meaningful
  // instead of comparing two never-set zero values.
  auto approveDistinctOperator = [&](const uint256_t& tokenId) {
    REQUIRE(tokenOperator.address != owner.address);
    REQUIRE(tokenOperator.address != stranger.address);
    sdk.callFunction(erc721Address, owner, &ERC721Test::approve,
                     tokenOperator.address, tokenId);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) ==
            tokenOperator.address);
  };

  // A rejected safe transfer must not clear the pre-existing approval, move the
  // token, publish a Transfer event or emit a receiver log. Pre-inclusion
  // rejection (nonce unchanged) and included failure (failed receipt, gas
  // charged, nonce settled once) are distinguished rather than merged.
  auto requireRejectedPreservingApproval = [&](
    const TestAccount& caller, const Address& from, const Address& to,
    const uint256_t& tokenId, const Bytes& data, bool dataOverload
  ) {
    const uint64_t nonceBefore = sdk.getNativeNonce(caller.address);
    std::optional<Hash> txHash;
    const std::string failure = captureFailure([&] {
      if (dataOverload) {
        txHash = sdk.callFunction(erc721Address, caller,
          static_cast<SafeTransferFromData>(&ERC721::safeTransferFrom),
          from, to, tokenId, data);
      } else {
        txHash = sdk.callFunction(erc721Address, caller,
          static_cast<SafeTransferFrom>(&ERC721::safeTransferFrom),
          from, to, tokenId);
      }
    });
    if (!failure.empty()) {
      REQUIRE(sdk.getNativeNonce(caller.address) == nonceBefore);
      return;
    }
    REQUIRE(txHash.has_value());
    const auto receipt = sdk.getStorage().getTxAdditionalData(*txHash);
    REQUIRE(receipt.has_value());
    REQUIRE_FALSE(receipt->succeeded);
    REQUIRE(receipt->gasUsed > decltype(receipt->gasUsed)(0));
    REQUIRE(sdk.getNativeNonce(caller.address) == nonceBefore + 1);
    REQUIRE(sdk.getEvents(*txHash).empty());
    REQUIRE(receiverLogs(sdk, *txHash, to).empty());
  };

  SECTION("wrong magic receiver rejection keeps the pre-set token approval") {
    const Address receiver = sdk.deployBytecode(deployCode(wrongMagicReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    approveDistinctOperator(tokenId);
    requireRejectedPreservingApproval(owner, owner.address, receiver, tokenId, Bytes(), true);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) ==
            tokenOperator.address);
  }

  SECTION("explicit revert receiver rejection keeps the pre-set token approval") {
    const Address receiver = sdk.deployBytecode(deployCode(revertReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    approveDistinctOperator(tokenId);
    requireRejectedPreservingApproval(owner, owner.address, receiver, tokenId, Bytes(), false);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) ==
            tokenOperator.address);
  }

  SECTION("unauthorized third party cannot move an approved token and the approval survives") {
    const Address receiver = sdk.deployBytecode(deployCode(plainReceiverRuntime()));
    const uint256_t tokenId = mintTo(owner.address);
    approveDistinctOperator(tokenId);
    requireRejectedPreservingApproval(stranger, owner.address, receiver, tokenId, Bytes(), true);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, tokenId) == owner.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner.address) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, receiver) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, tokenId) ==
            tokenOperator.address);
  }
}

} // namespace TERC721ReceiverCallbackIdentity
