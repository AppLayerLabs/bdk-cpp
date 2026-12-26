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
 * The type exposes one mutable counter, one registration-disabled counter and
 * three View entry points that attempt public commit()/revert()/enableRegister()
 * operations. Those View entry points let an EVM STATICCALL reach the native
 * capability guard so the guard, not the ABI layer, is what rejects them.
 *
 * The visit*() and readOther() View entry points go the other way: they call
 * another contract, native or EVM, from inside a native read-only method.
 */
class StaticCapabilityProbe : public DynamicContract {
  public:
    using ConstructorArguments = std::tuple<>; ///< No constructor arguments.

    /// SafeUint wrapper that exposes the registration bookkeeping so the
    /// nonresidue assertions can be observed without widening production.
    struct InspectedUint : SafeUint256_t {
      using SafeUint256_t::SafeUint256_t;
      using SafeUint256_t::operator=;
      bool registrationEnabled() const { return shouldRegister_; }
      bool registered() const { return registered_; }
    };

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
    uint256_t disabled() const; ///< Value of the registration-disabled counter.
    uint256_t registrationFlags() const; ///< 1 when disabled_ registration is enabled.

    /// Mutating function used to prove the fixture is actually executable.
    void enroll();

    /// View entry point that attempts commit() on the mutable counter.
    uint256_t attackCommit() const;

    /// View entry point that attempts revert() on the mutable counter.
    uint256_t attackRevert() const;

    /// View entry point that attempts enableRegister() on the disabled counter.
    uint256_t attackEnableRegister() const;

    /// View entry point without effect or result; the callee visit*() selects.
    void visited() const;

    /// View entry point that calls visited() on another contract. Having no
    /// result to decode, it fails only when the callee itself fails.
    void visitOther(const Address& target) const;

    /// Same call, but the failure is caught here.
    /// @return `true` if the callee failed.
    bool visitOtherFails(const Address& target) const;

    /// View entry point that returns enrolled() of another contract.
    uint256_t readOther(const Address& target) const;

    DBBatch dump() const override; ///< Dump method.

  protected:
    void registerContractFunctions() override; ///< Register the contract functions.

  private:
    InspectedUint enrolled_{this}; ///< Mutable counter.
    InspectedUint disabled_{this}; ///< Counter deliberately left registration-disabled.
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
