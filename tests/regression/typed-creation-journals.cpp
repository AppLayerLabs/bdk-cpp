/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contract.h"
#include "contract/executioncontext.h"

#include "bytes/hex.h"

#include <memory>
#include <string_view>
#include <utility>

namespace TTypedCreationJournals {
  // bytes::hex returns a sized initializer, not a container. Materialize it into
  // the concrete byte vector the execution-context API accepts.
  inline Bytes fromHex(std::string_view text) {
    const auto initializer = bytes::hex(text);
    Bytes result(initializer.size());
    initializer.to(result.data());
    return result;
  }

  inline ExecutionContext::Builder neutral(ExecutionContext::Accounts& accounts,
      ExecutionContext::Storage& storage, ExecutionContext::Contracts& contracts,
      ExecutionContext::EVMContracts& evmContracts) {
    return ExecutionContext::Builder()
      .accounts(accounts).storage(storage).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(Address{})
      .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0));
  }
}

TEST_CASE("Typed account-creation journal preserves a later occupant at the same address",
          "[unit][contract][typed-creation-journals][typed-creation-journals-account-occupant]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address address = bytes::hex("0x93000000000000000000000000000000000000d1");
  const Address bystander = bytes::hex("0x93000000000000000000000000000000000000d2");
  accounts.emplace(bystander, Account(5, 1));
  const Bytes bystanderBefore = accounts.at(bystander)->serialize();
  auto context = neutral(accounts, storage, contracts, code).build();

  auto checkpoint = context.checkpoint();
  {
    auto created = context.createAccount(address);
    (void)created;
  }
  REQUIRE(accounts.contains(address));

  // Keep the inserted account alive so the replacement is guaranteed to be a
  // distinct allocation; allocator address reuse must not mask the identity
  // check under test.
  NonNullUniquePtr<Account> savedAccount = std::move(accounts.at(address));
  accounts.erase(address);
  accounts.emplace(address, Account(9, 4));
  REQUIRE(savedAccount.get() != accounts.at(address).get());
  const Bytes replacementBefore = accounts.at(address)->serialize();

  checkpoint.revert();

  // The earlier creation record must remove only the account it installed; the
  // later occupant and every unrelated account survive exactly.
  REQUIRE(accounts.contains(address));
  REQUIRE(accounts.at(address)->serialize() == replacementBefore);
  REQUIRE(accounts.contains(bystander));
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
  REQUIRE(code.empty());
}

TEST_CASE("Typed code-cache insertion journal preserves a later entry for the same hash",
          "[unit][contract][typed-creation-journals]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Hash codeHash = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000000a1");
  const Bytes firstCode = fromHex("0x60016000");
  const Bytes secondCode = fromHex("0x60026000");
  auto context = neutral(accounts, storage, contracts, code).build();

  auto checkpoint = context.checkpoint();
  {
    auto cached = context.checkEVMContract(codeHash, firstCode);
    REQUIRE(cached != nullptr);
  }
  REQUIRE(code.contains(codeHash));

  // Keep the installed cache entry alive so the replacement is a distinct
  // allocation, then replace it while the insertion journal is live.
  std::shared_ptr<Bytes> savedCode = code.at(codeHash);
  code.erase(codeHash);
  auto replacement = std::make_shared<Bytes>(secondCode);
  Bytes* const replacementPtr = replacement.get();
  code.emplace(codeHash, replacement);
  REQUIRE(savedCode.get() != replacementPtr);

  checkpoint.revert();

  // The earlier cache record must remove only the entry it installed; the later
  // entry for the same code hash survives exactly.
  REQUIRE(code.contains(codeHash));
  REQUIRE(code.at(codeHash).get() == replacementPtr);
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
  REQUIRE(accounts.empty());
}

