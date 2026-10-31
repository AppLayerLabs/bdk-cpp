/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safemultiset.h"
#include "core/blockchain.h"
#include "core/storage.h"
#include "evmone/evmone.h"
#include "utils/dynamicexception.h"
#include "utils/utils.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>

#include "../../sdktestsuite.hpp"

namespace TSafeMultiSet {
  using IntSet = std::multiset<uint64_t>;

  namespace {
    // Local storage only: Blockchain::start() (CometBFT/RPC) is deliberately
    // never called for this direct ContractHost fixture.
    struct OfflineChain final : Blockchain {
      using Blockchain::Blockchain;
      Storage& storage() { return storage_; }
    };

    // Exposes the protected SafeBase registration flag so journal membership is
    // measured directly instead of being inferred from value equality.
    struct ObservableMultiSet : SafeMultiSet<uint64_t> {
      using SafeMultiSet<uint64_t>::SafeMultiSet;
      bool journaled() const { return this->registered_; }
    };

    ExecutionContext makeContext(
      ExecutionContext::Storage& slots,
      ExecutionContext::Accounts& accounts,
      ExecutionContext::Contracts& contracts,
      ExecutionContext::EVMContracts& evmContracts,
      const Address& origin
    ) {
      return ExecutionContext::Builder()
        .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
        .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
        .blockCoinbase(Address{}).txOrigin(origin).blockHash(Hash{}).txHash(Hash{})
        .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
    }
  }

  TEST_CASE(
    "SafeMultiSet swap enforces one active host and enrolls both operands",
    "[safemultiset-swap-journal]"
  ) {
    const std::string root = Utils::getTestDumpPath() + "/safeMultiSetSwapJournal";
    std::filesystem::remove_all(root);
    OfflineChain chain(SDKTestSuite::getOptionsForTest(root), "safe-multiset-swap-journal");
    std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
    REQUIRE(vm != nullptr);
    const Address origin = SDKTestSuite::chainOwnerAccount().address;

    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    accounts.emplace(origin, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(0)));

    DynamicContract ownerA(
      "SafeMultiSetOwnerA", Address(Utils::randBytes(20)),
      Address(Utils::randBytes(20)), uint64_t(8080)
    );
    DynamicContract ownerB(
      "SafeMultiSetOwnerB", Address(Utils::randBytes(20)),
      Address(Utils::randBytes(20)), uint64_t(8080)
    );

    const IntSet leftBaseline{uint64_t(1), uint64_t(1), uint64_t(2)};
    const IntSet rightBaseline{uint64_t(7), uint64_t(9)};

    SECTION("cross-host swap is rejected before either operand changes") {
      ObservableMultiSet left(&ownerA);
      ObservableMultiSet right(&ownerB);
      left.insert(uint64_t(1)); left.insert(uint64_t(1)); left.insert(uint64_t(2));
      right.insert(uint64_t(7)); right.insert(uint64_t(9));
      left.commit(); right.commit();
      left.enableRegister(); right.enableRegister();

      ExecutionContext contextA = makeContext(slots, accounts, contracts, evmContracts, origin);
      ExecutionContext contextB = makeContext(slots, accounts, contracts, evmContracts, origin);
      {
        ContractHost hostA(vm.get(), chain.storage(), Hash{}, contextA);
        ContractHost hostB(vm.get(), chain.storage(), Hash{}, contextB);
        ownerA.withHost(&hostA, [&]() {
          ownerB.withHost(&hostB, [&]() {
            // Baseline swaps here without any host check; the fix throws before
            // either markAsUsed() or value_.swap() runs.
            CHECK_THROWS_AS(left.swap(right), DynamicException);
            CHECK(left.get() == leftBaseline);
            CHECK(right.get() == rightBaseline);
            // Independently measured journal effect: neither host journal holds
            // either operand, so no one-sided enrollment occurred.
            CHECK_FALSE(left.journaled());
            CHECK_FALSE(right.journaled());
          });
        });
      }
      CHECK(left.get() == leftBaseline);
      CHECK(right.get() == rightBaseline);
      CHECK_FALSE(left.journaled());
      CHECK_FALSE(right.journaled());
    }

