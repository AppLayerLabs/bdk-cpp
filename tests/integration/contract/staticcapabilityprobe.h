/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef STATICCAPABILITYPROBE_H
#define STATICCAPABILITYPROBE_H

#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"

/**
 * Minimal test-target-only native contract fixture.
 *
 * This type is deliberately NOT part of the production contract registry. The
 * translation unit that defines it also defines the strong
 * `bdk_static_capability_probe_install()` hook that `State` references weakly.
 * Only test executables that link this file acquire the fixture; production
 * daemon binaries never define the hook and therefore never register it.
 *
 * The type intentionally exposes only one counter and one mutating entry point.
 * It is the deployment/call prerequisite for the static replay tests; it is
 * not the behavioral attack oracle.
 */
class StaticCapabilityProbe : public DynamicContract {
  public:
    using ConstructorArguments = std::tuple<>; ///< No constructor arguments.

    /**
     * Deploying constructor.
     * @param self The address of this contract.
     * @param creator The address that deployed this contract.
     * @param chainId The chain ID.
     */
    StaticCapabilityProbe(const Address& self, const Address& creator, const uint64_t& chainId);

    /**
     * Snapshot loading constructor.
     * @param self The address of this contract.
     * @param db The database to read from.
     */
    StaticCapabilityProbe(const Address& self, const DB& db);

    ~StaticCapabilityProbe() override = default;

    /// Register the reflected contract structure (idempotent).
    static void registerContract();

    uint256_t enrolled() const; ///< Value of the mutable counter.

    /// Mutating function used to prove the fixture is actually executable.
    void enroll();

    DBBatch dump() const override; ///< Dump method.

  protected:
    void registerContractFunctions() override; ///< Register the contract functions.

  private:
    SafeUint256_t enrolled_{this}; ///< Mutable counter.
};

/**
 * Install this probe through the State test-target fixture seam.
 *
 * Installed automatically by the weak hook that `State` invokes when it is
 * constructed in the test executable. Kept as a plain function so tests and
 * future fixtures can install it directly without going through State.
 */
void installStaticCapabilityProbeFixture();

#endif // STATICCAPABILITYPROBE_H
