/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "dynamiccontract.h"
#include "variables/safealiasregistry.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>

void registerVariableUse(DynamicContract& contract, SafeBase& variable) {
  contract.registerVariableUse(variable);
}

bool variableRegistrationActive(DynamicContract& contract, int64_t firstHeight) {
  const auto* host = contract.getHost();
  return host == nullptr || host->context().getBlockNumber() >= firstHeight;
}

namespace {
struct AliasEntry {
  SafeBase* variable;
  const BaseContract* owner;
  Address address;
  SafeAliasRegistry::Capture capture;
  SafeAliasRegistry::HeightCapture heightCapture;
  uint64_t sequence;
  bool persistent;
};

struct AliasRegistry {
  std::mutex mutex;
  std::unordered_map<const SafeBase*, AliasEntry> entries;
  uint64_t nextSequence = 0;
};

constinit std::atomic<AliasRegistry*> aliases = nullptr;

AliasRegistry& aliasRegistry() {
  // A map with static lifetime can outlive the first call that exposed an alias.
  static auto& registry = *new AliasRegistry;
  aliases.store(&registry, std::memory_order_release);
  return registry;
}

void rememberAlias(SafeBase& variable, DynamicContract* owner,
                   SafeAliasRegistry::Capture capture,
                   SafeAliasRegistry::HeightCapture heightCapture, bool persistent) {
  const auto address = owner == nullptr ? Address{} : owner->getContractAddress();
  auto& registry = aliasRegistry();
  std::lock_guard lock(registry.mutex);
  const auto result = registry.entries.try_emplace(
    &variable, AliasEntry{&variable, owner, address, capture, heightCapture,
                          registry.nextSequence, persistent});
  if (result.second) ++registry.nextSequence;
  else if (persistent) result.first->second.persistent = true;
}
}

bool SafeAliasRegistry::contains(const SafeBase& variable) {
  const auto registry = aliases.load(std::memory_order_acquire);
  if (registry == nullptr) return false;
  std::lock_guard lock(registry->mutex);
  return registry->entries.contains(&variable);
}

uint64_t SafeAliasRegistry::token(const SafeBase* variable) noexcept {
  const auto registry = aliases.load(std::memory_order_acquire);
  if (registry == nullptr) return 0;
  std::lock_guard lock(registry->mutex);
  const auto it = registry->entries.find(variable);
  return it == registry->entries.end() ? 0 : it->second.sequence + 1;
}

bool SafeAliasRegistry::matches(const SafeBase* variable, uint64_t token) noexcept {
  return token != 0 && SafeAliasRegistry::token(variable) == token;
}

void SafeAliasRegistry::remember(SafeBase& variable, DynamicContract* owner, Capture capture,
                                 bool persistent) {
  rememberAlias(variable, owner, capture, nullptr, persistent);
}

void SafeAliasRegistry::rememberWithHeight(SafeBase& variable, DynamicContract* owner,
                                           HeightCapture capture, bool persistent) {
  rememberAlias(variable, owner, nullptr, capture, persistent);
}

void SafeAliasRegistry::demote(const SafeBase& variable) noexcept {
  const auto registry = aliases.load(std::memory_order_acquire);
  if (registry == nullptr) return;
  std::lock_guard lock(registry->mutex);
  const auto it = registry->entries.find(&variable);
  if (it != registry->entries.end()) it->second.persistent = false;
}

void SafeAliasRegistry::forgetTransient(const SafeBase& variable) noexcept {
  const auto registry = aliases.load(std::memory_order_acquire);
  if (registry == nullptr) return;
  std::lock_guard lock(registry->mutex);
  const auto it = registry->entries.find(&variable);
  if (it != registry->entries.end() && !it->second.persistent) registry->entries.erase(it);
}

void SafeAliasRegistry::forget(const SafeBase& variable) noexcept {
  const auto registry = aliases.load(std::memory_order_acquire);
  if (registry == nullptr) return;
  std::lock_guard lock(registry->mutex);
  registry->entries.erase(&variable);
}

std::vector<SafeAliasRegistry::Snapshot> SafeAliasRegistry::snapshot(
  const ExecutionContext& context, Boundary boundary
) {
  const auto registry = aliases.load(std::memory_order_acquire);
  if (registry == nullptr) return {};
  std::vector<AliasEntry> live;
  {
    std::lock_guard lock(registry->mutex);
    for (const auto& [_, entry] : registry->entries) {
      if (boundary == Boundary::Root && !entry.persistent) continue;
      if (entry.owner == nullptr) continue;
      const auto owner = context.contracts_.find(entry.address);
      if (owner != context.contracts_.end() && owner->second.get() == entry.owner) {
        live.push_back(entry);
      }
    }
  }
  // The context keeps matching owners live through this frame. Copy values
  // outside the registry lock so mapped-value code cannot block other States.
  std::ranges::sort(live, {}, &AliasEntry::sequence);
  std::vector<Snapshot> saved;
  saved.reserve(live.size());
  for (const auto& entry : live) {
    saved.push_back(Snapshot{entry.variable,
      entry.heightCapture ? entry.heightCapture(*entry.variable, context.getBlockNumber(), boundary)
                          : entry.capture(*entry.variable, boundary)});
  }
  return saved;
}

ContractStack* SafeAliasJournal::scoped(ContractHost& host) noexcept {
  return host.stack_.scoped() ? &host.stack_ : nullptr;
}

uint64_t SafeAliasJournal::frameEpoch(const ContractStack& stack) noexcept {
  return stack.frameEpoch();
}

uint64_t SafeAliasJournal::generation(const ContractStack& stack) noexcept {
  return stack.generation();
}

void SafeAliasJournal::logUndo(ContractStack& stack, Action undo) {
  stack.logFrameUndo(std::move(undo));
}

void SafeAliasJournal::noteAliased(ContractStack& stack, SafeBase& variable, FrameCapture capture) {
  stack.noteAliasedMap(variable, capture);
}
