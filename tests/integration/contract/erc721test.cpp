/*
  Copyright (c) [2023-2024] [AppLayer Developers]
  This software is distributed under the MIT License.
  See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/templates/erc721test.h"

#include "bytes/hex.h"
#include "SQLiteCpp/Exception.h"

#include "../../sdktestsuite.hpp"

namespace TERC721Test {
  namespace {
    template <typename Fn>
    std::string captureFailure(Fn&& fn) {
      try {
        fn();
      } catch (const std::exception& error) {
        return std::string(error.what());
      } catch (...) {
        // Never let a non-std exception escape the oracle: an escape would abort
        // the section instead of producing a discriminating failure.
        return std::string("non-std exception");
      }
      return std::string();
    }

    bool isNoncanonical(const std::string& reason) {
      return reason.find("noncanonical") != std::string::npos;
    }

    // A refused snapshot makes the node replay its blocks, which rebuilds the
    // same state, so the state alone does not show that loading worked.
    void requireSnapshotLoaded(const SDKTestSuite& sdk, uint64_t savedHeight) {
      const auto& selection = sdk.getSnapshotSelection();
      REQUIRE(selection.selected);
      REQUIRE(static_cast<int>(selection.source) == 3); // CANONICAL
      REQUIRE(selection.height == savedHeight);
    }

    template <typename Operation> auto observeSqlite(const char* operation, Operation&& run) {
      try {
        return run();
      } catch (const SQLite::Exception& error) {
        UNSCOPED_INFO(operation << " returned SQLite " << error.getErrorCode()
                      << '/' << error.getExtendedErrorCode());
        throw;
      }
    }
  }

  TEST_CASE("ABI scalar canonicality rejects malformed raw calldata", "[abi-scalar-dispatch]") {
    // Raw selectors followed by independently authored literal words. These
    // literals are not produced by BDK's encoder.
    // setApprovalForAll(address,bool) = 0xa22cb465
    // supportsInterface(bytes4)       = 0x01ffc9a7
    const Bytes canonicalOperatorWord = Hex::toBytes(
      "0000000000000000000000001111111111111111111111111111111111111111");
    const Bytes canonicalBoolTrueWord = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001");
    const Bytes malformedBoolTwoWord = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000002");
    const Bytes malformedBoolHighBitWord = Hex::toBytes(
      "8000000000000000000000000000000000000000000000000000000000000000");
    const Bytes malformedAddressWord = Hex::toBytes(
      "0100000000000000000000001111111111111111111111111111111111111111");

    auto makeCalldata = [](const char* selector, const Bytes& word) {
      Bytes calldata = Hex::toBytes(selector);
      calldata.insert(calldata.end(), word.begin(), word.end());
      return calldata;
    };
    // setApprovalForAll takes (address operator, bool approved); place each
    // malformed literal in its real argument slot and keep the other word
    // canonical so the rejection is attributable to the scalar under test.
    auto makeApprovalCalldata = [](const Bytes& operatorWord, const Bytes& boolWord) {
      Bytes calldata = Hex::toBytes("0xa22cb465");
      calldata.insert(calldata.end(), operatorWord.begin(), operatorWord.end());
      calldata.insert(calldata.end(), boolWord.begin(), boolWord.end());
      return calldata;
    };
    const Bytes malformedBoolCalldata =
      makeApprovalCalldata(canonicalOperatorWord, malformedBoolTwoWord);
    const Bytes malformedBoolHighBitCalldata =
      makeApprovalCalldata(canonicalOperatorWord, malformedBoolHighBitWord);
    const Bytes malformedAddressCalldata =
      makeApprovalCalldata(malformedAddressWord, canonicalBoolTrueWord);

    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721AbiScalarDispatch");
    auto erc721Address = sdk.deployContract<ERC721Test>(
      std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
    const Address owner = sdk.getChainOwnerAccount().address;
    const Address operatorAddress(Hex::toBytes("0x1111111111111111111111111111111111111111"));
    const uint64_t nonceBefore = sdk.getNativeNonce(owner);

    // Canonical control calldata: operator word followed by bool true.
    Bytes canonicalApprovalCalldata = Hex::toBytes("0xa22cb465");
    canonicalApprovalCalldata.insert(canonicalApprovalCalldata.end(),
      canonicalOperatorWord.begin(), canonicalOperatorWord.end());
    canonicalApprovalCalldata.insert(canonicalApprovalCalldata.end(),
      canonicalBoolTrueWord.begin(), canonicalBoolTrueWord.end());

    // Discriminating oracle for a malformed word on the registered state-changing
    // member. The malformed word must never reach setApprovalForAll. Two
    // outcomes are allowed and they stay distinguishable rather than merged:
    //   (a) pre-inclusion rejection: the outer nonce is exactly unchanged; or
    //   (b) included-and-failed: the outer nonce settles exactly once and the
    //       included receipt carries no ApprovalForAll/Approval log.
    // In both cases the approval sentinel is unchanged, so the registered body
    // provably did not execute.
    auto assertMalformedApprovalRejected = [&](
      const Bytes& calldata, const std::string& expectedReason, bool seededApproval) {
      // Registered-member-execution sentinel: seed the approval mapping with the
      // value opposite to what the malformed word would write if it reached
      // setApprovalForAll, then require that exact value afterwards.
      if (seededApproval) {
        auto seedTx = sdk.createNewTx(
          sdk.getChainOwnerAccount(), erc721Address, 0, canonicalApprovalCalldata);
        REQUIRE_NOTHROW(sdk.advanceChain(std::vector<TxBlock>{seedTx}));
        REQUIRE(sdk.callViewFunction(erc721Address, &ERC721::isApprovedForAll, owner, operatorAddress));
      }
      const uint64_t nonceBeforeMalformed = sdk.getNativeNonce(owner);

      // createNewTx() estimates gas by executing the call, so a decoder rejection
      // can surface from transaction construction rather than from inclusion.
      // Both stages sit inside the capture so this oracle observes the
      // pre-invocation rejection instead of aborting the section.
      std::unique_ptr<TxBlock> malformedTx;
      const std::string failure = captureFailure([&] {
        malformedTx = std::make_unique<TxBlock>(sdk.createNewTx(
          sdk.getChainOwnerAccount(), erc721Address, 0, calldata));
        sdk.advanceChain(std::vector<TxBlock>{*malformedTx});
      });
      if (!failure.empty()) {
        // Rejected before inclusion: exact deterministic canonicality reason from
        // the same TypeDecoder specialization the registered dispatch path uses,
        // and exactly unchanged nonce.
        REQUIRE(isNoncanonical(failure));
        REQUIRE(failure.find(expectedReason) != std::string::npos);
        REQUIRE(sdk.getNativeNonce(owner) == nonceBeforeMalformed);
      } else {
        REQUIRE(malformedTx != nullptr);
        // Included-and-failed: the outer nonce settles exactly once and
        // neither an ApprovalForAll nor an Approval log is committed, so the
        // registered body never wrote.
        REQUIRE(sdk.getNativeNonce(owner) == nonceBeforeMalformed + 1);
        REQUIRE(sdk.getEventsEmittedByTx(malformedTx->hash(), &ERC721::ApprovalForAll).empty());
        REQUIRE(sdk.getEventsEmittedByTx(malformedTx->hash(), &ERC721::Approval).empty());
      }
      // The sentinel is unchanged: the member body did not run, and any partial
      // write was rolled back with the failed transaction.
      REQUIRE(sdk.callViewFunction(erc721Address, &ERC721::isApprovedForAll, owner, operatorAddress) == seededApproval);
    };

    SECTION("setApprovalForAll malformed bool word 0x...02") {
      // Dispatch evidence first: a tree that accepts noncanonical scalars reaches
      // setApprovalForAll, so the nonce/event/sentinel assertions fail here
      // instead of the section aborting on a direct-decode assertion.
      assertMalformedApprovalRejected(
        malformedBoolCalldata, "ABI: noncanonical bool word", true);
      const std::string directReason = captureFailure([&] {
        (void)ABI::Decoder::decodeData<bool>(malformedBoolTwoWord);
      });
      REQUIRE(directReason == "ABI: noncanonical bool word");
      REQUIRE(isNoncanonical(directReason));
    }

    SECTION("setApprovalForAll bool word with high bit set") {
      assertMalformedApprovalRejected(
        malformedBoolHighBitCalldata, "ABI: noncanonical bool word", true);
      const std::string directReason = captureFailure([&] {
        (void)ABI::Decoder::decodeData<bool>(malformedBoolHighBitWord);
      });
      REQUIRE(directReason == "ABI: noncanonical bool word");
      REQUIRE(isNoncanonical(directReason));
    }

    SECTION("setApprovalForAll address word with nonzero high byte") {
      assertMalformedApprovalRejected(
        malformedAddressCalldata, "ABI: noncanonical address word", false);
      const std::string directReason = captureFailure([&] {
        (void)ABI::Decoder::decodeData<Address>(malformedAddressWord);
      });
      REQUIRE(directReason == "ABI: noncanonical address word");
      REQUIRE(isNoncanonical(directReason));
    }

    SECTION("canonical setApprovalForAll still dispatches and emits once") {
      auto tx = sdk.createNewTx(sdk.getChainOwnerAccount(), erc721Address, 0, canonicalApprovalCalldata);
      REQUIRE_NOTHROW(sdk.advanceChain(std::vector<TxBlock>{tx}));
      REQUIRE(sdk.getNativeNonce(owner) == nonceBefore + 1);
      REQUIRE(sdk.getEventsEmittedByTx(tx.hash(), &ERC721::ApprovalForAll).size() == 1);
      REQUIRE(sdk.callViewFunction(erc721Address, &ERC721::isApprovedForAll, owner, operatorAddress));
    }

    SECTION("supportsInterface rejects nonzero bytes4 padding before member invocation") {
      Bytes malformedWord = Hex::toBytes("0x01ffc9a7");
      malformedWord.resize(32, 0);
      malformedWord[4] = 0x01;
      const Bytes malformedCalldata = makeCalldata("0x01ffc9a7", malformedWord);
      // Dispatch evidence first: a tree that accepts dirty bytes4 padding runs
      // supportsInterface and returns normally here, so this assertion fails
      // instead of the section aborting on a direct-decode assertion.
      Gas staticCallGas(10'000'000);
      EncodedStaticCallMessage msg(owner, erc721Address, staticCallGas, malformedCalldata);
      const std::string reason = captureFailure([&] {
        (void)sdk.getState().ethCall(msg);
      });
      REQUIRE(isNoncanonical(reason));
      const std::string directReason = captureFailure([&] {
        (void)ABI::Decoder::decodeData<Bytes4>(malformedWord);
      });
      REQUIRE(directReason == "ABI: noncanonical fixed-bytes word");
      REQUIRE(isNoncanonical(directReason));
    }

    SECTION("supportsInterface canonical bytes4 still returns true") {
      Bytes canonicalWord = Hex::toBytes("0x01ffc9a7");
      canonicalWord.resize(32, 0);
      const Bytes canonicalCalldata = makeCalldata("0x01ffc9a7", canonicalWord);
      Gas canonicalCallGas(10'000'000);
      EncodedStaticCallMessage msg(owner, erc721Address, canonicalCallGas, canonicalCalldata);
      const Bytes result = sdk.getState().ethCall(msg);
      REQUIRE(std::get<0>(ABI::Decoder::decodeData<bool>(result)) == true);
    }
  }

  TEST_CASE("ERC721 token IDs at or above 2^64 never alias their low 64 bits", "[erc721-token-id-width]") {
    // Oracle: mint low token 0, then address it through raw 256-bit IDs at or
    // above 2^64. Every high-ID path must be rejected by the ERC721 range
    // guard ("token id out of range") and must leave token 0 byte-identical
    // (owner, approval, balances, supply). Positive controls below 2^64 must
    // keep working exactly as before.
    //
    // Rejection identity is part of the oracle. A tree that indexes the
    // uint64_t storage maps with the raw 256-bit ID either aliases token 0
    // outright (the state assertions below observe the mutation) or lets the
    // checked 256-bit backend raise its own conversion error, which is not the
    // deterministic ERC721 rejection required before any owners_ /
    // tokenApprovals_ access. Neither outcome may satisfy this case.
    TestAccount recipient = TestAccount::newRandomAccount();
    TestAccount spender = TestAccount::newRandomAccount();
    // Fund recipient and spender so the low-ID positive controls can pay gas
    // when recipient later sends burn(lowId).
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
      "testERC721TokenIdWidth", {recipient, spender});
    auto erc721Address = sdk.deployContract<ERC721Test>(
      std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
    const Address owner = sdk.getChainOwnerAccount().address;
    const uint256_t lowId = 0;
    const uint256_t highId = uint256_t(1) << 64; // low 64-bit alias is token 0
    const uint256_t unmintedHighId = highId + 7; // low 64-bit alias is token 7

    // Positive control: the low ID is minted and usable.
    auto mintTx = sdk.callFunction(erc721Address, &ERC721Test::mint, owner);
    REQUIRE(sdk.getEventsEmittedByTx(mintTx, &ERC721Test::Transfer).size() == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, lowId) == owner);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::totalSupply) == 1);

    // View paths must reject with the ERC721 range reason itself, never with a
    // storage-key conversion error and never by resolving the low-bit alias.
    auto requireRangeRejection = [&](auto&& call) {
      const std::string failure = captureFailure(call);
      REQUIRE(!failure.empty());
      REQUIRE(failure.find("token id out of range") != std::string::npos);
    };

    requireRangeRejection([&] {
      (void)sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, highId);
    });
    requireRangeRejection([&] {
      (void)sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, unmintedHighId);
    });
    requireRangeRejection([&] {
      (void)sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, highId);
    });

    // State-changing paths: capture the rejection (it can surface from gas
    // estimation or from inclusion) and then prove token 0 is untouched.
    auto attempt = [&](auto&& call) { (void)captureFailure(call); };

    attempt([&] {
      (void)sdk.callFunction(erc721Address, &ERC721Test::approve, spender.address, highId);
    });
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, lowId) == Address());

    attempt([&] {
      (void)sdk.callFunction(erc721Address, &ERC721Test::transferFrom, owner, recipient.address, highId);
    });
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, lowId) == owner);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, recipient.address) == 0);

    using SafeTransferFrom = void (ERC721::*)(const Address&, const Address&, const uint256_t&);
    attempt([&] {
      (void)sdk.callFunction(
        erc721Address,
        static_cast<SafeTransferFrom>(&ERC721Test::safeTransferFrom),
        owner, recipient.address, highId);
    });
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, lowId) == owner);

    attempt([&] {
      (void)sdk.callFunction(erc721Address, &ERC721Test::burn, highId);
    });
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, lowId) == owner);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::totalSupply) == 1);

    // Positive controls: IDs below 2^64 behave exactly as before.
    sdk.callFunction(erc721Address, &ERC721Test::approve, spender.address, lowId);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, lowId) == spender.address);
    sdk.callFunction(erc721Address, &ERC721Test::transferFrom, owner, recipient.address, lowId);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, lowId) == recipient.address);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, owner) == 0);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::balanceOf, recipient.address) == 1);
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::getApproved, lowId) == Address());
    sdk.callFunction(erc721Address, recipient, &ERC721Test::burn, lowId);
    REQUIRE_THROWS(sdk.callViewFunction(erc721Address, &ERC721Test::ownerOf, lowId));
    REQUIRE(sdk.callViewFunction(erc721Address, &ERC721Test::totalSupply) == 0);
  }

  TEST_CASE("ERC721Test Class", "[integration][contract][erc721test]") {
    SECTION("ERC721Test Creation + Dump") {
      Address ERC721Address;
      std::unique_ptr<Options> options;
      uint64_t savedHeight = 0;
      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721TestCreation");
        ERC721Address = sdk.deployContract<ERC721Test>(std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::name) == "My Test NFT!");
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::symbol) == "NFT");
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::maxTokens) == 100);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::tokenIdCounter) == 0);
        // ERC-165 Itself
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721::supportsInterface, Bytes4(Hex::toBytes("0x00000000"))) == false);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721::supportsInterface, Bytes4(Hex::toBytes("0xffffffff"))) == false);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721::supportsInterface, Bytes4(Hex::toBytes("0x01ffc9a7"))) == true);
        // IERC721Metadata
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721::supportsInterface, Bytes4(Hex::toBytes("0x5b5e139f"))) == true);
        // IERC721
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721::supportsInterface, Bytes4(Hex::toBytes("0x80ac58cd"))) == true);
        // Dump to database
        options = std::make_unique<Options>(sdk.getOptions());
        savedHeight = sdk.saveSnapshot();
        // Only a snapshot below the last block is loaded on restart.
        sdk.advanceChain();
      }

      // SDKTestSuite should automatically load the state from the DB if we construct it with an Options object
      // (The createNewEnvironment DELETES the DB if any is found)
      SDKTestSuite sdk(*options);
      requireSnapshotLoaded(sdk, savedHeight);
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::name) == "My Test NFT!");
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::symbol) == "NFT");
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::maxTokens) == 100);
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::tokenIdCounter) == 0);
    }

    SECTION("ERC721Test 1 Token (Mint + Dump + Burn + Transfer)") {
      Address ERC721Address;
      std::unique_ptr<Options> options;
      uint64_t savedHeight = 0;
      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721TestOneToken");
        ERC721Address = sdk.deployContract<ERC721Test>(std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
        // Mint exactly one token for the chain owner
        auto mintTx = sdk.callFunction(ERC721Address, &ERC721Test::mint, sdk.getChainOwnerAccount().address);
        auto mintEvents = sdk.getEventsEmittedByTx(mintTx, &ERC721Test::Transfer);
        REQUIRE(mintEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[1].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[2].asBytes())) == sdk.getChainOwnerAccount().address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(mintEvents[0].getTopics()[3].asBytes())) == uint256_t(0));
        // Confirm that token is minted and owned by the chain owner
        auto owner = sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(0));
        REQUIRE(owner == sdk.getChainOwnerAccount().address);
        // Dump to database
        options = std::make_unique<Options>(sdk.getOptions());
        savedHeight = sdk.saveSnapshot();
        // Only a snapshot below the last block is loaded on restart.
        sdk.advanceChain();
      }

      // SDKTestSuite should automatically load the state from the DB if we construct it with an Options object
      // (The createNewEnvironment DELETES the DB if any is found)
      SDKTestSuite sdk(*options);
      requireSnapshotLoaded(sdk, savedHeight);
      auto owner = sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(0));
      REQUIRE(owner == sdk.getChainOwnerAccount().address);
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, sdk.getChainOwnerAccount().address) == 1);
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 1);

      // For coverage
      // Try minting to zero address
      REQUIRE_THROWS(sdk.callFunction(ERC721Address, &ERC721Test::mint, Address()));

      // Try transferring to zero address and from wrong owner
      Address add1(bytes::hex("0x1234567890123456789012345678901234567890"));
      Address add2(bytes::hex("0x0987654321098765432109876543210987654321"));
      REQUIRE_THROWS(sdk.callFunction(ERC721Address, &ERC721Test::transferFrom, sdk.getChainOwnerAccount().address, Address(), uint256_t(0)));
      REQUIRE_THROWS(sdk.callFunction(ERC721Address, &ERC721Test::transferFrom, add1, add2, uint256_t(0)));

      // Burn the token and try to burn it again then transfer it
      REQUIRE_NOTHROW(sdk.callFunction(ERC721Address, &ERC721Test::burn, uint256_t(0)));
      REQUIRE_THROWS(sdk.callFunction(ERC721Address, &ERC721Test::burn, uint256_t(0))); // Already burnt
      REQUIRE_THROWS(sdk.callFunction(ERC721Address, &ERC721Test::transferFrom, sdk.getChainOwnerAccount().address, add1, uint256_t(0)));
    }

    SECTION("ERC721Test Mint 100 Token Same Address") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721TestMint100TokenSameAddress");
      auto ERC721Address = sdk.deployContract<ERC721Test>(std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
      for (uint64_t i = 0; i < 100; ++i) {
        CAPTURE(i);
        auto mintTx = observeSqlite("mint dispatch", [&] {
          return sdk.callFunction(ERC721Address, &ERC721Test::mint, sdk.getChainOwnerAccount().address);
        });
        auto mintEvents = observeSqlite("getEventsEmittedByTx", [&] {
          return sdk.getEventsEmittedByTx(mintTx, &ERC721Test::Transfer);
        });
        REQUIRE(mintEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[1].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[2].asBytes())) == sdk.getChainOwnerAccount().address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(mintEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      // Check if token Id 0...99 is minted and owned by the chain owner
      for (uint64_t i = 0; i < 100; ++i) {
        auto owner = sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i));
        REQUIRE(owner == sdk.getChainOwnerAccount().address);
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, sdk.getChainOwnerAccount().address) == 100);
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 100);

      // Try minting a 101th time (for coverage)
      REQUIRE_THROWS(sdk.callFunction(ERC721Address, &ERC721Test::mint, sdk.getChainOwnerAccount().address));
    }

    SECTION("ERC721Test Mint 100 Different Addresses") {
      // Generate 100 different TestAccounts
      std::vector<TestAccount> accounts;
      for (int i = 0; i < 100; ++i) {
        accounts.emplace_back(TestAccount::newRandomAccount());
      }
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721TestMint100DifferentAddresses", accounts);
      auto ERC721Address = sdk.deployContract<ERC721Test>(std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
      for (int i = 0; i < 100; ++i) {
        auto mintTx = sdk.callFunction(ERC721Address, &ERC721Test::mint, accounts[i].address);
        auto mintEvents = sdk.getEventsEmittedByTx(mintTx, &ERC721Test::Transfer);
        REQUIRE(mintEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[1].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[2].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(mintEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      // Check if token Id 0...99 is minted and owned by each respective account
      for (int i = 0; i < 100; ++i) {
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i)) == accounts[i].address);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, accounts[i].address) == 1);
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 100);
    }

    SECTION("ERC721Test Mint 100 Different Addresses reverse") {
      // Same as before, but we mint from the test accounts list in reverse order
      std::vector<TestAccount> accounts;
      for (int i = 0; i < 100; ++i) {
        accounts.emplace_back(TestAccount::newRandomAccount());
      }
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721TestMint100DifferentAddressesReverse", accounts);
      auto ERC721Address = sdk.deployContract<ERC721Test>(std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
      for (int i = 99; i >= 0; i--) {
        auto mintTx = sdk.callFunction(ERC721Address, &ERC721Test::mint, accounts[i].address);
        auto mintEvents = sdk.getEventsEmittedByTx(mintTx, &ERC721Test::Transfer);
        REQUIRE(mintEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[1].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[2].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(mintEvents[0].getTopics()[3].asBytes())) == uint256_t(99 - i));
      }
      // Check if token Id 0...99 is minted and owned by each respective account
      uint64_t tokenId = 0;
      for (int i = 99; i >= 0; i--) {
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(tokenId++)) == accounts[i].address);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, accounts[i].address) == 1);
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 100);
    }

    SECTION("ERC721Test Mint 100 and Burn 100 Same Address") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721TestMint100AndBurn100SameAddress");
      auto ERC721Address = sdk.deployContract<ERC721Test>(std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
      for (uint64_t i = 0; i < 100; ++i) {
        auto mintTx = sdk.callFunction(ERC721Address, &ERC721Test::mint, sdk.getChainOwnerAccount().address);
        auto mintEvents = sdk.getEventsEmittedByTx(mintTx, &ERC721Test::Transfer);
        REQUIRE(mintEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[1].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[2].asBytes())) == sdk.getChainOwnerAccount().address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(mintEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      // Check if token Id 0...99 is minted and owned by the chain owner
      for (uint64_t i = 0; i < 100; ++i) {
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i)) == sdk.getChainOwnerAccount().address);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, sdk.getChainOwnerAccount().address) == 100);
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 100);
      for (uint64_t i = 0; i < 100; ++i) {
        auto burnTx = sdk.callFunction(ERC721Address, &ERC721Test::burn, uint256_t(i));
        auto burnEvents = sdk.getEventsEmittedByTx(burnTx, &ERC721Test::Transfer);
        REQUIRE(burnEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(burnEvents[0].getTopics()[1].asBytes())) == sdk.getChainOwnerAccount().address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(burnEvents[0].getTopics()[2].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(burnEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 0);
      // Make sure that ownerOf throws (token does not exist)
      for (uint64_t i = 0; i < 100; ++i) {
        REQUIRE_THROWS(sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i)));
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, sdk.getChainOwnerAccount().address) == 0);
    }

    SECTION("ERC721Test Mint 100 Different Address Burn 100 Different Address") {
      // Generate 100 different TestAccounts
      std::vector<TestAccount> accounts;
      for (int i = 0; i < 100; ++i) {
        accounts.emplace_back(TestAccount::newRandomAccount());
      }
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721TestMint100DifferentAddressBurn100DifferentAddress", accounts);
      auto ERC721Address = sdk.deployContract<ERC721Test>(std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
      for (int i = 0; i < 100; ++i) {
        auto mintTx = sdk.callFunction(ERC721Address, &ERC721Test::mint, accounts[i].address);
        auto mintEvents = sdk.getEventsEmittedByTx(mintTx, &ERC721Test::Transfer);
        REQUIRE(mintEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[1].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[2].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(mintEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      // Check if token Id 0...99 is minted and owned by each respective account
      for (int i = 0; i < 100; ++i) {
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i)) == accounts[i].address);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, accounts[i].address) == 1);
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 100);
      for (int i = 0; i < 100; ++i) {
        auto burnTx = sdk.callFunction(ERC721Address, accounts[i], &ERC721Test::burn, uint256_t(i));
        auto burnEvents = sdk.getEventsEmittedByTx(burnTx, &ERC721Test::Transfer);
        REQUIRE(burnEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(burnEvents[0].getTopics()[1].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(burnEvents[0].getTopics()[2].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(burnEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 0);
      // Make sure that ownerOf throws (token does not exist)
      for (uint64_t i = 0; i < 100; ++i) {
        REQUIRE_THROWS(sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i)));
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, accounts[i].address) == 0);
      }
    }

    SECTION("ERC721Test Mint 100 Different Address Burn With Allowance") {
      // Generate 100 different TestAccounts
      std::vector<TestAccount> accounts;
      for (int i = 0; i < 100; ++i) {
        accounts.emplace_back(TestAccount::newRandomAccount());
      }
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721TestMint100DifferentAddressBurnWithAllowance", accounts);
      auto ERC721Address = sdk.deployContract<ERC721Test>(std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
      for (int i = 0; i < 100; ++i) {
        auto mintTx = sdk.callFunction(ERC721Address, &ERC721Test::mint, accounts[i].address);
        auto mintEvents = sdk.getEventsEmittedByTx(mintTx, &ERC721Test::Transfer);
        REQUIRE(mintEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[1].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[2].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(mintEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      // Check if token Id 0...99 is minted and owned by each respective account
      for (int i = 0; i < 100; ++i) {
        auto owner = sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i));
        REQUIRE(owner == accounts[i].address);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, accounts[i].address) == 1);
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 100);
      // REQUIRE THROW trying to burn without allowance
      for (int i = 0; i < 100; ++i) {
        REQUIRE_THROWS(sdk.callFunction(ERC721Address, &ERC721Test::burn, uint256_t(i)));
      }
      // REQUIRE THROW trying to authorize using an account that is not the owner
      for (int i = 0; i < 100; ++i) {
        REQUIRE_THROWS(sdk.callFunction(ERC721Address, &ERC721Test::approve, sdk.getChainOwnerAccount().address, uint256_t(i)));
      }
      for (int i = 0; i < 100; ++i) {
        auto approveTx = sdk.callFunction(ERC721Address, accounts[i], &ERC721Test::approve, sdk.getChainOwnerAccount().address, uint256_t(i));
        auto approveEvents = sdk.getEventsEmittedByTx(approveTx, &ERC721Test::Approval);
        REQUIRE(approveEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(approveEvents[0].getTopics()[1].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(approveEvents[0].getTopics()[2].asBytes())) == sdk.getChainOwnerAccount().address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(approveEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      // Check allowance
      for (int i = 0; i < 100; ++i) {
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::getApproved, uint256_t(i)) == sdk.getChainOwnerAccount().address);
      }
      for (int i = 0; i < 100; ++i) {
        auto burnTx = sdk.callFunction(ERC721Address, &ERC721Test::burn, uint256_t(i));
        auto burnEvents = sdk.getEventsEmittedByTx(burnTx, &ERC721Test::Transfer);
        REQUIRE(burnEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(burnEvents[0].getTopics()[1].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(burnEvents[0].getTopics()[2].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(burnEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 0);
      // Make sure that ownerOf throws (token does not exist)
      for (uint64_t i = 0; i < 100; ++i) {
        REQUIRE_THROWS(sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i)));
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, accounts[i].address) == 0);
      }
      // Make sure allowance doesn't exists anymore
      for (int i = 0; i < 100; ++i) {
        REQUIRE_THROWS(sdk.callViewFunction(ERC721Address, &ERC721Test::getApproved, uint256_t(i)) == Address());
      }
    }

    SECTION("ERC721Test transferFrom with allowance from 100 different accounts") {
      // Generate 100 different TestAccounts
      std::vector<TestAccount> accounts;
      for (int i = 0; i < 100; ++i) {
        accounts.emplace_back(TestAccount::newRandomAccount());
      }
      TestAccount accountToSent = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testERC721TestMint100DifferentAddressBurnWithAllowance", accounts);
      auto ERC721Address = sdk.deployContract<ERC721Test>(std::string("My Test NFT!"), std::string("NFT"), uint64_t(100));
      for (int i = 0; i < 100; ++i) {
        auto mintTx = sdk.callFunction(ERC721Address, &ERC721Test::mint, accounts[i].address);
        auto mintEvents = sdk.getEventsEmittedByTx(mintTx, &ERC721Test::Transfer);
        REQUIRE(mintEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[1].asBytes())) == Address());
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(mintEvents[0].getTopics()[2].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(mintEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      // Check if token Id 0...99 is minted and owned by each respective account
      for (int i = 0; i < 100; ++i) {
        auto owner = sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i));
        REQUIRE(owner == accounts[i].address);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, accounts[i].address) == 1);
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 100);
      // REQUIRE THROW for transferFrom without allowance
      for (int i = 0; i < 100; ++i) {
        REQUIRE_THROWS(sdk.callFunction(ERC721Address, &ERC721Test::transferFrom, accounts[i].address, accountToSent.address, uint256_t(i)));
      }
      // Give allowance
      for (int i = 0; i < 100; ++i) {
        auto approveTx = sdk.callFunction(ERC721Address, accounts[i], &ERC721Test::approve, sdk.getChainOwnerAccount().address, uint256_t(i));
        auto approveEvents = sdk.getEventsEmittedByTx(approveTx, &ERC721Test::Approval);
        REQUIRE(approveEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(approveEvents[0].getTopics()[1].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(approveEvents[0].getTopics()[2].asBytes())) == sdk.getChainOwnerAccount().address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(approveEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      // Check allowance
      for (int i = 0; i < 100; ++i) {
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::getApproved, uint256_t(i)) == sdk.getChainOwnerAccount().address);
      }
      // Transfer from
      for (int i = 0; i < 100; ++i) {
        auto transferTx = sdk.callFunction(ERC721Address, &ERC721Test::transferFrom, accounts[i].address, accountToSent.address, uint256_t(i));
        auto transferEvents = sdk.getEventsEmittedByTx(transferTx, &ERC721Test::Transfer);
        REQUIRE(transferEvents.size() == 1);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(transferEvents[0].getTopics()[1].asBytes())) == accounts[i].address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(transferEvents[0].getTopics()[2].asBytes())) == accountToSent.address);
        REQUIRE(std::get<0>(ABI::Decoder::decodeData<uint256_t>(transferEvents[0].getTopics()[3].asBytes())) == uint256_t(i));
      }
      // Check if token id 0...99 is owned by accountToSent
      for (int i = 0; i < 100; ++i) {
        auto owner = sdk.callViewFunction(ERC721Address, &ERC721Test::ownerOf, uint256_t(i));
        REQUIRE(owner == accountToSent.address);
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::balanceOf, accountToSent.address) == 100);
      }
      REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::totalSupply) == 100);
      // Make sure that the allowance was removed af  ter the transfer
      for (int i = 0; i < 100; ++i) {
        REQUIRE(sdk.callViewFunction(ERC721Address, &ERC721Test::getApproved, uint256_t(i)) == Address());
      }
    }
  }
}