    SECTION("same-host swap enrolls both operands and a host rollback restores both baselines") {
      ObservableMultiSet left(&ownerA);
      ObservableMultiSet right(&ownerB);
      left.insert(uint64_t(1)); left.insert(uint64_t(1)); left.insert(uint64_t(2));
      right.insert(uint64_t(7)); right.insert(uint64_t(9));
      left.commit(); right.commit();
      left.enableRegister(); right.enableRegister();

      ExecutionContext context = makeContext(slots, accounts, contracts, evmContracts, origin);
      {
        ContractHost host(vm.get(), chain.storage(), Hash{}, context);
        ownerA.withHost(&host, [&]() {
          ownerB.withHost(&host, [&]() {
            left.swap(right);
            CHECK(left.get() == rightBaseline);
            CHECK(right.get() == leftBaseline);
            CHECK(left.journaled());
            CHECK(right.journaled());
          });
        });
        // ~ContractHost reverts every enrolled variable to its committed copy_.
      }
      CHECK(left.get() == leftBaseline);
      CHECK(right.get() == rightBaseline);
      CHECK_FALSE(left.journaled());
      CHECK_FALSE(right.journaled());
    }

    SECTION("swap with an already enrolled operand reverts both to their committed baselines") {
      ObservableMultiSet left(&ownerA);
      ObservableMultiSet right(&ownerB);
      left.insert(uint64_t(1)); left.insert(uint64_t(1)); left.insert(uint64_t(2));
      right.insert(uint64_t(7)); right.insert(uint64_t(9));
      left.commit(); right.commit();
      left.enableRegister(); right.enableRegister();

      ExecutionContext context = makeContext(slots, accounts, contracts, evmContracts, origin);
      {
        ContractHost host(vm.get(), chain.storage(), Hash{}, context);
        ownerA.withHost(&host, [&]() {
          ownerB.withHost(&host, [&]() {
            // Enroll the left operand BEFORE the swap so the pre-enrollment
            // interaction (registered_ already true) is exercised.
            left.insert(uint64_t(3));
            REQUIRE(left.journaled());
            CHECK_FALSE(right.journaled());
            left.swap(right);
            CHECK(left.journaled());
            CHECK(right.journaled());
            CHECK(left.get() == rightBaseline);
            CHECK(right.get() == (IntSet{uint64_t(1), uint64_t(1), uint64_t(2), uint64_t(3)}));
          });
        });
      }
      // Left reverts to its committed baseline (without the extra 3); right to its own.
      CHECK(left.get() == leftBaseline);
      CHECK(right.get() == rightBaseline);
      CHECK(left.get().count(uint64_t(3)) == 0);
    }

    SECTION("a committed swap survives a later failing transaction with both baselines intact") {
      ObservableMultiSet left(&ownerA);
      ObservableMultiSet right(&ownerB);
      left.insert(uint64_t(1)); left.insert(uint64_t(1)); left.insert(uint64_t(2));
      right.insert(uint64_t(7)); right.insert(uint64_t(9));
      left.commit(); right.commit();
      left.enableRegister(); right.enableRegister();

      ExecutionContext context1 = makeContext(slots, accounts, contracts, evmContracts, origin);
      {
        ContractHost host1(vm.get(), chain.storage(), Hash{}, context1);
        ownerA.withHost(&host1, [&]() {
          ownerB.withHost(&host1, [&]() {
            left.swap(right);
            // A successful transaction commits both new (swapped) baselines.
            left.commit(); right.commit();
            CHECK_FALSE(left.journaled());
            CHECK_FALSE(right.journaled());
          });
        });
      }
      CHECK(left.get() == rightBaseline);
      CHECK(right.get() == leftBaseline);
      CHECK(left.get().count(uint64_t(7)) == 1);
      CHECK(left.get().count(uint64_t(9)) == 1);
      CHECK(right.get().count(uint64_t(1)) == 2);
      CHECK(right.get().count(uint64_t(2)) == 1);

      ExecutionContext context2 = makeContext(slots, accounts, contracts, evmContracts, origin);
      {
        ContractHost host2(vm.get(), chain.storage(), Hash{}, context2);
        CHECK_THROWS_AS(
          ownerA.withHost(&host2, [&]() {
            ownerB.withHost(&host2, [&]() {
              // Later transaction mutates both operands, then fails.
              left.insert(uint64_t(11));
              right.insert(uint64_t(12));
              CHECK(left.journaled());
              CHECK(right.journaled());
              throw DynamicException("simulated later transaction failure");
            });
          }),
          DynamicException
        );
      }
      // The later failure reverts to the swapped committed baselines, not the originals.
      CHECK(left.get() == rightBaseline);
      CHECK(right.get() == leftBaseline);
      CHECK(left.get().count(uint64_t(11)) == 0);
      CHECK(right.get().count(uint64_t(12)) == 0);
      CHECK(right.get().count(uint64_t(1)) == 2);
      CHECK(left.get().count(uint64_t(7)) == 1);
    }