TEST_CASE("Typed native-object journal preserves a later occupant at the same address",
          "[unit][contract][typed-creation-journals]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address address = bytes::hex("0x93000000000000000000000000000000000000e1");
  const Address creator = bytes::hex("0x93000000000000000000000000000000000000e2");
  accounts.emplace(creator, Account(100, 7));
  auto context = neutral(accounts, storage, contracts, code).build();

  auto checkpoint = context.checkpoint();
  context.addContract(address,
      std::make_unique<BaseContract>("TypedJournalProbe", address, creator, uint64_t(1)));
  REQUIRE(contracts.contains(address));
  REQUIRE(accounts.contains(address));

  // Keep the published object alive so the replacement is a distinct
  // allocation; allocator address reuse must not mask the identity check.
  std::unique_ptr<BaseContract> savedContract = std::move(contracts.at(address));
  contracts.erase(address);
  auto replacement = std::make_unique<BaseContract>("TypedJournalReplacement", address, creator, uint64_t(1));
  BaseContract* const replacementPtr = replacement.get();
  contracts.emplace(address, std::move(replacement));
  REQUIRE(savedContract.get() != replacementPtr);

  checkpoint.revert();

  REQUIRE(contracts.contains(address));
  REQUIRE(contracts.at(address).get() == replacementPtr);
  REQUIRE_FALSE(accounts.contains(address));
  REQUIRE(accounts.at(creator)->balance == uint256_t(100));
  REQUIRE(storage.empty());
  REQUIRE(code.empty());
}

TEST_CASE("Two-level creation journal reverts the child without touching the enclosing frame",
          "[unit][contract][typed-creation-journals]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address creator = bytes::hex("0x93000000000000000000000000000000000000f1");
  const Address child = bytes::hex("0x93000000000000000000000000000000000000f2");
  const Address bystander = bytes::hex("0x93000000000000000000000000000000000000f3");
  accounts.emplace(creator, Account(100, 1));
  accounts.emplace(bystander, Account(42, 2));
  const Bytes creatorBefore = accounts.at(creator)->serialize();
  const Bytes bystanderBefore = accounts.at(bystander)->serialize();
  auto context = neutral(accounts, storage, contracts, code).build();

  // The enclosing frame owns the creator nonce bump.
  auto enclosing = context.checkpoint();
  context.createAccount(creator).setNonce(2);
  REQUIRE(accounts.at(creator)->nonce == uint64_t(2));

  {
    // The child frame owns its own account/value effects only.
    auto childCheckpoint = context.checkpoint();
    context.createAccount(child).setBalance(uint256_t(7));
    REQUIRE(accounts.contains(child));
    REQUIRE(accounts.at(child)->balance == uint256_t(7));
    childCheckpoint.revert();
  }

  // Child rollback leaves the enclosing nonce bump and unrelated accounts
  // exactly as the enclosing frame established them.
  REQUIRE_FALSE(accounts.contains(child));
  REQUIRE(accounts.contains(creator));
  REQUIRE(accounts.at(creator)->nonce == uint64_t(2));
  REQUIRE(accounts.contains(bystander));
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);

  // Enclosing rollback then restores the pre-transaction creator state and
  // leaves no child or unrelated residue.
  enclosing.revert();
  REQUIRE(accounts.contains(creator));
  REQUIRE(accounts.at(creator)->serialize() == creatorBefore);
  REQUIRE_FALSE(accounts.contains(child));
  REQUIRE(accounts.contains(bystander));
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
  REQUIRE(code.empty());
}

