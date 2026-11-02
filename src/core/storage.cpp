/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "storage.h"

#include <cstddef>
#include <exception>
#include <vector>

#include "../utils/strconv.h"
#include "../utils/uintconv.h"

#include "blockchain.h"

namespace {

// Persisted call traces are diagnostic metadata. These ceilings bound the
// decoder before any container grows, so a corrupt or hostile record cannot
// turn a small blob into an unbounded allocation. They are deliberately
// generous; calibration against historical non-production fixtures is still
// not covered here.
constexpr std::size_t kMaxTraceRecordBytes = std::size_t{64} * 1024 * 1024;
constexpr std::size_t kMaxTraceContainerBytes = std::size_t{32} * 1024 * 1024;
// Nesting and cumulative element ceilings. EVM call depth is capped at 1024,
// so 2048 leaves headroom for wrapper records while still bounding recursion.
constexpr std::size_t kMaxTraceDepth = 2048;
// A ~30M gas transaction at roughly 700 gas per call cannot exceed ~43k
// calls; 100k leaves ample headroom without permitting quadratic growth.
constexpr std::size_t kMaxTraceElements = 100'000;

bool isKnownCallType(trace::CallType type) {
  switch (type) {
    case trace::CallType::CALL:
    case trace::CallType::STATICCALL:
    case trace::CallType::DELEGATECALL:
    case trace::CallType::CREATE:
    case trace::CallType::CREATE2:
      return true;
  }
  return false;
}

bool isKnownCallStatus(trace::CallStatus status) {
  switch (status) {
    case trace::CallStatus::SUCCEEDED:
    case trace::CallStatus::EXECUTION_REVERTED:
    case trace::CallStatus::OUT_OF_GAS:
      return true;
  }
  return false;
}

// Iterative on purpose: a deeply nested trace must not add stack frames here.
// This is defence in depth for the separate enum-domain check; it is not
// a proof of that check.
bool hasKnownEnums(const trace::Call& root) {
  std::vector<const trace::Call*> pending;
  pending.push_back(&root);
  while (!pending.empty()) {
    const trace::Call* call = pending.back();
    pending.pop_back();
    if (!isKnownCallType(call->type) || !isKnownCallStatus(call->status)) {
      return false;
    }
    for (const auto& child : call->calls) pending.push_back(&child);
  }
  return true;
}

} // namespace

bool Storage::topicsMatch(const Event& event, const std::vector<Hash>& topics) {
  if (topics.empty()) return true; // No topic filter applied
  const std::vector<Hash>& eventTopics = event.getTopics();
  if (eventTopics.size() < topics.size()) return false;
  for (size_t i = 0; i < topics.size(); i++) if (topics.at(i) != eventTopics[i]) return false;
  return true;
}

Storage::Storage(Blockchain& blockchain)
  : blockchain_(blockchain),
    blocksDb_(blockchain_.opt().getRootPath() + "/blocksDb/"), // Uncompressed
    eventsDb_(blockchain_.opt().getRootPath() + "/newEventsDb/")
{
}

std::string Storage::getLogicalLocation() const {
  return blockchain_.getLogicalLocation();
}

IndexingMode Storage::getIndexingMode() const {
  return blockchain_.opt().getIndexingMode();
}

void Storage::putTxAdditionalData(const TxAdditionalData& txData) {
  Bytes serialized;
  zpp::bits::out out(serialized);
  out(txData).or_throw();
  blocksDb_.put(txData.hash, serialized, DBPrefix::txToAdditionalData);
}

std::optional<TxAdditionalData> Storage::getTxAdditionalData(const Hash& txHash) const {
  Bytes serialized = blocksDb_.get(txHash, DBPrefix::txToAdditionalData);
  if (serialized.empty()) return std::nullopt;

  TxAdditionalData txData;
  zpp::bits::in in(serialized);
  in(txData).or_throw();
  return txData;
}


void Storage::putCallTrace(const Hash& txHash, const trace::Call& callTrace) {
  // Call traces are diagnostic metadata, never canonical state. A serialization
  // or blocksDb write failure must therefore stay observable and must not
  // terminate the process: ContractHost reaches this path from an implicitly
  // noexcept destructor, where any escaping exception calls std::terminate.
  // Contain the failure here, classify it explicitly, and never report a trace
  // as persisted when the write did not complete. DB::put itself still throws
  // and preserves its own failure/poisoning semantics for all other callers.
  try {
    Bytes serial;
    zpp::bits::out out(serial);
    out(callTrace).or_throw();
    blocksDb_.put(txHash, serial, DBPrefix::txToCallTrace);
  } catch (const std::exception& e) {
    try {
      LOGERROR("Storage::putCallTrace: call trace was NOT persisted: " + std::string(e.what()));
    } catch (...) {
      // Logging must not turn a diagnostic failure into termination.
    }
  } catch (...) {
    try {
      LOGERROR("Storage::putCallTrace: call trace was NOT persisted: unknown exception");
    } catch (...) {
      // Logging must not turn a diagnostic failure into termination.
    }
  }
}

std::optional<trace::Call> Storage::getCallTrace(const Hash& txHash) const {
  Bytes serial = blocksDb_.get(txHash, DBPrefix::txToCallTrace);
  if (serial.empty()) return std::nullopt;

  // Reject an implausibly large raw record before constructing a decoder at
  // all. This keeps the cost of a corrupt record proportional to its stored
  // size rather than to the lengths it declares.
  if (serial.size() > kMaxTraceRecordBytes) return std::nullopt;

  trace::Call callTrace;
  try {
    // alloc_limit bounds every length-prefixed container by bytes and is
    // checked before container.resize(size); decode_limit additionally bounds
    // recursion depth and the cumulative element count of non-byte containers,
    // so a small record cannot declare a huge tree. Both reject with
    // std::errc::message_size before any container grows.
    zpp::bits::in<Bytes, zpp::bits::alloc_limit<kMaxTraceContainerBytes>,
                  zpp::bits::decode_limit<kMaxTraceDepth, kMaxTraceElements>> in(
      serial, zpp::bits::alloc_limit<kMaxTraceContainerBytes>{},
      zpp::bits::decode_limit<kMaxTraceDepth, kMaxTraceElements>{});
    in(callTrace).or_throw();
  } catch (...) {
    // A malformed/short record must read as "no trace", exactly like a missing
    // key, instead of escaping as std::system_error into RPC or destructor
    // call paths.
    return std::nullopt;
  }

  if (!hasKnownEnums(callTrace)) return std::nullopt;

  return callTrace;
}

void Storage::putValidatorUpdates(uint64_t height, Bytes validatorUpdates) {
  blocksDb_.put(UintConv::uint64ToBytes(height), validatorUpdates, DBPrefix::validatorUpdates);
}