    SECTION("first-operand enrollment failure leaves both values and journals untouched") {
      // ownerC stays hostless while requesting registration, so its markAsUsed()
      // would throw at registerVariableUse(); the fix fails closed before that.
      DynamicContract ownerC(
        "SafeMultiSetOwnerC", Address(Utils::randBytes(20)),
        Address(Utils::randBytes(20)), uint64_t(8080)
      );
      ObservableMultiSet left(&ownerC);
      ObservableMultiSet right(&ownerB);
      left.insert(uint64_t(1)); left.commit();
      right.insert(uint64_t(2)); right.commit();
      left.enableRegister(); right.enableRegister();

      ExecutionContext context = makeContext(slots, accounts, contracts, evmContracts, origin);
      {
        ContractHost host(vm.get(), chain.storage(), Hash{}, context);
        ownerB.withHost(&host, [&]() {
          CHECK_THROWS_AS(left.swap(right), DynamicException);
          CHECK(left.get() == IntSet{uint64_t(1)});
          CHECK(right.get() == IntSet{uint64_t(2)});
          CHECK_FALSE(left.journaled());
          CHECK_FALSE(right.journaled());
        });
      }
      CHECK(left.get() == IntSet{uint64_t(1)});
      CHECK(right.get() == IntSet{uint64_t(2)});
      CHECK_FALSE(left.journaled());
      CHECK_FALSE(right.journaled());
    }

    SECTION("second-operand enrollment failure leaves both values and journals untouched") {
      DynamicContract ownerC(
        "SafeMultiSetOwnerC", Address(Utils::randBytes(20)),
        Address(Utils::randBytes(20)), uint64_t(8080)
      );
      ObservableMultiSet left(&ownerA);
      ObservableMultiSet right(&ownerC);
      left.insert(uint64_t(1)); left.commit();
      right.insert(uint64_t(2)); right.commit();
      left.enableRegister(); right.enableRegister();

      ExecutionContext context = makeContext(slots, accounts, contracts, evmContracts, origin);
      {
        ContractHost host(vm.get(), chain.storage(), Hash{}, context);
        ownerA.withHost(&host, [&]() {
          CHECK_THROWS_AS(left.swap(right), DynamicException);
          CHECK(left.get() == IntSet{uint64_t(1)});
          CHECK(right.get() == IntSet{uint64_t(2)});
          // Left must not have been enrolled one-sidedly before right failed.
          CHECK_FALSE(left.journaled());
          CHECK_FALSE(right.journaled());
        });
      }
      CHECK(left.get() == IntSet{uint64_t(1)});
      CHECK(right.get() == IntSet{uint64_t(2)});
    }

    SECTION("registration-disabled operands swap without journaling") {
      // Host-bound owners whose shouldRegister_ is false keep local swap parity:
      // the values exchange but no journal entry exists to revert.
      ObservableMultiSet left(&ownerA);
      ObservableMultiSet right(&ownerB);
      left.insert(uint64_t(1));
      right.insert(uint64_t(2));

      ExecutionContext context = makeContext(slots, accounts, contracts, evmContracts, origin);
      {
        ContractHost host(vm.get(), chain.storage(), Hash{}, context);
        ownerA.withHost(&host, [&]() {
          ownerB.withHost(&host, [&]() {
            left.swap(right);
            CHECK(left.get() == IntSet{uint64_t(2)});
            CHECK(right.get() == IntSet{uint64_t(1)});
            CHECK_FALSE(left.journaled());
            CHECK_FALSE(right.journaled());
          });
        });
      }
      CHECK(left.get() == IntSet{uint64_t(2)});
      CHECK(right.get() == IntSet{uint64_t(1)});
    }

    SECTION("self-swap is an explicit no-op even while bound to a host") {
      ObservableMultiSet value(&ownerA);
      value.insert(uint64_t(5));
      value.commit();
      value.enableRegister();

      ExecutionContext context = makeContext(slots, accounts, contracts, evmContracts, origin);
      {
        ContractHost host(vm.get(), chain.storage(), Hash{}, context);
        ownerA.withHost(&host, [&]() {
          CHECK_NOTHROW(value.swap(value));
          CHECK(value.get() == IntSet{uint64_t(5)});
          // No enrollment happens for a self-swap.
          CHECK_FALSE(value.journaled());
        });
      }
      CHECK(value.get() == IntSet{uint64_t(5)});
      CHECK_FALSE(value.journaled());
    }

    SECTION("ownerless operands retain the original local swap behavior") {
      ObservableMultiSet left;
      ObservableMultiSet right;
      left.insert(uint64_t(1));
      right.insert(uint64_t(2));
      CHECK_NOTHROW(left.swap(right));
      CHECK(left.get() == IntSet{uint64_t(2)});
      CHECK(right.get() == IntSet{uint64_t(1)});
      CHECK_FALSE(left.journaled());
      CHECK_FALSE(right.journaled());
    }
  }
}