TEST_CASE("EVM-created identity is visible before initcode without native membership and survives a later occupant",
          "[unit][contract][typed-creation-journals][typed-creation-journals-evm-identity]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address evmAddress = bytes::hex("0x9300000000000000000000000000000000000101");
  const Hash codeHash = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000001a1");
  const Bytes initcode = fromHex("0x60016000");
  const Bytes laterCode = fromHex("0x60026000");
  auto context = neutral(accounts, storage, contracts, code).build();

  auto child = context.checkpoint();
  {
    auto created = context.createAccount(evmAddress);
    created.setBalance(uint256_t(3));
    created.setNonce(1);
  }
  auto cached = context.checkEVMContract(codeHash, initcode);
  REQUIRE(cached != nullptr);

  // The EVM-created identity is visible through the account map and the code
  // cache before any initcode runs; it must not be smuggled into the native
  // contracts_ membership.
  REQUIRE(accounts.contains(evmAddress));
  REQUIRE(accounts.at(evmAddress)->balance == uint256_t(3));
  REQUIRE(accounts.at(evmAddress)->nonce == uint64_t(1));
  REQUIRE(code.contains(codeHash));
  REQUIRE(code.at(codeHash).get() == cached.get());
  REQUIRE_FALSE(contracts.contains(evmAddress));
  REQUIRE(contracts.empty());

  // Replace both journaled resources with later occupants while the child
  // insertion records are still live.
  NonNullUniquePtr<Account> savedAccount = std::move(accounts.at(evmAddress));
  accounts.erase(evmAddress);
  accounts.emplace(evmAddress, Account(11, 2));
  Account* const accountReplacement = accounts.at(evmAddress).get();
  REQUIRE(savedAccount.get() != accountReplacement);

  std::shared_ptr<Bytes> savedCode = code.at(codeHash);
  code.erase(codeHash);
  auto laterCodeOwner = std::make_shared<Bytes>(laterCode);
  Bytes* const codeReplacement = laterCodeOwner.get();
  code.emplace(codeHash, laterCodeOwner);
  REQUIRE(savedCode.get() != codeReplacement);

  child.revert();

  // Only the exact objects installed by this child are removed; the later
  // occupants survive and every unrelated map stays untouched.
  REQUIRE(accounts.contains(evmAddress));
  REQUIRE(accounts.at(evmAddress).get() == accountReplacement);
  REQUIRE(accounts.at(evmAddress)->balance == uint256_t(11));
  REQUIRE(code.contains(codeHash));
  REQUIRE(code.at(codeHash).get() == codeReplacement);
  REQUIRE(contracts.empty());
  REQUIRE(storage.empty());
}

TEST_CASE("Caught child failure restores beneficiary presence and value while preserving a later occupant",
          "[unit][contract][typed-creation-journals][typed-creation-journals-caught-failure]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address creator = bytes::hex("0x9300000000000000000000000000000000000201");
  const Address existingBeneficiary = bytes::hex("0x9300000000000000000000000000000000000202");
  const Address freshBeneficiary = bytes::hex("0x9300000000000000000000000000000000000203");
  const Address freshGone = bytes::hex("0x9300000000000000000000000000000000000204");
  const Address bystander = bytes::hex("0x9300000000000000000000000000000000000205");
  accounts.emplace(creator, Account(100, 1));
  accounts.emplace(existingBeneficiary, Account(7, 3));
  accounts.emplace(bystander, Account(42, 2));
  const Bytes existingBefore = accounts.at(existingBeneficiary)->serialize();
  const Bytes bystanderBefore = accounts.at(bystander)->serialize();
  auto context = neutral(accounts, storage, contracts, code).build();

  // The enclosing frame owns the creator nonce bump.
  auto enclosing = context.checkpoint();
  context.createAccount(creator).setNonce(2);

  // Declared outside the child block so the post-rollback assertions can still
  // name the later occupant installed while the child journal was live.
  Account* freshReplacement = nullptr;
  {
    // The child frame owns only account/value effects.
    auto child = context.checkpoint();
    context.transferBalance(creator, existingBeneficiary, uint256_t(10));
    context.transferBalance(creator, freshBeneficiary, uint256_t(5));
    context.transferBalance(creator, freshGone, uint256_t(3));
    REQUIRE(accounts.at(existingBeneficiary)->balance == uint256_t(17));
    REQUIRE(accounts.at(freshBeneficiary)->balance == uint256_t(5));
    REQUIRE(accounts.at(freshGone)->balance == uint256_t(3));

    // A later occupant replaces the account installed by the child.
    NonNullUniquePtr<Account> savedFresh = std::move(accounts.at(freshBeneficiary));
    accounts.erase(freshBeneficiary);
    accounts.emplace(freshBeneficiary, Account(77, 9));
    freshReplacement = accounts.at(freshBeneficiary).get();
    REQUIRE(savedFresh.get() != freshReplacement);

    // The child fails and the enclosing frame catches the rollback.
    child.revert();
  }

  // Preexisting beneficiary presence/value is restored exactly; the untouched
  // fresh beneficiary created by the child is gone again.
  REQUIRE(accounts.contains(existingBeneficiary));
  REQUIRE(accounts.at(existingBeneficiary)->serialize() == existingBefore);
  REQUIRE_FALSE(accounts.contains(freshGone));
  // The later occupant of the child-installed address survives the rollback.
  REQUIRE(accounts.contains(freshBeneficiary));
  REQUIRE(accounts.at(freshBeneficiary).get() == freshReplacement);
  REQUIRE(accounts.at(freshBeneficiary)->balance == uint256_t(77));

  // The enclosing nonce bump survives the child failure and every unrelated
  // account remains exactly as the enclosing frame established it.
  REQUIRE(accounts.contains(creator));
  REQUIRE(accounts.at(creator)->balance == uint256_t(100));
  REQUIRE(accounts.at(creator)->nonce == uint64_t(2));
  REQUIRE(accounts.contains(bystander));
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
  REQUIRE(code.empty());

  enclosing.revert();
  REQUIRE(accounts.at(creator)->balance == uint256_t(100));
  REQUIRE(accounts.at(creator)->nonce == uint64_t(1));
}

