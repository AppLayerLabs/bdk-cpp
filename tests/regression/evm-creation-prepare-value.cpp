/*
Copyright (c) [2023-2024] [AppLayer Developers]
Distributed under the MIT License.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "evmone/evmone.h"
#include "contract/common.h"
#include "contract/evmcontractexecutor.h"
#include "bytes/cast.h"
#include "bytes/hex.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/evmcconv.h"
#include "utils/finalizedblock.h"
#include "utils/hex.h"
#include "utils/intconv.h"
#include "utils/strconv.h"
#include "utils/tx.h"
#include "utils/uintconv.h"
#include "utils/utils.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>

namespace TEvmCreationPrepareValue {
struct Fixture {
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context{ExecutionContext::Builder()
    .accounts(accounts).storage(storage).contracts(contracts).evmContracts(code)
    .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(Address{})
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0))
    .build()};
  EvmContractExecutor executor;

  Fixture();

  Address onMessage(EncodedCreateMessage& msg) { return executor.execute(msg); }
  Address onMessage(EncodedSaltCreateMessage& msg) { return executor.execute(msg); }
  Bytes onMessage(EncodedCallMessage& msg) { return executor.execute(msg); }
  Bytes onMessage(EncodedStaticCallMessage& msg) { return executor.execute(msg); }
  Bytes onMessage(EncodedDelegateCallMessage& msg) { return executor.execute(msg); }
  Bytes onMessage(EncodedCallCodeMessage& msg) { return executor.execute(msg); }
};

inline Fixture::Fixture()
  : executor(AnyEncodedMessageHandler::from(*this), context, vm.get(), IndexingMode::RPC_TRACE) {}

inline evmc_message makeCreateMessage(const Address& creator, const Bytes& initcode,
                                      const Address& destination, evmc_call_kind kind = EVMC_CREATE) {
  evmc_message msg{};
  msg.kind = kind;
  msg.gas = 1'000'000;
  msg.sender = bytes::cast<evmc_address>(creator);
  msg.recipient = bytes::cast<evmc_address>(destination);
  msg.input_data = initcode.data();
  msg.input_size = initcode.size();
  return msg;
}

inline evmc_message makeCreateMessage(const Address& creator, const Bytes& initcode, uint64_t nonce) {
  return makeCreateMessage(creator, initcode, generateContractAddress(nonce, creator));
}

inline evmc_message makeCreate2Message(const Address& creator, const Bytes& initcode, const Hash& salt) {
  return makeCreateMessage(creator, initcode,
                           generateContractAddress(creator, salt, initcode), EVMC_CREATE2);
}
}

TEST_CASE("Sparse high-key destination storage blocks creation before value and constructor effects",
          "[evm-sparse-edge]") {
  using namespace TEvmCreationPrepareValue;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000031");
  const Address unrelated = bytes::hex("0x5a00000000000000000000000000000000000032");
  const Bytes initcode{0x60, 0x00, 0x60, 0x00, 0xf3};
  const Hash salt(uint256_t(0x1234));
  // The selected EIP-7610 rule is whole-account: any nonzero storage word,
  // including one far beyond a low-slot scan, occupies the destination.
  const Hash sparseSlot(uint256_t(1) << 255);
  const Hash zeroRowSlot((uint256_t(1) << 255) + 7);

  for (const bool create2 : {false, true}) {
    DYNAMIC_SECTION((create2 ? "CREATE2" : "CREATE")) {
      const uint64_t nonce = 4;
      const Address destination = create2
        ? generateContractAddress(creator, salt, initcode)
        : generateContractAddress(nonce, creator);
      const StorageKey occupied{destination, sparseSlot};
      const StorageKey zeroRow{destination, zeroRowSlot};
      const StorageKey decoy{unrelated, sparseSlot};

      Fixture rejected;
      rejected.accounts.emplace(creator, Account(100, nonce));
      rejected.accounts.emplace(destination, Account(7, 0));
      rejected.storage.emplace(occupied, Hash(uint256_t(33)));
      rejected.storage.emplace(zeroRow, Hash{});
      rejected.storage.emplace(decoy, Hash(uint256_t(44)));
      auto parent = rejected.context.checkpoint();
      auto blocked = create2 ? makeCreate2Message(creator, initcode, salt)
                             : makeCreateMessage(creator, initcode, nonce);
      blocked.value = EVMCConv::uint256ToEvmcUint256(uint256_t(11));
      const auto failure = rejected.executor.call(blocked);
      // EIP-7610 makes this collision fail as invalid initcode opcode:
      // the child cannot retain any of its forwarded gas.
      CHECK(failure.status_code == EVMC_INVALID_INSTRUCTION);
      CHECK(failure.gas_left == 0);
      CHECK(failure.output_size == 0);
      CHECK(rejected.accounts.at(creator)->nonce == nonce + 1);
      CHECK(rejected.accounts.at(creator)->balance == uint256_t(100));
      CHECK(rejected.accounts.at(destination)->nonce == 0);
      CHECK(rejected.accounts.at(destination)->balance == uint256_t(7));
      CHECK(rejected.accounts.at(destination)->code == nullptr);
      CHECK(rejected.accounts.size() == 2);
      CHECK(rejected.storage.size() == 3);
      CHECK(rejected.storage.at(occupied) == Hash(uint256_t(33)));
      CHECK(rejected.storage.at(zeroRow) == Hash{});
      CHECK(rejected.storage.at(decoy) == Hash(uint256_t(44)));
      CHECK(rejected.code.empty());
      CHECK(rejected.context.getEvents().empty());
      parent.revert();
      CHECK(rejected.accounts.at(creator)->nonce == nonce);
      CHECK(rejected.accounts.at(destination)->balance == uint256_t(7));

      // Zero-valued destination rows and a nonzero word at a different
      // address do not occupy this destination. The same value must transfer.
      Fixture admitted;
      admitted.accounts.emplace(creator, Account(100, nonce));
      admitted.accounts.emplace(destination, Account(7, 0));
      admitted.storage.emplace(zeroRow, Hash{});
      admitted.storage.emplace(decoy, Hash(uint256_t(44)));
      auto allowed = create2 ? makeCreate2Message(creator, initcode, salt)
                             : makeCreateMessage(creator, initcode, nonce);
      allowed.value = EVMCConv::uint256ToEvmcUint256(uint256_t(11));
      const auto success = admitted.executor.call(allowed);
      REQUIRE(success.status_code == EVMC_SUCCESS);
      CHECK(admitted.accounts.at(creator)->nonce == nonce + 1);
      CHECK(admitted.accounts.at(creator)->balance == uint256_t(89));
      CHECK(admitted.accounts.at(destination)->nonce == 1);
      CHECK(admitted.accounts.at(destination)->balance == uint256_t(18));
      CHECK(admitted.storage.at(zeroRow) == Hash{});
      CHECK(admitted.storage.at(decoy) == Hash(uint256_t(44)));
      CHECK(admitted.code.empty());
    }
  }
}

TEST_CASE("Host-reached CREATE and CREATE2 consume the creator nonce exactly once outside the child checkpoint",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000001");
  const Bytes revertingInitcode{0x60, 0x00, 0x60, 0x00, 0xfd};
  const uint64_t initialNonce = 3;

  SECTION("reverting CREATE child consumes exactly one creator nonce") {
    Fixture fixture;
    fixture.accounts.emplace(creator, Account(1000, initialNonce));
    const size_t accountCount = fixture.accounts.size();
    auto msg = makeCreateMessage(creator, revertingInitcode, initialNonce);
    const auto result = fixture.executor.call(msg);
    CHECK(result.status_code == EVMC_REVERT);
    CHECK(fixture.accounts.at(creator)->nonce == initialNonce + 1);
    CHECK(fixture.accounts.at(creator)->balance == uint256_t(1000));
    CHECK(fixture.accounts.size() == accountCount);
    const Address destination = generateContractAddress(initialNonce, creator);
    CHECK_FALSE(fixture.accounts.contains(destination));
    CHECK(fixture.code.empty());
    CHECK(fixture.contracts.empty());
    CHECK(fixture.context.getEvents().empty());
  }

  SECTION("reverting CREATE2 child consumes exactly one creator nonce") {
    Fixture fixture;
    fixture.accounts.emplace(creator, Account(1000, initialNonce));
    const Hash salt(uint256_t(7));
    auto msg = makeCreate2Message(creator, revertingInitcode, salt);
    const auto result = fixture.executor.call(msg);
    CHECK(result.status_code == EVMC_REVERT);
    CHECK(fixture.accounts.at(creator)->nonce == initialNonce + 1);
    CHECK(fixture.accounts.at(creator)->balance == uint256_t(1000));
    const Address destination = generateContractAddress(creator, salt, revertingInitcode);
    CHECK_FALSE(fixture.accounts.contains(destination));
    CHECK(fixture.code.empty());
    CHECK(fixture.contracts.empty());
  }

  SECTION("successful CREATE derives from the pre-bump nonce and advances once") {
    Fixture fixture;
    fixture.accounts.emplace(creator, Account(1000, initialNonce));
    const Bytes returningInitcode{0x60, 0x00, 0x60, 0x00, 0xf3};
    auto msg = makeCreateMessage(creator, returningInitcode, initialNonce);
    const auto result = fixture.executor.call(msg);
    CHECK(result.status_code == EVMC_SUCCESS);
    CHECK(fixture.accounts.at(creator)->nonce == initialNonce + 1);
    const Address preBump = generateContractAddress(initialNonce, creator);
    const Address postBump = generateContractAddress(initialNonce + 1, creator);
    CHECK(fixture.accounts.contains(preBump));
    CHECK_FALSE(fixture.accounts.contains(postBump));
    CHECK(fixture.accounts.at(preBump)->nonce == 1);
    CHECK(fixture.accounts.at(preBump)->contractType == ContractType::NOT_A_CONTRACT);
    CHECK(fixture.accounts.at(preBump)->code == nullptr);
  }

  SECTION("failed child bump remains in its parent journal") {
    Fixture fixture;
    fixture.accounts.emplace(creator, Account(1000, initialNonce));
    auto parent = fixture.context.checkpoint();
    auto msg = makeCreateMessage(creator, revertingInitcode, initialNonce);
    CHECK(fixture.executor.call(msg).status_code == EVMC_REVERT);
    CHECK(fixture.accounts.at(creator)->nonce == initialNonce + 1);
    parent.revert();
    CHECK(fixture.accounts.at(creator)->nonce == initialNonce);
  }
}

TEST_CASE("A failed creator nonce journal is atomic at the EVMC CREATE boundary",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000002");
  const Bytes initcode{0x60, 0x00, 0x60, 0x00, 0xf3};

  for (const bool create2 : {false, true}) {
    DYNAMIC_SECTION((create2 ? "CREATE2" : "CREATE")) {
      Fixture fixture;
      const Hash salt(uint256_t(8));
      auto msg = create2 ? makeCreate2Message(creator, initcode, salt)
                         : makeCreateMessage(creator, initcode, uint64_t(0));
      fixture.context.armPublicationFault(ExecutionContext::PublicationFaultPoint::NonceJournal);
      const auto result = fixture.executor.call(msg);
      CHECK(result.status_code == EVMC_FAILURE);
      CHECK(fixture.executor.hasBodyAbort());
      CHECK_FALSE(fixture.accounts.contains(creator));
      CHECK_FALSE(fixture.accounts.contains(create2
        ? generateContractAddress(creator, salt, initcode)
        : generateContractAddress(uint64_t(0), creator)));
      CHECK(fixture.code.empty());
      CHECK(fixture.contracts.empty());
      CHECK(fixture.context.getEvents().empty());
    }
  }
}

TEST_CASE("A CREATE destination publication allocation fault poisons the enclosing body",
          "[evm-creation-publication-fault]") {
  using namespace TEvmCreationPrepareValue;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000041");
  const Bytes initcode{0x60, 0x00, 0x60, 0x00, 0xf3};
  const Hash salt(uint256_t(0x41));
  constexpr uint64_t initialNonce = 3;

  for (const bool create2 : {false, true}) {
    DYNAMIC_SECTION((create2 ? "CREATE2" : "CREATE")) {
      Fixture fixture;
      fixture.accounts.emplace(creator, Account(1000, initialNonce));
      const Address destination = create2
        ? generateContractAddress(creator, salt, initcode)
        : generateContractAddress(initialNonce, creator);
      auto enclosing = fixture.context.checkpoint();
      auto msg = create2 ? makeCreate2Message(creator, initcode, salt)
                         : makeCreateMessage(creator, initcode, initialNonce);
      msg.value = EVMCConv::uint256ToEvmcUint256(uint256_t(11));
      fixture.context.armPublicationFault(ExecutionContext::PublicationFaultPoint::ContractTypeJournal);
      const auto result = fixture.executor.call(msg);

      // The injected allocation fault happens after the host-reached creator
      // bump, while preparing destination identity before initcode. A parent
      // must never catch this native journal failure as an EVM REVERT.
      CHECK(result.status_code == EVMC_FAILURE);
      CHECK(result.gas_left == 0);
      CHECK(result.output_size == 0);
      CHECK(fixture.executor.hasBodyAbort());
      CHECK(fixture.accounts.at(creator)->nonce == initialNonce + 1);
      CHECK(fixture.accounts.at(creator)->balance == uint256_t(1000));
      CHECK_FALSE(fixture.accounts.contains(destination));
      CHECK(fixture.code.empty());
      CHECK(fixture.contracts.empty());
      CHECK(fixture.context.getEvents().empty());

      enclosing.revert();
      CHECK(fixture.accounts.at(creator)->nonce == initialNonce);
      CHECK(fixture.accounts.at(creator)->balance == uint256_t(1000));
      CHECK_FALSE(fixture.accounts.contains(destination));
    }
  }
}

TEST_CASE("Host CREATE nonce increment stops at UINT64_MAX without wrapping",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000003");
  const Bytes revertingInitcode{0x60, 0x00, 0x60, 0x00, 0xfd};
  const uint64_t maxNonce = std::numeric_limits<uint64_t>::max();

  for (const bool create2 : {false, true}) {
    DYNAMIC_SECTION((create2 ? "CREATE2" : "CREATE")) {
      const Hash salt(uint256_t(9));
      Fixture nearMax;
      nearMax.accounts.emplace(creator, Account(1000, maxNonce - 1));
      auto nearMaxMsg = create2 ? makeCreate2Message(creator, revertingInitcode, salt)
                                : makeCreateMessage(creator, revertingInitcode, maxNonce - 1);
      CHECK(nearMax.executor.call(nearMaxMsg).status_code == EVMC_REVERT);
      CHECK(nearMax.accounts.at(creator)->nonce == maxNonce);
      CHECK_FALSE(nearMax.executor.hasBodyAbort());

      Fixture atMax;
      atMax.accounts.emplace(creator, Account(1000, maxNonce));
      auto atMaxMsg = create2 ? makeCreate2Message(creator, revertingInitcode, salt)
                              : makeCreateMessage(creator, revertingInitcode, maxNonce);
      const auto result = atMax.executor.call(atMaxMsg);
      CHECK(result.status_code == EVMC_FAILURE);
      CHECK_FALSE(atMax.executor.hasBodyAbort());
      CHECK(atMax.accounts.at(creator)->nonce == maxNonce);
      CHECK(atMax.accounts.at(creator)->balance == uint256_t(1000));
      CHECK(atMax.accounts.size() == 1);
      CHECK(atMax.code.empty());
    }
  }
}

TEST_CASE("Static CREATE and pre-dispatch out-of-gas leave no stale address hint",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000006");
  const Bytes returningInitcode{0x60, 0x00, 0x60, 0x00, 0xf3};
  const Hash salt(uint256_t(11));
  const uint64_t nonce = 3;

  for (const bool create2 : {false, true}) {
    DYNAMIC_SECTION((create2 ? "CREATE2" : "CREATE")) {
      Fixture staticFixture;
      staticFixture.accounts.emplace(creator, Account(1000, nonce));
      auto staticMsg = create2 ? makeCreate2Message(creator, returningInitcode, salt)
                               : makeCreateMessage(creator, returningInitcode, nonce);
      staticMsg.flags = EVMC_STATIC;
      const auto staticResult = staticFixture.executor.call(staticMsg);
      CHECK(staticResult.status_code == EVMC_STATIC_MODE_VIOLATION);
      CHECK(staticResult.gas_left == 0);
      CHECK(staticResult.output_size == 0);
      CHECK_FALSE(staticFixture.executor.hasBodyAbort());
      CHECK(staticFixture.accounts.at(creator)->nonce == nonce);
      CHECK(staticFixture.accounts.at(creator)->balance == uint256_t(1000));
      CHECK(staticFixture.accounts.size() == 1);
      CHECK(staticFixture.code.empty());
      // The read-only frame must unwind cleanly: the next sibling may create.
      auto writableMsg = create2 ? makeCreate2Message(creator, returningInitcode, salt)
                                 : makeCreateMessage(creator, returningInitcode, nonce);
      CHECK(staticFixture.executor.call(writableMsg).status_code == EVMC_SUCCESS);
      CHECK_FALSE(staticFixture.executor.hasBodyAbort());
      CHECK(staticFixture.accounts.at(creator)->nonce == nonce + 1);

      Fixture outOfGas;
      outOfGas.accounts.emplace(creator, Account(1000, nonce));
      auto lowGasMsg = create2 ? makeCreate2Message(creator, returningInitcode, salt)
                               : makeCreateMessage(creator, returningInitcode, nonce);
      lowGasMsg.gas = 0;
      CHECK(outOfGas.executor.call(lowGasMsg).status_code == EVMC_OUT_OF_GAS);
      CHECK(outOfGas.accounts.at(creator)->nonce == nonce + 1);
      CHECK_FALSE(outOfGas.executor.hasBodyAbort());
      Gas directGas(1'000'000);
      EncodedCreateMessage direct(creator, directGas, uint256_t(0), returningInitcode);
      const Address directAddress = outOfGas.executor.execute(direct);
      CHECK(directAddress == generateContractAddress(nonce + 1, creator));
      CHECK_FALSE(outOfGas.accounts.contains(generateContractAddress(nonce, creator)));
    }
  }
}

TEST_CASE("CREATE and CREATE2 conserve endowment and expose prefund to initcode",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000004");
  // SELFBALANCE; MSTORE(0); RETURN(0, 32). The deployed bytes record the
  // constructor-visible destination balance, independently of account fields.
  const Bytes initcode{0x47, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3};
  const Hash salt(uint256_t(10));
  const uint64_t nonce = 5;
  const uint256_t prefund = 7;
  const uint256_t endowment = 11;
  const uint256_t creatorBefore = 100;

  for (const bool create2 : {false, true}) {
    DYNAMIC_SECTION((create2 ? "CREATE2" : "CREATE")) {
      Fixture fixture;
      const Address destination = create2
        ? generateContractAddress(creator, salt, initcode)
        : generateContractAddress(nonce, creator);
      fixture.accounts.emplace(creator, Account(creatorBefore, nonce));
      fixture.accounts.emplace(destination, Account(prefund, 0));
      auto msg = create2 ? makeCreate2Message(creator, initcode, salt)
                         : makeCreateMessage(creator, initcode, nonce);
      msg.value = EVMCConv::uint256ToEvmcUint256(endowment);

      const auto result = fixture.executor.call(msg);
      REQUIRE(result.status_code == EVMC_SUCCESS);
      CHECK(fixture.accounts.at(creator)->balance == creatorBefore - endowment);
      CHECK(fixture.accounts.at(destination)->balance == prefund + endowment);
      CHECK(fixture.accounts.at(creator)->balance + fixture.accounts.at(destination)->balance
        == creatorBefore + prefund);
      REQUIRE(fixture.accounts.at(destination)->code != nullptr);
      const Bytes expectedRuntime(31, 0);
      Bytes expected = expectedRuntime;
      expected.push_back(18);
      CHECK(*fixture.accounts.at(destination)->code == expected);
      CHECK(fixture.accounts.at(destination)->nonce == 1);
    }
  }
}

TEST_CASE("Admitted prefunded empty-code destination is canonicalized before initcode",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  Fixture fixture;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000007");
  const uint64_t nonce = 4;
  const Address destination = generateContractAddress(nonce, creator);
  fixture.accounts.emplace(creator, Account(100, nonce));
  fixture.accounts.emplace(destination, Account(7, 0));
  // An empty pointer is admissible by the selected collision predicate but
  // cannot remain attached to NOT_A_CONTRACT in a loadable snapshot.
  fixture.accounts.at(destination)->code = std::make_shared<Bytes>();
  fixture.accounts.at(destination)->codeHash = Hash(uint256_t(9));
  const Bytes emptyRuntimeInitcode{0x60, 0x00, 0x60, 0x00, 0xf3};
  auto msg = makeCreateMessage(creator, emptyRuntimeInitcode, nonce);
  msg.value = EVMCConv::uint256ToEvmcUint256(uint256_t(11));
  const auto result = fixture.executor.call(msg);
  REQUIRE(result.status_code == EVMC_SUCCESS);
  CHECK(fixture.accounts.at(creator)->nonce == nonce + 1);
  CHECK(fixture.accounts.at(creator)->balance == uint256_t(89));
  CHECK(fixture.accounts.at(destination)->nonce == 1);
  CHECK(fixture.accounts.at(destination)->balance == uint256_t(18));
  CHECK(fixture.accounts.at(destination)->code == nullptr);
  CHECK(fixture.accounts.at(destination)->codeHash == Hash{});
  CHECK(fixture.accounts.at(destination)->contractType == ContractType::NOT_A_CONTRACT);
  CHECK(fixture.code.empty());
}

TEST_CASE("Creation validates reserved runtime and charges proportional deposit gas",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000005");
  // MSTORE8(0, byte); RETURN(0, size). Changing only the RETURN length from
  // one to two bytes leaves initcode execution and memory expansion identical.
  auto returningByte = [](uint8_t byte, uint8_t length) {
    return Bytes{0x60, byte, 0x60, 0x00, 0x53, 0x60, length, 0x60, 0x00, 0xf3};
  };

  SECTION("0xEF is rejected before code publication and endowment remains with creator") {
    Fixture fixture;
    const Bytes initcode = returningByte(0xef, 1);
    const uint64_t nonce = 6;
    const Address destination = generateContractAddress(nonce, creator);
    fixture.accounts.emplace(creator, Account(100, nonce));
    fixture.accounts.emplace(destination, Account(7, 0));
    auto msg = makeCreateMessage(creator, initcode, nonce);
    msg.value = EVMCConv::uint256ToEvmcUint256(uint256_t(11));
    const auto result = fixture.executor.call(msg);
    CHECK(result.status_code == EVMC_CONTRACT_VALIDATION_FAILURE);
    CHECK(result.gas_left == 0);
    CHECK(result.output_size == 0);
    CHECK(fixture.accounts.at(creator)->nonce == nonce + 1);
    CHECK(fixture.accounts.at(creator)->balance == uint256_t(100));
    CHECK(fixture.accounts.at(destination)->balance == uint256_t(7));
    CHECK(fixture.accounts.at(destination)->nonce == 0);
    CHECK(fixture.code.empty());
  }

  SECTION("0xFE is a valid deployed byte and each extra byte costs 200 gas") {
    const uint64_t nonce = 7;
    Fixture oneByte;
    oneByte.accounts.emplace(creator, Account(100, nonce));
    const Bytes oneInitcode = returningByte(0xfe, 1);
    auto oneMsg = makeCreateMessage(creator, oneInitcode, nonce);
    const auto oneResult = oneByte.executor.call(oneMsg);
    REQUIRE(oneResult.status_code == EVMC_SUCCESS);
    const Address oneDestination = generateContractAddress(nonce, creator);
    REQUIRE(oneByte.accounts.at(oneDestination)->code != nullptr);
    CHECK(*oneByte.accounts.at(oneDestination)->code == Bytes{0xfe});

    Fixture twoBytes;
    twoBytes.accounts.emplace(creator, Account(100, nonce));
    const Bytes twoInitcode = returningByte(0xfe, 2);
    auto twoMsg = makeCreateMessage(creator, twoInitcode, nonce);
    const auto twoResult = twoBytes.executor.call(twoMsg);
    REQUIRE(twoResult.status_code == EVMC_SUCCESS);
    const Address twoDestination = generateContractAddress(nonce, creator);
    REQUIRE(twoBytes.accounts.at(twoDestination)->code != nullptr);
    CHECK(*twoBytes.accounts.at(twoDestination)->code == Bytes({0xfe, 0x00}));
    CHECK(oneResult.gas_left - twoResult.gas_left == 200);
  }

  SECTION("24576 runtime bytes are admitted and 24577 are rejected") {
    auto returningZeros = [](uint16_t length) {
      return Bytes{0x61, uint8_t(length >> 8), uint8_t(length), 0x60, 0x00, 0xf3};
    };
    const uint64_t nonce = 8;
    Fixture atLimit;
    atLimit.accounts.emplace(creator, Account(100, nonce));
    const Bytes allowedInitcode = returningZeros(24576);
    auto allowedMsg = makeCreateMessage(creator, allowedInitcode, nonce);
    allowedMsg.gas = 10'000'000;
    const auto allowedResult = atLimit.executor.call(allowedMsg);
    REQUIRE(allowedResult.status_code == EVMC_SUCCESS);
    const Address destination = generateContractAddress(nonce, creator);
    REQUIRE(atLimit.accounts.at(destination)->code != nullptr);
    CHECK(atLimit.accounts.at(destination)->code->size() == 24576);

    Fixture overLimit;
    overLimit.accounts.emplace(creator, Account(100, nonce));
    const Bytes rejectedInitcode = returningZeros(24577);
    auto rejectedMsg = makeCreateMessage(creator, rejectedInitcode, nonce);
    rejectedMsg.gas = 10'000'000;
    const auto rejectedResult = overLimit.executor.call(rejectedMsg);
    // EIP-170 classifies an oversized returned runtime as out of gas.
    CHECK(rejectedResult.status_code == EVMC_OUT_OF_GAS);
    CHECK(rejectedResult.gas_left == 0);
    CHECK(rejectedResult.output_size == 0);
    CHECK(overLimit.accounts.at(creator)->nonce == nonce + 1);
    CHECK_FALSE(overLimit.accounts.contains(destination));
    CHECK(overLimit.code.empty());
  }
}

TEST_CASE("CREATE collision at a distant storage key has invalid-opcode gas and no destination effects",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  Fixture fixture;
  const Address creator = bytes::hex("0x5a00000000000000000000000000000000000006");
  const Address unrelated = bytes::hex("0x5a00000000000000000000000000000000000007");
  const uint64_t nonce = 9;
  const Address destination = generateContractAddress(nonce, creator);
  const StorageKey distant{destination, Hash(uint256_t(256))};
  const StorageKey emptyLow{destination, Hash(uint256_t(0))};
  const StorageKey unrelatedDistant{unrelated, Hash(uint256_t(256))};
  fixture.accounts.emplace(creator, Account(100, nonce));
  fixture.accounts.emplace(destination, Account(7, 0));
  fixture.storage.emplace(distant, Hash(uint256_t(33)));
  fixture.storage.emplace(emptyLow, Hash{});
  fixture.storage.emplace(unrelatedDistant, Hash(uint256_t(44)));
  // STOP would otherwise create a valid empty-runtime account; the exceptional
  // result therefore comes from destination admission, not the initcode.
  const Bytes validInitcode{0x00};
  auto msg = makeCreateMessage(creator, validInitcode, nonce);
  msg.value = EVMCConv::uint256ToEvmcUint256(uint256_t(11));

  const auto result = fixture.executor.call(msg);
  CHECK(result.status_code == EVMC_INVALID_INSTRUCTION);
  CHECK(result.gas_left == 0);
  CHECK(result.output_size == 0);
  CHECK_FALSE(fixture.executor.hasBodyAbort());
  CHECK(fixture.accounts.at(creator)->nonce == nonce + 1);
  CHECK(fixture.accounts.at(creator)->balance == uint256_t(100));
  CHECK(fixture.accounts.at(destination)->nonce == 0);
  CHECK(fixture.accounts.at(destination)->balance == uint256_t(7));
  CHECK(fixture.accounts.at(destination)->code == nullptr);
  CHECK(fixture.storage.at(distant) == Hash(uint256_t(33)));
  CHECK(fixture.storage.at(emptyLow) == Hash{});
  CHECK(fixture.storage.at(unrelatedDistant) == Hash(uint256_t(44)));
  CHECK(fixture.code.empty());
}

namespace TEvmCreationPrepareValue {
struct SignedFixture {
  static constexpr uint64_t funding = 1'000'000'000'000'000'000;
  static constexpr uint64_t price = 2'500'000'000;
  const std::string root;
  const Options options;
  Blockchain chain;
  const PrivKey signerKey;
  const Address signer;
  const Bytes validatorPub;

  explicit SignedFixture(const std::string& name)
    : root(SDKTestSuite::createTestDumpPath(name)),
      options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, name),
      signerKey(Hash(bytes::hex(
        "0x0000000000000000000000000000000000000000000000000000000000000004"))),
      signer(Secp256k1::toAddress(Secp256k1::toUPub(signerKey))),
      validatorPub(Secp256k1::toPub(PrivKey(bytes::hex(
        "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes()) {
    chain.state().initChain(9, 1'700'000'000ULL, {{validatorPub, 10}});
    chain.state().setBalance(signer, uint256_t(funding));
  }

  struct Receipt {
    bool succeeded;
    uint64_t gasUsed;
    Hash txHash;
    uint256_t burnedFee() const { return uint256_t(gasUsed) * price; }
  };

  Receipt apply(std::optional<Address> to, const Bytes& input, uint64_t nonce,
                uint64_t height, uint256_t value) {
    TxBlock signedTx(to, signer, input, options.getChainID(), uint256_t(nonce),
      value, uint256_t(0), uint256_t(price), uint256_t(1'000'000), signerKey, {});
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(signedTx.rlpSerialize(), options.getChainID()));
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validatorPub)),
      Hash{}, Hash{}, 1'700'000'000'000'001ULL + height, height,
      std::move(txs), Hash{}, Hash{});
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    chain.state().processBlock(block, succeeded, gasUsed, validatorUpdates);
    REQUIRE(succeeded.size() == 1);
    REQUIRE(gasUsed.size() == 1);
    return {bool(succeeded.front()), gasUsed.front(), signedTx.hash()};
  }
};

inline const Bytes& signedChildInitcode() {
  // MSTORE8(0, 0); RETURN(0, 1) deploys a single STOP byte.
  static const Bytes code{0x60, 0x00, 0x60, 0x00, 0x53,
                          0x60, 0x01, 0x60, 0x00, 0xf3};
  return code;
}

inline Bytes nestedRuntime(bool create2, bool revertParent) {
  // PUSH10 child initcode, MSTORE at 0 (right-aligned at bytes 22..31), then
  // CREATE(11, 22, 10) or
  // CREATE2(11, 22, 10, salt=7). The parent either returns the child address
  // or reverts after the host has performed the creation.
  Bytes code{0x69};
  const Bytes& child = signedChildInitcode();
  code.insert(code.end(), child.begin(), child.end());
  code.insert(code.end(), {0x60, 0x00, 0x52});
  if (create2) code.insert(code.end(), {0x60, 0x07});
  code.insert(code.end(), {0x60, 0x0a, 0x60, 0x16, 0x60, 0x0b,
                           uint8_t(create2 ? 0xf5 : 0xf0)});
  if (revertParent) {
    code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0xfd});
  } else {
    code.insert(code.end(), {0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3});
  }
  return code;
}

inline Bytes collisionParentRuntime(bool create2, bool revertParent) {
  // The child initcode is valid and would deploy STOP. A preseeded destination
  // forces the child CREATE/CREATE2 to fail. The parent then writes slot 1 and
  // emits LOG0, proving it continued after receiving the failed child result.
  Bytes code{0x69};
  const Bytes& child = signedChildInitcode();
  code.insert(code.end(), child.begin(), child.end());
  code.insert(code.end(), {0x60, 0x00, 0x52});
  if (create2) code.insert(code.end(), {0x60, 0x07});
  code.insert(code.end(), {0x60, 0x0a, 0x60, 0x16, 0x60, 0x0b,
                           uint8_t(create2 ? 0xf5 : 0xf0),
                           0x60, 0x01, 0x60, 0x01, 0x55,
                           0x60, 0x00, 0x60, 0x00, 0xa0});
  if (revertParent) {
    code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0xfd});
  } else {
    // Return the failed child's address word. CREATE/CREATE2 yield zero on
    // exceptional child failure; a successful child would return nonzero.
    code.insert(code.end(), {0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3});
  }
  return code;
}

inline Bytes initcodeForRuntime(const Bytes& runtime) {
  // The 12-byte header copies the appended runtime into memory and returns it.
  Bytes code{0x60, uint8_t(runtime.size()), 0x60, 0x0c, 0x60, 0x00, 0x39,
             0x60, uint8_t(runtime.size()), 0x60, 0x00, 0xf3};
  code.insert(code.end(), runtime.begin(), runtime.end());
  return code;
}

inline Bytes constructorWithNestedCreate(bool revertParent) {
  // Copy the appended ten-byte child initcode to memory, fund it with 11,
  // then either deploy a one-byte STOP runtime or revert the constructor.
  // CODECOPY reads from this initcode itself, so the offset is the exact
  // header length rather than an assumed memory word alignment.
  Bytes code{0x60, 0x0a, 0x60, 0x00, 0x60, 0x00, 0x39,
             0x60, 0x0a, 0x60, 0x00, 0x60, 0x0b, 0xf0, 0x50};
  if (revertParent) {
    code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0xfd});
  } else {
    code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0x53,
                             0x60, 0x01, 0x60, 0x00, 0xf3});
  }
  code[3] = uint8_t(code.size());
  const Bytes& child = signedChildInitcode();
  code.insert(code.end(), child.begin(), child.end());
  return code;
}

inline Bytes childInitcodeWithCreatorCallback() {
  // In the child constructor CALLER is the parent still running initcode.
  // CALL(100000, CALLER, 1, 0, 0, 0, 0) sends one unit back to that prepared
  // parent account, then deploys a one-byte STOP runtime.
  // A failed callback branches to the JUMPDEST at byte 30 and reverts;
  // deployment therefore proves that CALL returned success as well as that
  // the final balance moved by exactly one.
  return Bytes{0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00,
               0x60, 0x01, 0x33, 0x62, 0x01, 0x86, 0xa0, 0xf1,
               0x15, 0x60, 0x1e, 0x57,
               0x60, 0x00, 0x60, 0x00, 0x53,
               0x60, 0x01, 0x60, 0x00, 0xf3,
               0x5b, 0x60, 0x00, 0x60, 0x00, 0xfd};
}

inline Bytes constructorWithNestedCallback(bool revertParent) {
  const Bytes child = childInitcodeWithCreatorCallback();
  Bytes code{0x60, uint8_t(child.size()), 0x60, 0x00, 0x60, 0x00, 0x39,
             0x60, uint8_t(child.size()), 0x60, 0x00, 0x60, 0x0b, 0xf0, 0x50};
  if (revertParent) {
    code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0xfd});
  } else {
    code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0x53,
                             0x60, 0x01, 0x60, 0x00, 0xf3});
  }
  code[3] = uint8_t(code.size());
  code.insert(code.end(), child.begin(), child.end());
  return code;
}

inline bool sameSnapshotPrefix(const DB& expected, const DB& replayed, const Bytes& prefix) {
  const auto lhs = expected.getBatch(prefix);
  const auto rhs = replayed.getBatch(prefix);
  if (lhs.size() != rhs.size()) return false;
  for (size_t i = 0; i < lhs.size(); ++i) {
    if (lhs[i].key != rhs[i].key || lhs[i].value != rhs[i].value) return false;
  }
  return true;
}
}

TEST_CASE("EVM parent catches a colliding child CREATE or CREATE2 and scopes enclosing rollback",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const Address parent = bytes::hex("0x5a00000000000000000000000000000000000041");
  const Address caller = bytes::hex("0x5a00000000000000000000000000000000000042");
  const uint64_t parentNonce = 4;
  const Hash salt(uint256_t(7));
  for (const bool create2 : {false, true}) {
    for (const bool revertParent : {false, true}) {
      DYNAMIC_SECTION((create2 ? "CREATE2" : "CREATE")
                      << (revertParent ? " enclosing revert" : " caught child commit")) {
        Fixture fixture;
        const Bytes runtime = collisionParentRuntime(create2, revertParent);
        const Hash codeHash = Utils::sha3(runtime);
        auto code = std::make_shared<Bytes>(runtime);
        fixture.code.emplace(codeHash, code);
        fixture.accounts.emplace(parent, Account(uint256_t(20), parentNonce));
        auto& account = *fixture.accounts.at(parent);
        account.code = code;
        account.codeHash = codeHash;
        account.contractType = ContractType::EVM;
        const Address child = create2
          ? generateContractAddress(parent, salt, signedChildInitcode())
          : generateContractAddress(parentNonce, parent);
        fixture.accounts.emplace(child, Account(uint256_t(7), uint64_t(0)));
        const StorageKey childHigh{child, Hash(uint256_t(1) << 255)};
        const StorageKey parentWord{parent, Hash(uint256_t(1))};
        fixture.storage.emplace(childHigh, Hash(uint256_t(33)));
        fixture.storage.emplace(parentWord, Hash(uint256_t(5)));
        Gas gas(2'000'000);
        EncodedCallMessage call(caller, parent, gas, uint256_t(0), Bytes{});
        if (revertParent) {
          REQUIRE_THROWS_AS(fixture.executor.execute(call), VMExecutionError);
        } else {
          const Bytes output = fixture.executor.execute(call);
          REQUIRE(output == Bytes(32, 0));
          // EIP-150 forwards all but one 64th of the available CREATE gas.
          // An invalid-opcode collision consumes the forwarded child gas, so
          // the parent can keep only its small reserved fraction. A catchable
          // REVERT would refund most child gas and fail this bound.
          CHECK(static_cast<uint256_t>(gas) < uint256_t(100'000));
        }
        CHECK_FALSE(fixture.executor.hasBodyAbort());
        CHECK(fixture.accounts.at(parent)->nonce == parentNonce + (revertParent ? 0 : 1));
        CHECK(fixture.accounts.at(parent)->balance == uint256_t(20));
        CHECK(fixture.accounts.at(child)->nonce == 0);
        CHECK(fixture.accounts.at(child)->balance == uint256_t(7));
        CHECK(fixture.accounts.at(child)->code == nullptr);
        CHECK(fixture.accounts.size() == 2);
        CHECK(fixture.storage.at(childHigh) == Hash(uint256_t(33)));
        CHECK(fixture.storage.at(parentWord) == Hash(uint256_t(revertParent ? 5 : 1)));
        CHECK(fixture.storage.size() == 2);
        CHECK(fixture.context.getEvents().size() == size_t(revertParent ? 0 : 1));
        CHECK(fixture.code.size() == 1);

        if (!revertParent) {
          // Same parent bytecode and prefunded destination, but with no
          // occupied storage: child CREATE must execute successfully and
          // return gas to the parent. This makes the low-gas collision check
          // discriminate actual child consumption from an inert parent path.
          Fixture admitted;
          admitted.code.emplace(codeHash, code);
          admitted.accounts.emplace(parent, Account(uint256_t(20), parentNonce));
          auto& admittedParent = *admitted.accounts.at(parent);
          admittedParent.code = code;
          admittedParent.codeHash = codeHash;
          admittedParent.contractType = ContractType::EVM;
          admitted.accounts.emplace(child, Account(uint256_t(7), uint64_t(0)));
          admitted.storage.emplace(parentWord, Hash(uint256_t(5)));
          Gas admittedGas(2'000'000);
          EncodedCallMessage admittedCall(caller, parent, admittedGas, uint256_t(0), Bytes{});
          const Bytes admittedOutput = admitted.executor.execute(admittedCall);
          REQUIRE(admittedOutput.size() == 32);
          CHECK(admittedOutput != Bytes(32, 0));
          CHECK(static_cast<uint256_t>(admittedGas) > uint256_t(1'000'000));
          CHECK(admitted.accounts.at(parent)->nonce == parentNonce + 1);
          CHECK(admitted.accounts.at(parent)->balance == uint256_t(9));
          CHECK(admitted.accounts.at(child)->nonce == 1);
          CHECK(admitted.accounts.at(child)->balance == uint256_t(18));
          REQUIRE(admitted.accounts.at(child)->code != nullptr);
          CHECK(*admitted.accounts.at(child)->code == Bytes{0x00});
          CHECK(admitted.storage.at(parentWord) == Hash(uint256_t(1)));
          CHECK(admitted.context.getEvents().size() == 1);
        }
      }
    }
  }
}

TEST_CASE("Signed top-level and opcode-nested creation conserve value and journal enclosing failure",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const Bytes& childInitcode = signedChildInitcode();
  // Independent literals: private key 4's secp256k1 public key, then
  // Keccak-256 of RLP([creator, nonce]) or 0xff || creator || salt ||
  // Keccak-256(initcode). These were calculated outside BDK's address helper.
  const Address expectedSigner = bytes::hex("0x1eff47bc3a10a45d4b230b5d10e37751fe6aa718");
  const Address expectedParent = bytes::hex("0x060cc26038e69d73552679103271eca6e37d4ce6");
  const Address expectedCreateChild = bytes::hex("0x2d879b405b7a86b674ff5256e84ad905b95b4e72");
  const Address expectedCreate2Child = bytes::hex("0xe2edbf9e7011b15258fc5b6f27dc5369b8203068");

  SECTION("signed top-level CREATE settles sender nonce, endowment and burned gas") {
    SignedFixture fixture("evmCreateSignedTop");
    REQUIRE(fixture.signer == expectedSigner);
    const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);
    const Address child = generateContractAddress(uint64_t(0), fixture.signer);
    REQUIRE(child == expectedParent);
    const auto receipt = fixture.apply(std::nullopt, childInitcode, 0, 10, uint256_t(11));
    REQUIRE(receipt.succeeded);
    CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 1);
    CHECK(fixture.chain.state().getNativeNonce(child) == 1);
    CHECK(fixture.chain.state().getNativeBalance(child) == uint256_t(11));
    CHECK(fixture.chain.state().getContractCode(child) == Bytes{0x00});
    CHECK(fixture.chain.state().getNativeBalance(fixture.signer)
      + uint256_t(11) + receipt.burnedFee() == senderBefore);
  }

  for (const bool create2 : {false, true}) {
    for (const bool revertParent : {false, true}) {
      DYNAMIC_SECTION((create2 ? "CREATE2" : "CREATE")
                      << (revertParent ? " enclosing revert" : " success")) {
        const std::string name = std::string("evmCreateSignedNested")
          + (create2 ? "2" : "1") + (revertParent ? "Revert" : "Success");
        SignedFixture fixture(name);
        REQUIRE(fixture.signer == expectedSigner);
        const Address parent = generateContractAddress(uint64_t(0), fixture.signer);
        REQUIRE(parent == expectedParent);
        const Bytes runtime = nestedRuntime(create2, revertParent);
        const auto deployed = fixture.apply(std::nullopt, initcodeForRuntime(runtime),
                                            0, 10, uint256_t(0));
        REQUIRE(deployed.succeeded);
        REQUIRE(fixture.chain.state().getNativeNonce(parent) == 1);
        const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);
        const Address child = create2
          ? generateContractAddress(parent, Hash(uint256_t(7)), childInitcode)
          : generateContractAddress(uint64_t(1), parent);
        REQUIRE(child == (create2 ? expectedCreate2Child : expectedCreateChild));
        const auto receipt = fixture.apply(parent, Bytes{}, 1, 11, uint256_t(20));
        CHECK(receipt.succeeded == !revertParent);
        CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 2);
        CHECK(fixture.chain.state().getNativeNonce(parent) == (revertParent ? 1 : 2));
        CHECK(fixture.chain.state().getNativeBalance(parent)
          == uint256_t(revertParent ? 0 : 9));
        CHECK(fixture.chain.state().getNativeBalance(child)
          == uint256_t(revertParent ? 0 : 11));
        CHECK(fixture.chain.state().getNativeNonce(child)
          == uint64_t(revertParent ? 0 : 1));
        CHECK(fixture.chain.state().getNativeBalance(fixture.signer)
          + uint256_t(revertParent ? 0 : 20) + receipt.burnedFee()
          == senderBefore);
        const auto contracts = fixture.chain.state().getEvmContracts();
        CHECK((std::find(contracts.begin(), contracts.end(), child) != contracts.end())
          == !revertParent);
      }
    }
  }
}

TEST_CASE("Signed invalid runtime creation burns its full gas limit and rolls back endowment",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  auto checkExceptionalCreation = [](const std::string& name, const Bytes& initcode) {
    SignedFixture fixture(name);
    const Address destination = generateContractAddress(uint64_t(0), fixture.signer);
    REQUIRE(destination == bytes::hex("0x060cc26038e69d73552679103271eca6e37d4ce6"));
    const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);
    const auto receipt = fixture.apply(std::nullopt, initcode, 0, 10, uint256_t(11));
    CHECK_FALSE(receipt.succeeded);
    // EIP-170 and EIP-3541 both require an exceptional abort, which consumes
    // the whole supplied create-transaction gas. The failed endowment is
    // restored to the sender and the fixed-price fee is burned.
    CHECK(receipt.gasUsed == uint64_t(1'000'000));
    CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 1);
    CHECK(fixture.chain.state().getNativeBalance(fixture.signer)
      == senderBefore - receipt.burnedFee());
    CHECK(fixture.chain.state().getNativeNonce(destination) == 0);
    CHECK(fixture.chain.state().getNativeBalance(destination) == uint256_t(0));
    CHECK(fixture.chain.state().getContractCode(destination).empty());
    const auto contracts = fixture.chain.state().getEvmContracts();
    CHECK(std::find(contracts.begin(), contracts.end(), destination) == contracts.end());
  };

  SECTION("EIP-3541 reserved 0xEF runtime") {
    // Literal EIP-3541 test vector: MSTORE8(0, 0xEF); RETURN(0, 1).
    checkExceptionalCreation("evmCreateSignedReservedRuntime",
      Bytes{0x60, 0xef, 0x60, 0x00, 0x53, 0x60, 0x01, 0x60, 0x00, 0xf3});
  }
  SECTION("EIP-170 runtime of 24577 bytes") {
    // PUSH2 0x6001; RETURN(0, 24577) from fresh zeroed memory. Six initcode
    // bytes stay far below the independent EIP-3860 initcode-size ceiling.
    checkExceptionalCreation("evmCreateSignedOversizeRuntime",
      Bytes{0x61, 0x60, 0x01, 0x60, 0x00, 0xf3});
  }
}

TEST_CASE("Signed top-level CREATE destination collision burns full gas and preserves code and storage",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  SignedFixture fixture("evmCreateSignedCollision");
  const Address destination = generateContractAddress(uint64_t(0), fixture.signer);
  REQUIRE(destination == bytes::hex("0x060cc26038e69d73552679103271eca6e37d4ce6"));
  // This runtime returns storage slot zero as a 32-byte word. A read before
  // and after the signed CREATE proves that the seeded destination and its
  // storage were actually loaded and survived the failed endowment.
  const Bytes runtime{0x60, 0x00, 0x54, 0x60, 0x00, 0x52,
                      0x60, 0x20, 0x60, 0x00, 0xf3};
  const Hash codeHash = Utils::sha3(runtime);
  const Hash slot{};
  const Hash sentinel(uint256_t(33));
  const std::string snapshotPath = fixture.root + "/collision-genesis";
  {
    DB db(snapshotPath);
    DBBatch metadata;
    metadata.push_back(StrConv::stringToBytes("height_"), UintConv::uint64ToBytes(9),
                       DBPrefix::snapshotMetadata);
    metadata.push_back(StrConv::stringToBytes("timeMicros_"),
                       UintConv::uint64ToBytes(1'700'000'000'000'000ULL),
                       DBPrefix::snapshotMetadata);
    metadata.push_back(StrConv::stringToBytes("__END__"), Bytes{},
                       DBPrefix::snapshotMetadata);
    REQUIRE(db.putBatch(metadata));

    Bytes validatorRow = fixture.validatorPub;
    const auto power = IntConv::int64ToBytes(10);
    validatorRow.insert(validatorRow.end(), power.begin(), power.end());
    Account occupied(uint256_t(13), uint64_t(7));
    occupied.contractType = ContractType::EVM;
    occupied.codeHash = codeHash;
    DBBatch rows;
    rows.push_back(UintConv::uint64ToBytes(9), validatorRow, DBPrefix::validatorSets);
    rows.push_back(fixture.signer, Account(uint256_t(SignedFixture::funding), uint64_t(0)).serialize(),
                   DBPrefix::nativeAccounts);
    rows.push_back(destination, occupied.serialize(), DBPrefix::nativeAccounts);
    rows.push_back(codeHash, runtime, DBPrefix::evmContracts);
    rows.push_back(Utils::makeBytes(bytes::join(destination, slot)), sentinel,
                   DBPrefix::vmStorage);
    REQUIRE(db.putBatch(rows));
  }

  REQUIRE_NOTHROW(fixture.chain.state().initChain(
    9, 1'700'000'000ULL, {{fixture.validatorPub, 10}}, snapshotPath));
  REQUIRE(fixture.chain.state().getHeight() == 9);
  REQUIRE(fixture.chain.state().getNativeNonce(fixture.signer) == 0);
  const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);
  REQUIRE(senderBefore == uint256_t(SignedFixture::funding));
  REQUIRE(fixture.chain.state().getNativeNonce(destination) == 7);
  REQUIRE(fixture.chain.state().getNativeBalance(destination) == uint256_t(13));
  REQUIRE(fixture.chain.state().getContractCode(destination) == runtime);
  const auto contractsBefore = fixture.chain.state().getEvmContracts();
  REQUIRE(std::find(contractsBefore.begin(), contractsBefore.end(), destination) != contractsBefore.end());
  auto readSlot = [&]() {
    Gas gas(1'000'000);
    const Bytes empty;
    EncodedStaticCallMessage msg(fixture.signer, destination, gas, View<Bytes>(empty));
    return fixture.chain.state().ethCall(msg);
  };
  const Bytes expectedSlot(sentinel.begin(), sentinel.end());
  REQUIRE(readSlot() == expectedSlot);

  // STOP is valid initcode. Only the occupied destination can reject it.
  const auto receipt = fixture.apply(std::nullopt, Bytes{0x00}, 0, 10, uint256_t(11));
  CHECK_FALSE(receipt.succeeded);
  CHECK(receipt.gasUsed == uint64_t(1'000'000));
  const auto persisted = fixture.chain.storage().getTxAdditionalData(receipt.txHash);
  REQUIRE(persisted.has_value());
  CHECK(persisted->hash == receipt.txHash);
  CHECK_FALSE(persisted->succeeded);
  CHECK(persisted->gasUsed == uint64_t(1'000'000));
  CHECK(persisted->contractAddress == Address{});
  CHECK(fixture.chain.state().getHeight() == 10);
  CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 1);
  CHECK(fixture.chain.state().getNativeBalance(fixture.signer)
        == senderBefore - receipt.burnedFee());
  CHECK(fixture.chain.state().getNativeNonce(destination) == 7);
  CHECK(fixture.chain.state().getNativeBalance(destination) == uint256_t(13));
  CHECK(fixture.chain.state().getContractCode(destination) == runtime);
  const auto contractsAfter = fixture.chain.state().getEvmContracts();
  CHECK(std::find(contractsAfter.begin(), contractsAfter.end(), destination) != contractsAfter.end());
  CHECK(readSlot() == expectedSlot);
}

TEST_CASE("Signed CREATE rejects storage-only high-slot destination with full fee settlement",
          "[evm-signed-high-storage-edge]") {
  using namespace TEvmCreationPrepareValue;
  const Hash highSlot(uint256_t(1) << 255);
  const Hash sentinel(uint256_t(33));
  const Bytes initcode{0x60, 0x00, 0x60, 0x00, 0x53,
                       0x60, 0x01, 0x60, 0x00, 0xf3};

  for (const bool occupied : {true, false}) {
    DYNAMIC_SECTION((occupied ? "nonzero high slot collides" : "zero high slot admits")) {
      SignedFixture fixture(occupied ? "evmSignedHighStorageOccupied"
                                     : "evmSignedHighStorageZero");
      const Address destination = generateContractAddress(uint64_t(0), fixture.signer);
      REQUIRE(destination == bytes::hex("0x060cc26038e69d73552679103271eca6e37d4ce6"));
      const std::string genesis = fixture.root + "/high-storage-genesis";
      {
        DB db(genesis);
        DBBatch metadata;
        metadata.push_back(StrConv::stringToBytes("height_"), UintConv::uint64ToBytes(9),
                           DBPrefix::snapshotMetadata);
        metadata.push_back(StrConv::stringToBytes("timeMicros_"),
                           UintConv::uint64ToBytes(1'700'000'000'000'000ULL),
                           DBPrefix::snapshotMetadata);
        metadata.push_back(StrConv::stringToBytes("__END__"), Bytes{},
                           DBPrefix::snapshotMetadata);
        REQUIRE(db.putBatch(metadata));

        Bytes validatorRow = fixture.validatorPub;
        const auto power = IntConv::int64ToBytes(10);
        validatorRow.insert(validatorRow.end(), power.begin(), power.end());
        DBBatch rows;
        rows.push_back(UintConv::uint64ToBytes(9), validatorRow, DBPrefix::validatorSets);
        rows.push_back(fixture.signer, Account(uint256_t(SignedFixture::funding), uint64_t(0)).serialize(),
                       DBPrefix::nativeAccounts);
        rows.push_back(destination, Account(uint256_t(13), uint64_t(0)).serialize(),
                       DBPrefix::nativeAccounts);
        rows.push_back(Utils::makeBytes(bytes::join(destination, highSlot)),
                       occupied ? sentinel : Hash{}, DBPrefix::vmStorage);
        REQUIRE(db.putBatch(rows));
      }

      REQUIRE_NOTHROW(fixture.chain.state().initChain(
        9, 1'700'000'000ULL, {{fixture.validatorPub, 10}}, genesis));
      REQUIRE(fixture.chain.state().getNativeNonce(destination) == 0);
      REQUIRE(fixture.chain.state().getNativeBalance(destination) == uint256_t(13));
      REQUIRE(fixture.chain.state().getContractCode(destination).empty());
      const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);
      REQUIRE(senderBefore == uint256_t(SignedFixture::funding));

      const auto receipt = fixture.apply(std::nullopt, initcode, 0, 10, uint256_t(11));
      CHECK(receipt.succeeded == !occupied);
      CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 1);
      CHECK(fixture.chain.state().getNativeBalance(fixture.signer)
            + receipt.burnedFee() + uint256_t(occupied ? 0 : 11)
            == senderBefore);
      CHECK(fixture.chain.state().getNativeNonce(destination) == (occupied ? 0 : 1));
      CHECK(fixture.chain.state().getNativeBalance(destination)
            == uint256_t(occupied ? 13 : 24));
      CHECK(fixture.chain.state().getContractCode(destination)
            == (occupied ? Bytes{} : Bytes{0x00}));
      const auto persisted = fixture.chain.storage().getTxAdditionalData(receipt.txHash);
      REQUIRE(persisted.has_value());
      CHECK(persisted->succeeded == !occupied);
      CHECK(persisted->gasUsed == receipt.gasUsed);
      CHECK(persisted->contractAddress == (occupied ? Address{} : destination));
      if (occupied) CHECK(receipt.gasUsed == uint64_t(1'000'000));
      else CHECK(receipt.gasUsed < uint64_t(1'000'000));

      const std::string after = fixture.root + "/high-storage-after";
      fixture.chain.state().saveSnapshot(after);
      const auto words = DB(after).getBatch(DBPrefix::vmStorage);
      CHECK(std::any_of(words.begin(), words.end(), [&](const DBEntry& row) {
        return row.key == Utils::makeBytes(bytes::join(destination, highSlot)) &&
               row.value == Utils::makeBytes(occupied ? sentinel : Hash{});
      }));
    }
  }
}

TEST_CASE("State estimateGas simulation leaves no zero-hash durable call trace",
          "[evm-simulation-trace-prereq]") {
  using namespace TEvmCreationPrepareValue;
  std::string root;
  {
    SignedFixture fixture("evmCreateEstimateGasTraceDiscard");
    root = fixture.root;
    REQUIRE(fixture.chain.storage().getIndexingMode() == IndexingMode::RPC_TRACE);
    const Hash simulatedTxHash{};
    REQUIRE_FALSE(fixture.chain.storage().getCallTrace(simulatedTxHash).has_value());
    const Address destination = generateContractAddress(uint64_t(0), fixture.signer);
    const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);
    Gas simulationGas(1'000'000);
    const Bytes initcode = signedChildInitcode();
    EncodedCreateMessage simulation(fixture.signer, simulationGas,
      uint256_t(11), View<Bytes>(initcode));
    REQUIRE(fixture.chain.state().estimateGas(EncodedMessageVariant{simulation}) > 0);
    CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 0);
    CHECK(fixture.chain.state().getNativeBalance(fixture.signer) == senderBefore);
    CHECK(fixture.chain.state().getNativeNonce(destination) == 0);
    CHECK(fixture.chain.state().getNativeBalance(destination) == uint256_t(0));
    CHECK_FALSE(fixture.chain.storage().getCallTrace(simulatedTxHash).has_value());
  }
  // Reopen the closed RocksDB handle and inspect the exact raw trace key;
  // decoding absence alone would miss a persisted but malformed record.
  const DB reopened(root + "/blocksDb/", DB::OpenMode::ReadOnly);
  CHECK(reopened.get(Hash{}, DBPrefix::txToCallTrace).empty());
}

TEST_CASE("Signed constructor-nested CREATE settles value and simulation discards its effects",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const Address expectedParent = bytes::hex("0x060cc26038e69d73552679103271eca6e37d4ce6");
  const Address expectedChild = bytes::hex("0x2d879b405b7a86b674ff5256e84ad905b95b4e72");

  for (const bool revertParent : {false, true}) {
    DYNAMIC_SECTION((revertParent ? "constructor rollback" : "constructor success")) {
      SignedFixture fixture(revertParent
        ? "evmCreateNestedConstructorRevert" : "evmCreateNestedConstructorSuccess");
      const Address parent = generateContractAddress(uint64_t(0), fixture.signer);
      const Address child = generateContractAddress(uint64_t(1), parent);
      REQUIRE(parent == expectedParent);
      REQUIRE(child == expectedChild);
      const Bytes initcode = constructorWithNestedCreate(revertParent);
      const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);

      if (!revertParent) {
        Gas simulationGas(1'000'000);
        EncodedCreateMessage simulation(fixture.signer, simulationGas,
          uint256_t(20), View<Bytes>(initcode));
        REQUIRE(fixture.chain.state().estimateGas(EncodedMessageVariant{simulation}) > 0);
        // estimateGas executes the same constructor and nested CREATE through
        // ContractHost::simulate, whose discard must remove both accounts,
        // endowment transfers and the creator nonce before real inclusion.
        CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 0);
        CHECK(fixture.chain.state().getNativeNonce(parent) == 0);
        CHECK(fixture.chain.state().getNativeNonce(child) == 0);
        CHECK(fixture.chain.state().getNativeBalance(fixture.signer) == senderBefore);
        CHECK(fixture.chain.state().getNativeBalance(parent) == uint256_t(0));
        CHECK(fixture.chain.state().getNativeBalance(child) == uint256_t(0));
        CHECK(fixture.chain.state().getContractCode(parent).empty());
        CHECK(fixture.chain.state().getContractCode(child).empty());
        CHECK(fixture.chain.state().getEvmContracts().empty());
      }

      const auto receipt = fixture.apply(std::nullopt, initcode, 0, 10, uint256_t(20));
      CHECK(receipt.succeeded == !revertParent);
      CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 1);
      CHECK(fixture.chain.state().getNativeBalance(fixture.signer)
        + uint256_t(revertParent ? 0 : 20) + receipt.burnedFee()
        == senderBefore);
      CHECK(fixture.chain.state().getNativeNonce(parent) == uint64_t(revertParent ? 0 : 2));
      CHECK(fixture.chain.state().getNativeNonce(child) == uint64_t(revertParent ? 0 : 1));
      CHECK(fixture.chain.state().getNativeBalance(parent)
        == uint256_t(revertParent ? 0 : 9));
      CHECK(fixture.chain.state().getNativeBalance(child)
        == uint256_t(revertParent ? 0 : 11));
      CHECK(fixture.chain.state().getContractCode(parent)
        == (revertParent ? Bytes{} : Bytes{0x00}));
      CHECK(fixture.chain.state().getContractCode(child)
        == (revertParent ? Bytes{} : Bytes{0x00}));
      const auto contracts = fixture.chain.state().getEvmContracts();
      CHECK((std::find(contracts.begin(), contracts.end(), parent) != contracts.end())
        == !revertParent);
      CHECK((std::find(contracts.begin(), contracts.end(), child) != contracts.end())
        == !revertParent);
    }
  }
}

TEST_CASE("Child constructor callback transfers into its in-progress parent",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  for (const bool revertParent : {false, true}) {
    DYNAMIC_SECTION((revertParent ? "enclosing constructor revert" : "successful callback")) {
      SignedFixture fixture(revertParent ? "evmCreateChildCallbackRevert"
                                         : "evmCreateChildCallbackSuccess");
      const Address parent = generateContractAddress(uint64_t(0), fixture.signer);
      const Address child = generateContractAddress(uint64_t(1), parent);
      REQUIRE(parent == bytes::hex("0x060cc26038e69d73552679103271eca6e37d4ce6"));
      REQUIRE(child == bytes::hex("0x2d879b405b7a86b674ff5256e84ad905b95b4e72"));
      const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);
      const auto receipt = fixture.apply(std::nullopt, constructorWithNestedCallback(revertParent),
                                         0, 10, uint256_t(20));
      CHECK(receipt.succeeded == !revertParent);
      CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 1);
      CHECK(fixture.chain.state().getNativeNonce(parent) == uint64_t(revertParent ? 0 : 2));
      CHECK(fixture.chain.state().getNativeNonce(child) == uint64_t(revertParent ? 0 : 1));
      // The parent starts with 20, sends 11 to its child, then receives one
      // back through the child's host CALL while its own constructor runs.
      // Parent revert must remove both accounts and the callback transfer.
      CHECK(fixture.chain.state().getNativeBalance(parent)
        == uint256_t(revertParent ? 0 : 10));
      CHECK(fixture.chain.state().getNativeBalance(child)
        == uint256_t(revertParent ? 0 : 10));
      CHECK(fixture.chain.state().getNativeBalance(fixture.signer)
        + uint256_t(revertParent ? 0 : 20) + receipt.burnedFee()
        == senderBefore);
      CHECK(fixture.chain.state().getContractCode(parent)
        == (revertParent ? Bytes{} : Bytes{0x00}));
      CHECK(fixture.chain.state().getContractCode(child)
        == (revertParent ? Bytes{} : Bytes{0x00}));
      const auto contracts = fixture.chain.state().getEvmContracts();
      CHECK((std::find(contracts.begin(), contracts.end(), parent) != contracts.end())
        == !revertParent);
      CHECK((std::find(contracts.begin(), contracts.end(), child) != contracts.end())
        == !revertParent);
    }
  }
}

TEST_CASE("Signed nested CREATE replays identically from a saved State snapshot",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  const bool salted = GENERATE(false, true);
  CAPTURE(salted);
  SignedFixture fixture(salted ? "evmCreate2DeterministicReplay" : "evmCreateDeterministicReplay");
  const Address parent = generateContractAddress(uint64_t(0), fixture.signer);
  const Address child = salted
    ? generateContractAddress(parent, Hash(uint256_t(7)), signedChildInitcode())
    : generateContractAddress(uint64_t(1), parent);
  REQUIRE(parent == bytes::hex("0x060cc26038e69d73552679103271eca6e37d4ce6"));
  REQUIRE(child == bytes::hex(salted ? "0xe2edbf9e7011b15258fc5b6f27dc5369b8203068"
                                     : "0x2d879b405b7a86b674ff5256e84ad905b95b4e72"));
  const Bytes runtime = nestedRuntime(salted, false);
  const auto deployment = fixture.apply(std::nullopt, initcodeForRuntime(runtime),
                                        0, 10, uint256_t(0));
  REQUIRE(deployment.succeeded);
  REQUIRE(fixture.chain.state().getHeight() == 10);
  REQUIRE(fixture.chain.state().getNativeNonce(parent) == 1);
  REQUIRE(fixture.chain.state().getContractCode(parent) == runtime);
  REQUIRE(fixture.chain.state().getNativeNonce(child) == 0);
  REQUIRE(fixture.chain.state().getNativeBalance(child) == uint256_t(0));

  const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);
  const std::string beforePath = fixture.root + "/before-nested-create";
  REQUIRE_NOTHROW(fixture.chain.state().saveSnapshot(beforePath));

  // A successful writable simulation returns the expected child identity and
  // throws away the endowment, nonce, code and account changes.
  Gas simulationGas(1'000'000);
  const Bytes input;
  EncodedCallMessage message(fixture.signer, parent, simulationGas, uint256_t(20), input);
  Bytes expectedAddress(12, 0);
  expectedAddress.insert(expectedAddress.end(), child.begin(), child.end());
  REQUIRE(fixture.chain.state().ethCall(EncodedMessageVariant{message}, std::nullopt)
          == expectedAddress);
  const auto afterSimulation = fixture.root + "/after-simulation";
  fixture.chain.state().saveSnapshot(afterSimulation);
  {
    const DB original(beforePath);
    const DB discarded(afterSimulation);
    for (const Bytes& prefix : {DBPrefix::nativeAccounts, DBPrefix::contracts,
                                DBPrefix::vmStorage, DBPrefix::evmContracts}) {
      CHECK(sameSnapshotPrefix(original, discarded, prefix));
    }
  }

  // Apply one deterministic signed height-11 body and retain its observable
  // state and consensus snapshot before restoring the height-10 snapshot.
  const auto first = fixture.apply(parent, Bytes{}, 1, 11, uint256_t(20));
  REQUIRE(first.succeeded);
  REQUIRE(fixture.chain.state().getHeight() == 11);
  const uint256_t senderAfter = fixture.chain.state().getNativeBalance(fixture.signer);
  CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 2);
  CHECK(fixture.chain.state().getNativeNonce(parent) == 2);
  CHECK(fixture.chain.state().getNativeNonce(child) == 1);
  CHECK(fixture.chain.state().getNativeBalance(parent) == uint256_t(9));
  CHECK(fixture.chain.state().getNativeBalance(child) == uint256_t(11));
  CHECK(senderAfter + uint256_t(20) + first.burnedFee() == senderBefore);
  CHECK(fixture.chain.state().getContractCode(parent) == runtime);
  CHECK(fixture.chain.state().getContractCode(child) == Bytes{0x00});
  const auto firstContracts = fixture.chain.state().getEvmContracts();
  CHECK(std::find(firstContracts.begin(), firstContracts.end(), child) != firstContracts.end());
  const std::string firstPath = fixture.root + "/first-nested-create";
  REQUIRE_NOTHROW(fixture.chain.state().saveSnapshot(firstPath));

  REQUIRE_NOTHROW(fixture.chain.state().loadSnapshot(beforePath, false));
  REQUIRE(fixture.chain.state().getHeight() == 10);
  CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 1);
  CHECK(fixture.chain.state().getNativeBalance(fixture.signer) == senderBefore);
  CHECK(fixture.chain.state().getNativeNonce(parent) == 1);
  CHECK(fixture.chain.state().getNativeBalance(parent) == uint256_t(0));
  CHECK(fixture.chain.state().getNativeNonce(child) == 0);
  CHECK(fixture.chain.state().getNativeBalance(child) == uint256_t(0));
  CHECK(fixture.chain.state().getContractCode(child).empty());
  const auto beforeContracts = fixture.chain.state().getEvmContracts();
  CHECK(std::find(beforeContracts.begin(), beforeContracts.end(), child) == beforeContracts.end());

  const auto replayed = fixture.apply(parent, Bytes{}, 1, 11, uint256_t(20));
  REQUIRE(replayed.succeeded);
  CHECK(replayed.gasUsed == first.gasUsed);
  CHECK(fixture.chain.state().getHeight() == 11);
  CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 2);
  CHECK(fixture.chain.state().getNativeBalance(fixture.signer) == senderAfter);
  CHECK(fixture.chain.state().getNativeNonce(parent) == 2);
  CHECK(fixture.chain.state().getNativeBalance(parent) == uint256_t(9));
  CHECK(fixture.chain.state().getNativeNonce(child) == 1);
  CHECK(fixture.chain.state().getNativeBalance(child) == uint256_t(11));
  CHECK(fixture.chain.state().getContractCode(parent) == runtime);
  CHECK(fixture.chain.state().getContractCode(child) == Bytes{0x00});
  CHECK(fixture.chain.state().getEvmContracts() == firstContracts);
  const std::string replayPath = fixture.root + "/replayed-nested-create";
  REQUIRE_NOTHROW(fixture.chain.state().saveSnapshot(replayPath));
  const DB firstSnapshot(firstPath);
  const DB replaySnapshot(replayPath);
  for (const Bytes& prefix : {DBPrefix::nativeAccounts, DBPrefix::contracts,
                              DBPrefix::contractManager, DBPrefix::vmStorage,
                              DBPrefix::evmContracts, DBPrefix::validatorSets,
                              DBPrefix::snapshotMetadata}) {
    CAPTURE(Hex::fromBytes(prefix).get());
    CHECK(sameSnapshotPrefix(firstSnapshot, replaySnapshot, prefix));
  }
}

TEST_CASE("Signed empty-runtime creation survives snapshot load and a later replay step",
          "[evm-creation-prepare-value]") {
  using namespace TEvmCreationPrepareValue;
  SignedFixture fixture("evmCreateEmptyRuntimeSnapshot");
  const Address created = generateContractAddress(uint64_t(0), fixture.signer);
  const Bytes emptyRuntimeInitcode{0x60, 0x00, 0x60, 0x00, 0xf3};
  const uint256_t senderBefore = fixture.chain.state().getNativeBalance(fixture.signer);
  const auto createReceipt = fixture.apply(std::nullopt, emptyRuntimeInitcode,
                                           0, 10, uint256_t(11));
  REQUIRE(createReceipt.succeeded);
  CHECK(fixture.chain.state().getNativeNonce(created) == 1);
  CHECK(fixture.chain.state().getNativeBalance(created) == uint256_t(11));
  CHECK(fixture.chain.state().getContractCode(created).empty());
  CHECK(fixture.chain.state().getNativeBalance(fixture.signer)
    + uint256_t(11) + createReceipt.burnedFee() == senderBefore);
  auto contracts = fixture.chain.state().getEvmContracts();
  CHECK(std::find(contracts.begin(), contracts.end(), created) == contracts.end());

  // This is a real State writer/loader round trip; the loader checks the
  // account discriminator and code membership before publishing its state.
  const std::string firstSnapshot = fixture.root + "/empty-runtime-snapshot-1";
  REQUIRE_NOTHROW(fixture.chain.state().saveSnapshot(firstSnapshot));
  REQUIRE_NOTHROW(fixture.chain.state().loadSnapshot(firstSnapshot, false));
  CHECK(fixture.chain.state().getNativeNonce(created) == 1);
  CHECK(fixture.chain.state().getNativeBalance(created) == uint256_t(11));
  CHECK(fixture.chain.state().getContractCode(created).empty());

  // A later signed payment to the empty-code account must route as an account
  // transfer after restore. Save/load again to prove the resumed state remains
  // durable; this does not test the replay of historical blocks.
  const auto payment = fixture.apply(created, Bytes{}, 1, 11, uint256_t(3));
  REQUIRE(payment.succeeded);
  CHECK(fixture.chain.state().getNativeNonce(fixture.signer) == 2);
  CHECK(fixture.chain.state().getNativeNonce(created) == 1);
  CHECK(fixture.chain.state().getNativeBalance(created) == uint256_t(14));
  const std::string secondSnapshot = fixture.root + "/empty-runtime-snapshot-2";
  REQUIRE_NOTHROW(fixture.chain.state().saveSnapshot(secondSnapshot));
  REQUIRE_NOTHROW(fixture.chain.state().loadSnapshot(secondSnapshot, false));
  CHECK(fixture.chain.state().getNativeBalance(created) == uint256_t(14));
  CHECK(fixture.chain.state().getNativeNonce(created) == 1);
  CHECK(fixture.chain.state().getContractCode(created).empty());
  contracts = fixture.chain.state().getEvmContracts();
  CHECK(std::find(contracts.begin(), contracts.end(), created) == contracts.end());
}
