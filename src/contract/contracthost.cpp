/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "../utils/strconv.h" //cArrayToBytes

#include "../core/storage.h"

#include "contracthost.h"
#include "dynamiccontract.h"

void requireMutableVariableUse(DynamicContract& contract) {
  contract.requireMutableVariableUse();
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
      storage_.putCallTrace(txHash, messageHandler_.getCallTrace());
    } else {
      storage_.eraseCallTrace(txHash);
    }
  }

  if (outcome == Outcome::Success) {
    if (blockEvents != nullptr) {
      for (const auto& event : context_.getEvents()) blockEvents->putEvent(event);
    } else if (storage_.getIndexingMode() != IndexingMode::DISABLED && !context_.getEvents().empty()) {
      auto transaction = storage_.events().transaction();
      for (const auto& event : context_.getEvents()) storage_.events().putEvent(event);
      transaction.commit();
    }

    stack_.applyCommit();
    context_.applyCommit();
    finalized_ = true;
  }
}