TEST_CASE("Mixed native and EVM child failure preserves later occupants and removes only the child's native object",
          "[unit][contract][typed-creation-journals][typed-creation-journals-mixed-failure]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address creator = bytes::hex("0x9300000000000000000000000000000000000301");
  const Address bystander = bytes::hex("0x9300000000000000000000000000000000000302");
  const Address nativeAddress = bytes::hex("0x9300000000000000000000000000000000000303");
  const Address evmAddress = bytes::hex("0x9300000000000000000000000000000000000304");
  const Hash codeHash = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000003a1");
  const Bytes evmCode = fromHex("0x60036000");
  const Bytes laterCode = fromHex("0x60046000");
  accounts.emplace(creator, Account(100, 1));
  accounts.emplace(bystander, Account(42, 2));
  const Bytes creatorBefore = accounts.at(creator)->serialize();
  const Bytes bystanderBefore = accounts.at(bystander)->serialize();
  auto context = neutral(accounts, storage, contracts, code).build();

  auto child = context.checkpoint();
  context.addContract(nativeAddress,
      std::make_unique<BaseContract>("MixedFailureNative", nativeAddress, creator, uint64_t(1)));
  context.createAccount(evmAddress);
  context.checkEVMContract(codeHash, evmCode);
  REQUIRE(contracts.contains(nativeAddress));
  REQUIRE(accounts.contains(nativeAddress));
  REQUIRE(accounts.contains(evmAddress));
  REQUIRE(code.contains(codeHash));
  REQUIRE_FALSE(contracts.contains(evmAddress));

  NonNullUniquePtr<Account> savedNative = std::move(accounts.at(nativeAddress));
  accounts.erase(nativeAddress);
  accounts.emplace(nativeAddress, Account(9, 4));
  Account* const nativeReplacement = accounts.at(nativeAddress).get();
  REQUIRE(savedNative.get() != nativeReplacement);

  NonNullUniquePtr<Account> savedEvm = std::move(accounts.at(evmAddress));
  accounts.erase(evmAddress);
  accounts.emplace(evmAddress, Account(13, 5));
  Account* const evmReplacement = accounts.at(evmAddress).get();
  REQUIRE(savedEvm.get() != evmReplacement);

  std::shared_ptr<Bytes> savedCode = code.at(codeHash);
  code.erase(codeHash);
  auto laterCodeOwner = std::make_shared<Bytes>(laterCode);
  Bytes* const codeReplacement = laterCodeOwner.get();
  code.emplace(codeHash, laterCodeOwner);
  REQUIRE(savedCode.get() != codeReplacement);

  child.revert();

  // The child's native membership is destroyed, but the later account and code
  // occupants survive and no unrelated state is touched.
  REQUIRE_FALSE(contracts.contains(nativeAddress));
  REQUIRE(accounts.contains(nativeAddress));
  REQUIRE(accounts.at(nativeAddress).get() == nativeReplacement);
  REQUIRE(accounts.contains(evmAddress));
  REQUIRE(accounts.at(evmAddress).get() == evmReplacement);
  REQUIRE(code.contains(codeHash));
  REQUIRE(code.at(codeHash).get() == codeReplacement);
  REQUIRE(accounts.contains(creator));
  REQUIRE(accounts.at(creator)->serialize() == creatorBefore);
  REQUIRE(accounts.contains(bystander));
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);
  REQUIRE(storage.empty());
}

