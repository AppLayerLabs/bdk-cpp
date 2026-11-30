// SPDX-License-Identifier: MIT

#include "libs/catch2/catch_amalgamated.hpp"

#include "bytes/cast.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"

#include "../sdktestsuite.hpp"

// The real ContractFactory callback constructs this provisional object while
// a ContractHost is live. It is never published if its constructor throws.
class ConstructorLifetimeProbe final : public DynamicContract {
  struct Lifetime {
    ~Lifetime() { ++destroyedMembers; }
  } lifetime_;
  SafeUint256_t value_{this};

public:
  static inline int destroyedMembers = 0;
  static inline bool sawUnboundHost = false;
  using ConstructorArguments = std::tuple<uint8_t>;

  ConstructorLifetimeProbe(const uint8_t& mode, const Address& self,
                         const Address& creator, const uint64_t& chainId)
    : DynamicContract("ConstructorLifetimeProbe", self, creator, chainId) {
    sawUnboundHost = getHost() == nullptr;
    value_ = uint256_t(1);
    value_.commit();
    value_.enableRegister();
    if (mode == 1) {
      // This attempts enrollment while the factory's host is live, but the
      // provisional contract has not been bound or published.
      value_ = uint256_t(2);
    }
    throw std::runtime_error("explicit pre-publication constructor failure");
  }

  ConstructorLifetimeProbe(const Address& self, const DB& db)
    : DynamicContract(self, db) {
    registerContractFunctions();
  }

  static void registerContract() {
    DynamicContract::registerContractMethods<ConstructorLifetimeProbe>(
      std::vector<std::string>{"mode"});
  }

  DBBatch dump() const override { return BaseContract::dump(); }

protected:
  void registerContractFunctions() override {}
};

namespace {

struct ConstructorHostFixture {
  const Address sender{Hex::toBytes("0x0000000000000000000000000000000000000c01")};
  const Address destination{Hex::toBytes("0x0000000000000000000000000000000000000c02")};
  const std::string path{SDKTestSuite::createTestDumpPath("constructorLifetime")};
  const Options options{SDKTestSuite::getOptionsForTest(path)};
  Blockchain chain{options, path};
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;

  ConstructorHostFixture() {
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1000000), uint64_t(0)));
  }

  auto context() {
    return ExecutionContext::Builder().storage(slots).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(11).blockTimestamp(1).txIndex(0).blockCoinbase(Address{})
      .txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
  }
};

} // namespace

TEST_CASE("I unpublished native constructor cannot retain a live host variable",
          "[constructor-lifetime]") {
  ConstructorLifetimeProbe::registerContract();
  CreateContractFuncsType callbacks;
  ContractFactory::addAllContractFuncs<std::tuple<ConstructorLifetimeProbe>>(callbacks);
  REQUIRE(callbacks.size() == 1);
  const auto& callback = callbacks.begin()->second;
  ConstructorHostFixture fixture;

  for (const uint8_t mode : {uint8_t(0), uint8_t(1)}) {
    CAPTURE(mode);
    ConstructorLifetimeProbe::destroyedMembers = 0;
    ConstructorLifetimeProbe::sawUnboundHost = false;
    auto input = Bytes{0, 0, 0, 0};
    Utils::appendBytes(input, ABI::Encoder::encodeData<uint8_t>(mode));
    evmc_message message{};
    message.kind = EVMC_CREATE;
    message.sender = bytes::cast<evmc_address>(fixture.sender);
    message.recipient = bytes::cast<evmc_address>(fixture.destination);
    message.input_data = input.data();
    message.input_size = input.size();
    auto context = fixture.context();
    bool recoveryRequired = false;
    {
      ContractHost host(nullptr, fixture.chain.storage(), Hash{}, context,
                        ContractHost::ExecutionMode::IncludedTransaction, &recoveryRequired);
      std::string error;
      try {
        callback(message, fixture.destination, fixture.contracts,
                 fixture.options.getChainID(), &host);
      } catch (const DynamicException& ex) {
        error = ex.what();
      }
      REQUIRE(error.find("Could not construct contract") != std::string::npos);
      if (mode == 0) {
        REQUIRE(error.find("explicit pre-publication constructor failure") != std::string::npos);
      } else {
        REQUIRE(error.find("without a host") != std::string::npos);
      }
      REQUIRE(ConstructorLifetimeProbe::sawUnboundHost);
      REQUIRE(ConstructorLifetimeProbe::destroyedMembers == 1);
      REQUIRE(fixture.contracts.empty());
      host.finalize(ContractHost::Outcome::Failure);
    }
    CHECK_FALSE(recoveryRequired);
    CHECK(fixture.contracts.empty());
    CHECK(ConstructorLifetimeProbe::destroyedMembers == 1);
  }
}
