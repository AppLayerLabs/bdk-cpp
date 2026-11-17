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

ContractHost::~ContractHost() {
  if (executionMode_ == ExecutionMode::Simulation || mustRevert_ ||
      messageHandler_.handler().evmExecutor().hasBodyAbort()) {
    // Finalize and clear all remaining transaction-global CPP contract state
    // while its owners are still alive, then revert the context.
    this->stack_.finalize(true);
    context_.revert();
  } else {
    // Commit all remaining transaction-global CPP contract state on tx success
    this->stack_.finalize(false);
    // Both indexed modes publish events from successful included transactions.
    // Every mode uses the same execution journal and rollback path.
    if (storage_.getIndexingMode() != IndexingMode::DISABLED) {
      auto transaction = this->storage_.events().transaction();
      for (const auto& event : context_.getEvents()) {
        this->storage_.events().putEvent(event);
      }
      transaction.commit();
    }
    // This clears the context_ so it has to be the last step
    context_.commit();
  }

  // Metadata persistence: call traces for debugging
  // (Debug info is something we should definitely keep on our side).
  //
  // Trace persistence is best-effort. This destructor is implicitly noexcept,
  // so any exception escaping here (trace serialization failure or a blocksDb
  // write error) would call std::terminate and abort the process even though
  // the transaction itself has already been settled/reverted. Classify the
  // failure explicitly in the log and never rethrow, including when this
  // destructor runs while another exception is unwinding. A trace that could
  // not be written is never reported as persisted.
  if (executionMode_ == ExecutionMode::IncludedTransaction && messageHandler_.hasCallTrace()) {
    try {
      storage_.putCallTrace(Hash(context_.getTxHash()), messageHandler_.getCallTrace());
    } catch (const std::exception& e) {
      try {
        LOGERROR("ContractHost destructor: call trace was NOT persisted: " + std::string(e.what()));
      } catch (...) {
        // Logging must not turn a diagnostic failure into termination.
      }
    } catch (...) {
      try {
        LOGERROR("ContractHost destructor: call trace was NOT persisted: unknown exception");
      } catch (...) {
        // Logging must not turn a diagnostic failure into termination.
      }
    }
  }
}