TEST_CASE("Typed storage-removal journal restores a preexisting slot and removes only an absent insertion",
          "[unit][contract][typed-creation-journals][typed-creation-journals-storage-removal]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address address = bytes::hex("0x9300000000000000000000000000000000000401");
  const Address bystander = bytes::hex("0x9300000000000000000000000000000000000402");
  const Hash preexistingSlot = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000004b1");
  const Hash absentSlot = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000004b2");
  const Hash untouchedSlot = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000004b3");
  const Hash originalValue = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000004c1");
  const Hash rewrittenValue = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000004c2");
  const Hash absentValue = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000004c3");
  accounts.emplace(bystander, Account(1, 1));
  auto context = neutral(accounts, storage, contracts, code).build();

  // Establish a committed preexisting slot outside the checkpoint under test.
  context.storeStorage(address, preexistingSlot, originalValue);
  context.commit();
  REQUIRE(context.retrieve(address, preexistingSlot) == originalValue);

  auto checkpoint = context.checkpoint();
  context.storeStorage(address, preexistingSlot, rewrittenValue);
  context.storeStorage(address, absentSlot, absentValue);
  REQUIRE(context.retrieve(address, preexistingSlot) == rewrittenValue);
  REQUIRE(context.retrieve(address, absentSlot) == absentValue);
  REQUIRE(context.retrieve(address, untouchedSlot) == Hash());

  checkpoint.revert();

  // The rewritten slot returns to its exact prior value; the absent-slot
  // insertion is removed; an untouched slot is never materialized.
  REQUIRE(context.retrieve(address, preexistingSlot) == originalValue);
  REQUIRE(context.retrieve(address, absentSlot) == Hash());
  REQUIRE(context.retrieve(address, untouchedSlot) == Hash());
  REQUIRE(storage.size() == 1u);
  REQUIRE(accounts.contains(bystander));
  REQUIRE(contracts.empty());
  REQUIRE(code.empty());
}

TEST_CASE("Shared code cache survives root finalization without erasing committed accounts",
          "[unit][contract][typed-creation-journals][typed-creation-journals-root-finalization]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address first = bytes::hex("0x9300000000000000000000000000000000000501");
  const Address second = bytes::hex("0x9300000000000000000000000000000000000502");
  const Address discarded = bytes::hex("0x9300000000000000000000000000000000000503");
  const Hash codeHash = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000005a1");
  const Bytes initcode = fromHex("0x60056000");
  auto context = neutral(accounts, storage, contracts, code).build();

  auto cached = context.checkEVMContract(codeHash, initcode);
  auto secondLookup = context.checkEVMContract(codeHash, fromHex("0x60066000"));
  REQUIRE(cached != nullptr);
  REQUIRE(secondLookup.get() == cached.get());
  context.createAccount(first).setCode(cached, codeHash);
  context.createAccount(second).setCode(cached, codeHash);

  {
    auto child = context.checkpoint();
    context.createAccount(discarded);
    child.revert();
  }
  REQUIRE_FALSE(accounts.contains(discarded));

  // Root commit drops the undo records, so the shared code entry and the
  // accounts that reference it are final.
  context.commit();
  REQUIRE(accounts.contains(first));
  REQUIRE(accounts.contains(second));
  REQUIRE(accounts.at(first)->codeHash == codeHash);
  REQUIRE(accounts.at(second)->codeHash == codeHash);
  REQUIRE(accounts.at(first)->code.get() == cached.get());
  REQUIRE(accounts.at(second)->code.get() == cached.get());
  REQUIRE(code.contains(codeHash));
  REQUIRE(code.at(codeHash).get() == cached.get());

  // Root abort after commit must not erase already-finalized shared state.
  context.revert();
  REQUIRE(accounts.contains(first));
  REQUIRE(accounts.contains(second));
  REQUIRE(accounts.at(first)->code.get() == cached.get());
  REQUIRE(accounts.at(second)->code.get() == cached.get());
  REQUIRE(code.contains(codeHash));
  REQUIRE(code.at(codeHash).get() == cached.get());
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
}

