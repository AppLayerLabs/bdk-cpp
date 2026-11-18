/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef CUSTOMCONTRACTS_H
#define CUSTOMCONTRACTS_H

#include "nativeidentity.h"
#include "templates/standards/erc20.h"
#include "templates/erc20wrapper.h"
#include "templates/nativewrapper.h"
#include "templates/simplecontract.h"
#include "templates/standards/erc721.h"
#include "templates/standards/ierc721receiver.hpp"
#include "templates/dexv2/dexv2pair.h"
#include "templates/dexv2/dexv2factory.h"
#include "templates/dexv2/dexv2router02.h"
#include "templates/orderbook/orderbook.h"
#include "templates/throwtestA.h"
#include "templates/throwtestB.h"
#include "templates/throwtestC.h"
#include "templates/erc721test.h"
#include "templates/testThrowVars.h"
#include "templates/randomnesstest.h"
#include "templates/snailtracer.h"
#include "templates/snailtraceroptimized.h"
#include "templates/ownable.h"
#include "templates/pebble.h"
#include "templates/systemcontract.h"
#include "templates/mintableerc20.h"

using InterfaceTypes = std::tuple<IERC721Receiver>;

namespace NativeRegistry {

struct TestnetV1 {
  using Creation = std::tuple<
    ERC20, NativeWrapper, DEXV2Pair, DEXV2Factory, DEXV2Router02, ERC721, ERC721URIStorage,
    Ownable, Pebble, ERC20Mintable
  >;
  using Historical = Creation;
};

struct WorkloadV1 {
  using Creation = std::tuple<
    ERC20, ERC20Wrapper, NativeWrapper, SimpleContract, DEXV2Pair, DEXV2Factory,
    DEXV2Router02, ERC721, ThrowTestA, ThrowTestB, ThrowTestC, ERC721Test, TestThrowVars,
    RandomnessTest, SnailTracer, SnailTracerOptimized, Pebble, OrderBook, ERC20Mintable
  >;
  using Historical = Creation;
};

struct ReleaseV1 {
  using Creation = std::tuple<
    ERC20, ERC20Wrapper, NativeWrapper, DEXV2Pair, DEXV2Factory, DEXV2Router02,
    ERC721, Pebble, OrderBook, ERC20Mintable
  >;
  // Release binaries retain the normal-build snapshot schema and factories
  // for demo contracts already present in a workload snapshot.
  using Historical = WorkloadV1::Historical;
};

} // namespace NativeRegistry

#if defined(BDK_NATIVE_RELEASE_V1)
using ActiveNativeRegistry = NativeRegistry::ReleaseV1;
#elif defined(BUILD_TESTNET)
using ActiveNativeRegistry = NativeRegistry::TestnetV1;
#else
using ActiveNativeRegistry = NativeRegistry::WorkloadV1;
#endif

/// Types exposed by the manager's creation dispatch and generated ABI.
using ContractTypes = ActiveNativeRegistry::Creation;

/// Typedef for all protocol contracts that have state to persist.
using StatefulProtocolContractTypes = std::tuple<
  SystemContract
>;

/// Typedef for all contracts (protocol or not) with state to persist.
using PersistedContractTypes = decltype(
  std::tuple_cat(
    std::declval<ActiveNativeRegistry::Historical>(),
    std::declval<StatefulProtocolContractTypes>()
  )
);

static_assert(NativeIdentity::validRegistry(static_cast<PersistedContractTypes*>(nullptr)),
  "Every persisted native type needs a unique explicit historical identity");
static_assert(NativeIdentity::validRegistry(static_cast<ContractTypes*>(nullptr)),
  "Every creatable native type needs a unique explicit historical identity");
static_assert(NativeIdentity::validRegistry(static_cast<InterfaceTypes*>(nullptr)),
  "Every native interface needs a unique explicit historical identity");

#endif // CUSTOMCONTRACTS_H
