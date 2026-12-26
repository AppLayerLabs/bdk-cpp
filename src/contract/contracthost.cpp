/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "../utils/strconv.h" //cArrayToBytes

#include "../core/storage.h"

#include "contracthost.h"
#include "dynamiccontract.h"
#include "activation.h"
#include "costs.h"

#include <limits>

void requireMutableVariableUse(DynamicContract& contract) {
  contract.requireMutableVariableUse();
}

bool SafeBase::usesSystemStateJournal() const noexcept {
  return ContractGlobals::getBlockHeight() > ContractActivation::lastLegacyHeight;
}

void SafeBase::requireMutableAccess() const {
  auto* owner = getOwner();
  if (owner == nullptr || (mutableGuardFromActivation_ && !registrationActive())) return;
  requireMutableVariableUse(*owner);
  if (!shouldRegister_ && owner->getHost() != nullptr &&
      owner->getHost()->context().getBlockNumber() > ContractActivation::lastLegacyHeight)
    throw std::logic_error("SafeVariable mutation requires registration to be enabled");
}

void SafeBase::markAsUsed() {
  requireMutableAccess();
  auto* owner = getOwner();
  if (owner == nullptr || registered_ || !shouldRegister_ || !registrationActive()) return;
  // The SystemContract block finalizer runs after the transaction host exits.
  if (systemBlockState_ && owner->getHost() == nullptr) return;
  registerVariableUse(*owner, *this);
  registered_ = true;
}

bool BaseContract::isPostLegacyNativeFrame() const {
  return this->host_ != nullptr &&
    this->host_->context().getBlockNumber() > ContractActivation::lastLegacyHeight;
}

void BaseContract::chargeNativeWork(const uint256_t& items, uint64_t gasPerItem) const {
  if (gasPerItem == 0 || !this->isPostLegacyNativeFrame()) return;
  const uint256_t max = std::numeric_limits<uint256_t>::max();
  const uint256_t price(gasPerItem);
  this->host_->useNativeWorkGas(items > max / price ? max : items * price);
}

void BaseContract::chargeReturnedBytes(std::size_t size) const {
  const uint256_t words = (uint256_t(size) + 31) / 32;
  this->chargeNativeWork(words == 0 ? uint256_t(1) : words, NATIVE_WORK_WORD_COST);
}

uint256_t ContractHost::getRandomValue() {
  return std::invoke(messageHandler_.handler().precompiledExecutor().randomGenerator());
}

ContractHost::~ContractHost() noexcept {
  if (!finalized_) abort();
}

void ContractHost::abort() noexcept {
  stack_.revertFrom(0);
  context_.abort();
  finalized_ = true;
  if (stack_.rollbackFailed() && recoveryRequired_ != nullptr) {
    *recoveryRequired_ = true;
  }
}

void ContractHost::finalize(Outcome outcome, EventsDB::BlockWriter* blockEvents) {
  if (finalized_) throw std::logic_error("Contract execution was already finalized");
  if ((executionMode_ == ExecutionMode::Simulation) != (outcome == Outcome::DiscardSimulation)) {
    throw std::logic_error("Contract outcome does not match execution mode");
  }

  if (outcome == Outcome::Success) {
    if (!stagedSuccessfully_ || messageHandler_.handler().evmExecutor().hasBodyAbort()) {
      throw std::logic_error("Cannot commit an unsuccessful contract body");
    }
  } else {
    abort();
  }
  if (stack_.rollbackFailed()) {
    throw DynamicException("Native variable rollback failed; reconstruct and recover State");
  }

  if (outcome == Outcome::Success) {
    context_.requireMutable();
    stack_.prepareCommit();
  }

  if (outcome != Outcome::DiscardSimulation && storage_.getIndexingMode() == IndexingMode::RPC_TRACE) {
    const Hash txHash(context_.getTxHash());
    if (dispatched_ && messageHandler_.hasCallTrace()) {
      const Storage::TraceBlock block{
        static_cast<uint64_t>(context_.getBlockNumber()), Hash(context_.getBlockHash())
      };
      storage_.putCallTrace(txHash, messageHandler_.getCallTrace(), block);
    } else {
      storage_.eraseCallTrace(txHash);
    }
  }

  if (outcome == Outcome::Success) {
    if (blockEvents != nullptr) {
      for (const auto& event : context_.getEvents()) blockEvents->putEvent(event);
    } else if (storage_.getIndexingMode() != IndexingMode::DISABLED && !context_.getEvents().empty()) {
      storage_.events().appendEvents(context_.getEvents());
    }

    stack_.applyCommit();
    context_.applyCommit();
    finalized_ = true;
  }
}