#if defined(BDK_EXECUTIONCONTEXT_DESTRUCTION_JOURNAL)
TEST_CASE("Reversible destruction registration is distinct from native membership and restores the earlier registration",
          "[unit][contract][typed-creation-journals][typed-creation-journals-destruction]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address victim = bytes::hex("0x9300000000000000000000000000000000000601");
  const Address bystander = bytes::hex("0x9300000000000000000000000000000000000602");
  accounts.emplace(victim, Account(4, 2));
  accounts.emplace(bystander, Account(9, 3));
  const Bytes victimBefore = accounts.at(victim)->serialize();
  const Bytes bystanderBefore = accounts.at(bystander)->serialize();
  auto context = neutral(accounts, storage, contracts, code).build();

  // The victim is an account without any native C++ object: destruction
  // registration must not depend on, create or detach native membership.
  REQUIRE_FALSE(contracts.contains(victim));

  {
    auto child = context.checkpoint();
    context.registerDestruction(victim);
    REQUIRE(context.isDestructed(victim));
    REQUIRE_FALSE(contracts.contains(victim));
    REQUIRE(accounts.contains(victim));
    REQUIRE(accounts.at(victim)->serialize() == victimBefore);
    child.revert();
  }
  REQUIRE_FALSE(context.isDestructed(victim));
  REQUIRE(accounts.at(victim)->serialize() == victimBefore);

  // Rollback of the later registration restores the earlier registration that
  // it superseded instead of erasing the address.
  auto outer = context.checkpoint();
  context.registerDestruction(victim);
  REQUIRE(context.isDestructed(victim));
  {
    auto inner = context.checkpoint();
    context.registerDestruction(victim);
    REQUIRE(context.isDestructed(victim));
    inner.revert();
  }
  REQUIRE(context.isDestructed(victim));
  REQUIRE_FALSE(contracts.contains(victim));
  outer.revert();
  REQUIRE_FALSE(context.isDestructed(victim));

  // Root finalization clears the transaction-scoped registry.
  context.registerDestruction(victim);
  REQUIRE(context.isDestructed(victim));
  context.commit();
  REQUIRE_FALSE(context.isDestructed(victim));
  REQUIRE(accounts.contains(victim));
  REQUIRE(accounts.at(victim)->serialize() == victimBefore);
  REQUIRE(accounts.contains(bystander));
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
  REQUIRE(code.empty());
}

