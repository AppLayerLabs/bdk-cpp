#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/contracthost.h"
#include "contract/packedmessages.h"
#include "contract/templates/mintableerc20.h"
#include "contract/templates/nativewrapper.h"
#include "contract/templates/ownable.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "bytes/hex.h"
#include "../sdktestsuite.hpp"
#include "pointer-consumer.h"

#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
Address addr(uint8_t value) {
  Bytes bytes(20, 0);
  bytes.back() = value;
  return Address(bytes);
}

Options indexedOptions(const std::string& root) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), IndexingMode::RPC_TRACE, base.getCometBFT());
}

using EventShape = std::pair<std::vector<Hash>, Bytes>;
std::vector<EventShape> eventShapes(Blockchain& chain) {
  std::vector<EventShape> shapes;
  for (const auto& event : chain.storage().events().getEvents({}, 100))
    shapes.emplace_back(event.getTopics(), event.getData());
  return shapes;
}

template<class... Args> Bytes encoded(const char* selector, const Args&... args) {
  Bytes input = Hex::toBytes(selector);
  Utils::appendBytes(input, ABI::Encoder::encodeData(args...));
  return input;
}

struct Fixture {
  explicit Fixture(const std::string& path) : chain(indexedOptions(path), path),
    vm(evmc_create_evmone(), evmc_destroy) {
    REQUIRE(vm);
    for (const auto& at : {addr(0xa1), addr(0xa2), addr(0xa3), addr(0xa4)})
      accounts.emplace(at, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(1)));
    accounts.at(addr(0xa4))->contractType = ContractType::CPP;
  }

  template<class F> decltype(auto) invoke(const Address& from, F&& call) {
    auto context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(sequence)
      .blockCoinbase(Address{}).txOrigin(from).blockHash(Hash{}).txHash(Hash(uint256_t(++sequence)))
      .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    return call(host);
  }

  Bytes call(const Address& from, const Bytes& input, const uint256_t& value = 0) {
    return invoke(from, [&](ContractHost& host) {
      Gas gas(500'000);
      const Address target = addr(0xa4);
      return host.execute(EncodedCallMessage(from, target, gas, value, input));
    });
  }

  Blockchain chain;
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm;
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  uint64_t sequence = 0;
};

struct WrapperEffects {
  uint256_t approved;
  uint256_t remaining;
  uint256_t ownerBalance;
  uint256_t recipientBalance;
  uint256_t supply;
  std::vector<EventShape> events;
  bool operator==(const WrapperEffects&) const = default;
};

