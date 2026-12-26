#ifndef BDK_CONTRACT_TRACE_CALLTYPE_H
#define BDK_CONTRACT_TRACE_CALLTYPE_H

#include "contract/concepts.h"

namespace trace {

// Existing values are frozen: CALL/STATICCALL/DELEGATECALL keep 0/1/2 so
// previously persisted trace records and wire readers stay compatible.
// New creation types are appended only.
enum class CallType {
  CALL,
  STATICCALL,
  DELEGATECALL,
  CREATE,
  CREATE2
};

template<concepts::CallMessage M>
constexpr CallType getMessageCallType(const M& msg) {
  if constexpr (concepts::DelegateCallMessage<M>) {
    return CallType::DELEGATECALL;
  } else if constexpr (concepts::StaticCallMessage<M>) {
    return CallType::STATICCALL;
  } else {
    return CallType::CALL;
  }
}

template<concepts::CreateMessage M>
constexpr CallType getMessageCallType(const M& msg) {
  if constexpr (concepts::SaltMessage<M>) {
    return CallType::CREATE2;
  } else {
    return CallType::CREATE;
  }
}

} // namespace trace


#endif // BDK_CONTRACT_TRACE_CALLTYPE_H