TEST_CASE("Initcode destruction removes only the created identity and its code when the child fails",
          "[unit][contract][typed-creation-journals][typed-creation-journals-initcode-destruction]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address creator = bytes::hex("0x9300000000000000000000000000000000000701");
  const Address bystander = bytes::hex("0x9300000000000000000000000000000000000702");
  const Address evmAddress = bytes::hex("0x9300000000000000000000000000000000000703");
  const Hash codeHash = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000007a1");
  const Bytes initcode = fromHex("0x60076000");
  accounts.emplace(creator, Account(100, 1));
  accounts.emplace(bystander, Account(42, 2));
  const Bytes creatorBefore = accounts.at(creator)->serialize();
  const Bytes bystanderBefore = accounts.at(bystander)->serialize();
  auto context = neutral(accounts, storage, contracts, code).build();

  // The enclosing frame owns the creator nonce bump and survives child failure.
  auto enclosing = context.checkpoint();
  context.createAccount(creator).setNonce(2);

  {
    auto child = context.checkpoint();
    auto created = context.createAccount(evmAddress);
    created.setBalance(uint256_t(3));
    created.setNonce(1);
    context.checkEVMContract(codeHash, initcode);
    // The initcode executes SELFDESTRUCT: the created identity is registered
    // for destruction inside the same child frame.
    context.registerDestruction(evmAddress);
    REQUIRE(context.isDestructed(evmAddress));
    REQUIRE(accounts.contains(evmAddress));
    REQUIRE(code.contains(codeHash));
    REQUIRE_FALSE(contracts.contains(evmAddress));
    child.revert();
  }

  // The failed child takes its created account, code-cache entry and
  // destruction registration with it; the enclosing nonce bump remains.
  REQUIRE_FALSE(accounts.contains(evmAddress));
  REQUIRE_FALSE(code.contains(codeHash));
  REQUIRE_FALSE(context.isDestructed(evmAddress));
  REQUIRE(accounts.at(creator)->nonce == uint64_t(2));
  REQUIRE(accounts.contains(bystander));
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());

  // A fresh successful child keeps the identity and its code; nothing was
  // destroyed and no native membership was invented.
  {
    auto child = context.checkpoint();
    context.createAccount(evmAddress).setBalance(uint256_t(3));
    context.checkEVMContract(codeHash, initcode);
    child.commit();
  }
  REQUIRE(accounts.contains(evmAddress));
  REQUIRE(code.contains(codeHash));
  REQUIRE_FALSE(context.isDestructed(evmAddress));
  REQUIRE_FALSE(contracts.contains(evmAddress));

  // Enclosing rollback restores the pre-transaction creator exactly and
  // removes the successful child's account and code.
  enclosing.revert();
  REQUIRE(accounts.at(creator)->serialize() == creatorBefore);
  REQUIRE_FALSE(accounts.contains(evmAddress));
  REQUIRE_FALSE(code.contains(codeHash));
  REQUIRE_FALSE(context.isDestructed(evmAddress));
  REQUIRE(accounts.contains(bystander));
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
}

TEST_CASE("Simulation discard restores created and destructed state and keeps committed shared code",
          "[unit][contract][typed-creation-journals][typed-creation-journals-simulation-discard]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address creator = bytes::hex("0x9300000000000000000000000000000000000801");
  const Address beneficiary = bytes::hex("0x9300000000000000000000000000000000000802");
  const Address fresh = bytes::hex("0x9300000000000000000000000000000000000803");
  const Address bystander = bytes::hex("0x9300000000000000000000000000000000000804");
  const Hash sharedHash = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000008a1");
  const Hash newHash = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000008a2");
  const Hash slot = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000008b1");
  const Hash value = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000008c1");
  const Bytes sharedCode = fromHex("0x60086000");
  const Bytes newCode = fromHex("0x60096000");
  accounts.emplace(creator, Account(100, 1));
  accounts.emplace(beneficiary, Account(7, 3));
  accounts.emplace(bystander, Account(42, 2));
  const Bytes creatorBefore = accounts.at(creator)->serialize();
  const Bytes beneficiaryBefore = accounts.at(beneficiary)->serialize();
  const Bytes bystanderBefore = accounts.at(bystander)->serialize();
  auto context = neutral(accounts, storage, contracts, code).build();

  // Finalize a shared code entry before the simulated body runs.
  auto shared = context.checkEVMContract(sharedHash, sharedCode);
  REQUIRE(shared != nullptr);
  context.commit();
  REQUIRE(code.contains(sharedHash));

  // Simulated body: every kind of creation/destruction effect.
  context.createAccount(creator).setNonce(2);
  context.transferBalance(creator, beneficiary, uint256_t(10));
  auto created = context.createAccount(fresh);
  created.setBalance(uint256_t(5));
  created.setCode(context.checkEVMContract(newHash, newCode), newHash);
  context.storeStorage(fresh, slot, value);
  context.registerDestruction(beneficiary);
  REQUIRE(accounts.at(beneficiary)->balance == uint256_t(17));
  REQUIRE(context.isDestructed(beneficiary));
  REQUIRE(code.contains(newHash));

  // Simulation discard.
  context.revert();

  REQUIRE(accounts.at(creator)->serialize() == creatorBefore);
  REQUIRE(accounts.at(beneficiary)->serialize() == beneficiaryBefore);
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);
  REQUIRE_FALSE(accounts.contains(fresh));
  REQUIRE_FALSE(context.isDestructed(beneficiary));
  REQUIRE_FALSE(code.contains(newHash));
  REQUIRE(context.retrieve(fresh, slot) == Hash());
  // The pre-finalized shared code entry survives the discard unchanged.
  REQUIRE(code.contains(sharedHash));
  REQUIRE(code.at(sharedHash).get() == shared.get());
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
}