WrapperEffects wrapperEffects(const std::string& root, bool loaded, bool typed) {
  Fixture fixture(root);
  const Address owner = addr(0xa1), spender = addr(0xa2), recipient = addr(0xa3), at = addr(0xa4);
  DB db(root + "/contract-db");
  fixture.contracts.emplace(at, std::make_unique<NativeWrapper>("Native", "N", uint8_t(18), at, owner, uint64_t(8080)));
  if (loaded) {
    REQUIRE(db.putBatch(fixture.contracts.at(at)->dump()));
    fixture.contracts.erase(at);
    fixture.contracts.emplace(at, std::make_unique<NativeWrapper>(at, db));
  }
  auto* token = dynamic_cast<NativeWrapper*>(fixture.contracts.at(at).get());
  REQUIRE(token);

  REQUIRE(fixture.call(owner, Hex::toBytes("d0e30db0"), uint256_t(10)).empty()); // deposit()
  REQUIRE(token->balanceOf(owner) == 10);
  const uint256_t approvalAmount(7), transferAmount(4);
  if (typed) {
    const bool approved = fixture.invoke(owner, [&](ContractHost& host) {
      Gas gas(500'000);
      PackedCallMessage<decltype(&ERC20::approve), const Address&, const uint256_t&> msg(
        owner, at, gas, uint256_t(0), *token, &ERC20::approve, spender, approvalAmount);
      return host.execute(msg);
    });
    REQUIRE(approved);
  } else {
    REQUIRE(fixture.call(owner, encoded("095ea7b3", spender, uint256_t(7)))
            == ABI::Encoder::encodeData(true)); // approve(address,uint256)
  }
  uint256_t approved;
  if (typed) {
    approved = fixture.invoke(owner, [&](ContractHost& host) {
      Gas gas(500'000);
      PackedStaticCallMessage<decltype(&ERC20::allowance), const Address&, const Address&> msg(
        owner, at, gas, *token, &ERC20::allowance, owner, spender);
      return host.execute(msg);
    });
  } else {
    approved = std::get<0>(ABI::Decoder::decodeData<uint256_t>(
      fixture.call(owner, encoded("dd62ed3e", owner, spender)))); // allowance(address,address)
  }
  REQUIRE(approved == 7);
  if (typed) {
    const bool transferred = fixture.invoke(spender, [&](ContractHost& host) {
      Gas gas(500'000);
      PackedCallMessage<decltype(&ERC20::transferFrom), const Address&, const Address&, const uint256_t&> msg(
        spender, at, gas, uint256_t(0), *token, &ERC20::transferFrom,
        owner, recipient, transferAmount);
      return host.execute(msg);
    });
    REQUIRE(transferred);
  } else {
    REQUIRE(fixture.call(spender, encoded("23b872dd", owner, recipient, uint256_t(4)))
            == ABI::Encoder::encodeData(true)); // transferFrom(address,address,uint256)
  }
  const WrapperEffects result{approved, token->allowance(owner, spender), token->balanceOf(owner),
    token->balanceOf(recipient), token->totalSupply(), eventShapes(fixture.chain)};
  REQUIRE(result.remaining == 3);
  REQUIRE(result.ownerBalance == 6);
  REQUIRE(result.recipientBalance == 4);
  REQUIRE(result.supply == 10);
  REQUIRE(result.events.size() == 3); // deposit Transfer, approve Approval, transferFrom Transfer
  return result;
}

struct OwnershipEffects {
  Address afterTransfer;
  Address afterRejectedCall;
  Address afterRenounce;
  std::vector<EventShape> events;
  bool operator==(const OwnershipEffects&) const = default;
};

OwnershipEffects ownershipEffects(const std::string& root, bool loaded, bool typed) {
  Fixture fixture(root);
  const Address owner = addr(0xa1), outsider = addr(0xa2), successor = addr(0xa3), at = addr(0xa4);
  DB db(root + "/contract-db");
  fixture.contracts.emplace(at, std::make_unique<ERC20Mintable>("Mintable", "M", uint8_t(18), at, owner, uint64_t(8080)));
  if (loaded) {
    REQUIRE(db.putBatch(fixture.contracts.at(at)->dump()));
    fixture.contracts.erase(at);
    fixture.contracts.emplace(at, std::make_unique<ERC20Mintable>(at, db));
  }
  auto* token = dynamic_cast<ERC20Mintable*>(fixture.contracts.at(at).get());
  REQUIRE(token);
  REQUIRE(token->owner() == owner);
  const auto transfer = [&](const Address& sender, const Address& next) {
    if (typed) {
      fixture.invoke(sender, [&](ContractHost& host) {
        Gas gas(500'000);
        PackedCallMessage<decltype(&Ownable::transferOwnership), const Address&> msg(
          sender, at, gas, uint256_t(0), *token, &Ownable::transferOwnership, next);
        host.execute(msg);
      });
    } else {
      REQUIRE(fixture.call(sender, encoded("f2fde38b", next)).empty());
    }
  };
  transfer(owner, successor); // transferOwnership(address)
  const Address afterTransfer = token->owner();
  REQUIRE(afterTransfer == successor);
  if (typed) {
    REQUIRE_THROWS(fixture.invoke(outsider, [&](ContractHost& host) {
      Gas gas(500'000);
      PackedCallMessage<decltype(&Ownable::renounceOwnership)> msg(
        outsider, at, gas, uint256_t(0), *token, &Ownable::renounceOwnership);
      host.execute(msg);
    }));
  } else {
    REQUIRE_THROWS(fixture.call(outsider, Hex::toBytes("715018a6")));
  }
  const Address afterRejectedCall = token->owner();
  REQUIRE(afterRejectedCall == successor);
  if (typed) {
    fixture.invoke(successor, [&](ContractHost& host) {
      Gas gas(500'000);
      PackedCallMessage<decltype(&Ownable::renounceOwnership)> msg(
        successor, at, gas, uint256_t(0), *token, &Ownable::renounceOwnership);
      host.execute(msg);
    });
  } else {
    REQUIRE(fixture.call(successor, Hex::toBytes("715018a6")).empty());
  }
  const OwnershipEffects result{afterTransfer, afterRejectedCall, token->owner(), eventShapes(fixture.chain)};
  REQUIRE(result.afterRenounce == Address{});
  REQUIRE(result.events.size() == 2); // outsider failure emits no ownership event
  return result;
}
} // namespace

TEST_CASE("Separately compiled packed member pointer dispatches on fresh and restored native contracts",
          "[regression][pointer-consumer]") {
  using ApprovePointer = decltype(&ERC20::approve);
  REQUIRE(approvePointerSize() == sizeof(ApprovePointer));
  REQUIRE(approvePointerAlign() == alignof(ApprovePointer));
  REQUIRE(sizeof(ApprovePointer) <= 64);
  const ApprovePointer pointer = &ERC20::approve;
  std::array<unsigned char, 64> local{};
  std::array<unsigned char, 64> consumer{};
  std::memcpy(local.data(), &pointer, sizeof(pointer));
  approvePointerBytes(consumer.data(), consumer.size());
  REQUIRE(consumer == local);
  for (size_t i = sizeof(pointer); i < consumer.size(); ++i) REQUIRE(consumer[i] == 0);

  for (const bool restored : {false, true}) {
    DYNAMIC_SECTION("restored=" << restored) {
      const std::string root = SDKTestSuite::createTestDumpPath(
        restored ? "pointerRestored" : "pointerFresh");
      Fixture fixture(root);
      const Address owner = addr(0xa1), spender = addr(0xa2), at = addr(0xa4);
      DB db(root + "/contract-db");
      fixture.contracts.emplace(at, std::make_unique<NativeWrapper>(
        "Native", "N", uint8_t(18), at, owner, uint64_t(8080)));
      if (restored) {
        REQUIRE(db.putBatch(fixture.contracts.at(at)->dump()));
        fixture.contracts.erase(at);
        fixture.contracts.emplace(at, std::make_unique<NativeWrapper>(at, db));
      }
      auto* token = dynamic_cast<NativeWrapper*>(fixture.contracts.at(at).get());
      REQUIRE(token);
      REQUIRE(fixture.call(owner, Hex::toBytes("d0e30db0"), uint256_t(10)).empty());
      const bool approved = fixture.invoke(owner, [&](ContractHost& host) {
        return consumerApprove(host, *token, owner, at, spender, uint256_t(7));
      });
      REQUIRE(approved);
      REQUIRE(token->allowance(owner, spender) == uint256_t(7));
      REQUIRE(fixture.call(owner, encoded("dd62ed3e", owner, spender)) ==
              ABI::Encoder::encodeData(uint256_t(7)));
      REQUIRE(eventShapes(fixture.chain).size() == 2); // deposit Transfer, approve Approval
    }
  }
}

TEST_CASE("Inherited typed pointers and encoded selectors have equal effects on fresh and loaded contracts",
          "[regression][abi-inherited-effects]") {
  const auto root = SDKTestSuite::createTestDumpPath("abi-inherited-effects");
  for (const bool loaded : {false, true}) {
    INFO("loaded " << loaded);
    const auto suffix = loaded ? "loaded" : "fresh";
    const auto wrapperTyped = wrapperEffects(root + "/wrapper-typed-" + suffix, loaded, true);
    const auto wrapperEncoded = wrapperEffects(root + "/wrapper-encoded-" + suffix, loaded, false);
    REQUIRE(wrapperTyped == wrapperEncoded);
    const auto ownerTyped = ownershipEffects(root + "/owner-typed-" + suffix, loaded, true);
    const auto ownerEncoded = ownershipEffects(root + "/owner-encoded-" + suffix, loaded, false);
    REQUIRE(ownerTyped == ownerEncoded);
  }
}