TEST_CASE("Poisoned-root rollback restores a preexisting native object and every account effect",
          "[unit][contract][typed-creation-journals][typed-creation-journals-poisoned-root]") {
  using namespace TTypedCreationJournals;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address creator = bytes::hex("0x9300000000000000000000000000000000000901");
  const Address bystander = bytes::hex("0x9300000000000000000000000000000000000902");
  const Address nativeAddress = bytes::hex("0x9300000000000000000000000000000000000903");
  const Address fresh = bytes::hex("0x9300000000000000000000000000000000000904");
  const Hash codeHash = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000009a1");
  const Hash slot = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000009b1");
  const Hash value = bytes::hex("0x00000000000000000000000000000000000000000000000000000000000009c1");
  const Bytes bodyCode = fromHex("0x600a6000");
  accounts.emplace(creator, Account(100, 1));
  accounts.emplace(bystander, Account(42, 2));
  const Bytes creatorBefore = accounts.at(creator)->serialize();
  const Bytes bystanderBefore = accounts.at(bystander)->serialize();
  auto context = neutral(accounts, storage, contracts, code).build();

  // Publish and finalize a preexisting native object before the poisoned body.
  context.addContract(nativeAddress,
      std::make_unique<BaseContract>("PoisonedRootNative", nativeAddress, creator, uint64_t(1)));
  context.commit();
  REQUIRE(contracts.contains(nativeAddress));
  REQUIRE(accounts.contains(nativeAddress));
  const Bytes nativeAccountBefore = accounts.at(nativeAddress)->serialize();

  // Poisoned root body: creation, storage, code cache and a destruction
  // registration for the preexisting native address.
  context.createAccount(creator).setNonce(2);
  context.storeStorage(creator, slot, value);
  context.checkEVMContract(codeHash, bodyCode);
  context.createAccount(fresh).setBalance(uint256_t(1));
  context.registerDestruction(nativeAddress);
  REQUIRE(context.isDestructed(nativeAddress));
  REQUIRE(contracts.contains(nativeAddress));
  REQUIRE(accounts.at(creator)->nonce == uint64_t(2));

  // Poisoned root abort.
  context.revert();

  REQUIRE(contracts.contains(nativeAddress));
  REQUIRE(accounts.contains(nativeAddress));
  REQUIRE(accounts.at(nativeAddress)->serialize() == nativeAccountBefore);
  REQUIRE_FALSE(context.isDestructed(nativeAddress));
  REQUIRE(accounts.at(creator)->serialize() == creatorBefore);
  REQUIRE_FALSE(accounts.contains(fresh));
  REQUIRE(context.retrieve(creator, slot) == Hash());
  REQUIRE_FALSE(code.contains(codeHash));
  REQUIRE(accounts.contains(bystander));
  REQUIRE(accounts.at(bystander)->serialize() == bystanderBefore);
  REQUIRE(storage.empty());
}
#endif
