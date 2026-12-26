/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef TX_H
#define TX_H

#include "ecdsa.h" // utils.h -> strings.h, (bytes/join.h -> bytes/view.h)
#include "uintconv.h"
#include "contract/encodedmessages.h"
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

/// One canonical EIP-2930 access-list entry (address plus storage keys).
struct AccessListEntry {
  Address address;                 ///< Account address (exactly 20 bytes).
  std::vector<Bytes> storageKeys;  ///< Storage keys (each exactly 32 bytes).
};

/**
 * Deterministic gas-domain and type-2 intrinsic-gas rules shared by every
 * transaction ingress path (RPC submission, CheckTx/recheck, PrepareProposal,
 * ProcessProposal and defensive FinalizeBlock/replay).
 *
 * The numeric limits here are not economic policy: the EVMC gas domain is
 * fixed by `evmc_message::gas` being `int64_t`, and the intrinsic constants are
 * the canonical type-2/EIP-2930/EIP-3860 rules. The executor already targets
 * EVMC_PRAGUE, so the EIP-3860 top-level initcode rules are part of the same
 * selected revision rather than a newly inferred fork activation.
 */
/// Feature marker: `TxGas::Ruleset` exists and every ingress threads it.
#define BDK_TX_GAS_RULESET_GATE 1

namespace TxGas {
  /**
   * Named transaction-ruleset activation gate.
   *
   * The EIP-3860 top-level initcode limit/word cost and the full type-2
   * intrinsic floor are revision-scoped rules, not universal invariants. They
   * are only enforced once the selected ruleset activates them, so bodies that
   * were valid before activation are never retroactively rejected. There is no
   * fork-height framework in this tree, so the gate is an explicit enum carried
   * by every ingress path instead of a silently unconditional check.
   */
  enum class Ruleset {
    PrePrague, ///< Before the selected EIP-3860/type-2 intrinsic activation.
    Prague,    ///< EIP-3860 top-level initcode rules plus the type-2 intrinsic floor.
    Osaka,     ///< Prague rules plus the EIP-7623 calldata floor.
  };

  /// Ruleset selected for this build; matches the executor's EVMC_PRAGUE revision.
  inline constexpr Ruleset selectedRuleset = Ruleset::Prague;

  /// Ruleset for a transaction included at `blockHeight`. Heights up to
  /// ContractActivation::lastLegacyHeight keep `selectedRuleset`.
  Ruleset rulesetAt(uint64_t blockHeight);

  /// Largest gas limit representable by the EVMC `int64_t` gas field.
  inline constexpr int64_t maxRepresentableGasLimit = std::numeric_limits<int64_t>::max();

  /// EIP-3860 maximum top-level initcode size, in bytes.
  inline constexpr uint64_t maxInitcodeSize = 49152;
  /// EIP-3860 intrinsic cost per 32-byte initcode word.
  inline constexpr uint64_t initcodeWordGas = 2;

  /// EIP-2930 access-list intrinsic costs.
  inline constexpr uint64_t accessListAddressGas = 2400;
  inline constexpr uint64_t accessListStorageKeyGas = 1900;

  /// Type-2 transaction intrinsic base cost.
  inline constexpr uint64_t intrinsicBaseGas = 21000;
  /// Calldata intrinsic costs.
  inline constexpr uint64_t calldataZeroByteGas = 4;
  inline constexpr uint64_t calldataNonZeroByteGas = 16;
  /// EIP-7623: a zero byte is one token, a nonzero byte is four, and the
  /// transaction pays at least 21000 + 10 gas per token.
  inline constexpr uint64_t calldataTokensPerNonZeroByte = 4;
  inline constexpr uint64_t calldataFloorTokenGas = 10;

  /// EIP-7825 per-transaction gas limit cap from Osaka activation.
  inline constexpr uint64_t osakaGasLimit = 16'777'216;

  /// EIP-7825 limits every admitted type-2 envelope starting at Osaka activation.
  bool allowsType2GasLimit(const uint256_t& gasLimit, uint64_t blockHeight);

  /// Result of the checked gas-domain and intrinsic-gas preflight.
  struct Admission {
    bool representable;       ///< `gasLimit` fits the EVMC `int64_t` gas field.
    bool initcodeTooLarge;    ///< CREATE initcode exceeds the EIP-3860 byte limit.
    bool sufficient;          ///< `gasLimit` covers max(intrinsicGas, floorGas).
    uint256_t intrinsicGas;   ///< Computed intrinsic gas (saturating-free arithmetic).
    uint256_t floorGas;       ///< EIP-7623 calldata floor, zero before `Ruleset::Osaka`.
  };

  /**
   * Compute the checked gas-domain/intrinsic preflight without mutating state.
   * @param gasLimit The declared transaction gas limit.
   * @param data The transaction calldata (initcode for CREATE).
   * @param isCreate `true` when the transaction has no `to` (CREATE).
   * @param accessList The canonical EIP-2930 access list.
   * @param ruleset The selected ruleset activation gate (default: build selection).
   * @return The preflight result; callers reject unless all booleans are valid.
   *
   * The EVMC `int64_t` representability invariant is always enforced. The
   * EIP-3860 initcode limit and the intrinsic-gas sufficiency floor are only
   * enforced from `Ruleset::Prague`; under `Ruleset::PrePrague` those two
   * booleans are reported valid and `intrinsicGas` is zero.
   *
   * `Ruleset::Osaka` adds the EIP-7623 calldata floor. The floor counts only
   * the transaction data (initcode for CREATE): access-list and initcode-word
   * costs belong to the intrinsic side and never raise the floor.
   */
  Admission checkAdmission(
    const uint256_t& gasLimit, const Bytes& data, bool isCreate,
    const std::vector<AccessListEntry>& accessList,
    Ruleset ruleset = selectedRuleset
  );
}

/**
 * Abstraction of a block transaction.
 * All transactions are final and defined as such during construction.
 * TODO: For better const correctness within Tx classes we should transform all members to const,
 * and have static methods that return a Tx object, instead of having a constructor.
 */
class TxBlock {
  private:
    Address to_;                      ///< Receiver address.
    bool toPresent_;                  ///< Whether the RLP "to" item was present (CALL) or absent (CREATE).
    Address from_;                    ///< Sender address.
    Bytes data_;                      ///< Arbitrary data (e.g. for contracts).
    uint64_t chainId_;                ///< Chain ID where the tx will be broadcast.
    uint256_t nonce_;                 ///< Sender address nonce.
    uint256_t value_;                 ///< Value, in Wei.
    uint256_t maxPriorityFeePerGas_;  ///< Max priority fee per gas, as per [EIP-1559](https://eips.ethereum.org/EIPS/eip-1559), in Wei.
    uint256_t maxFeePerGas_;          ///< Max fee per gas, as per [EIP-1559](https://eips.ethereum.org/EIPS/eip-1559), in Wei.
    uint256_t gasLimit_;              ///< Gas limit.
    uint8_t v_;                       ///< ECDSA recovery ID.
    uint256_t r_;                     ///< ECDSA first half.
    uint256_t s_;                     ///< ECDSA second half.
    Hash hash_;                       ///< Transaction hash. (with signature!)
    std::vector<AccessListEntry> accessList_; ///< Canonical EIP-2930 access list.

    ///@{
    /**
     * Serialize the specified tx element to a raw byte string.
     * Used exclusively by rlpSerialize().
     * @param ret The raw byte string to serialize to.
     * @param reqBytes The required number of bytes for the element.
     */
    void serializeChainId(Bytes& ret, const uint64_t& reqBytes) const;
    void serializeNonce(Bytes& ret, const uint64_t& reqBytes) const;
    void serializeMaxPriorityFeePerGas(Bytes& ret, const uint64_t& reqBytes) const;
    void serializeMaxFeePerGas(Bytes& ret, const uint64_t& reqBytes) const;
    void serializeGasLimit(Bytes& ret, const uint64_t& reqBytes) const;
    void serializeValue(Bytes& ret, const uint64_t& reqBytes) const;
    void serializeData(Bytes& ret, const uint64_t& reqBytes) const;
    ///@}

    /**
     * Serialize the specified tx element to a raw byte string.
     * Used exclusively by rlpSerialize().
     * @param ret The raw byte string to serialize to.
     */
    void serializeTo(Bytes& ret) const;

    /**
     * Serialize the specified tx element to a raw byte string.
     * Used exclusively by rlpSerialize().
     * @param ret The raw byte string to serialize to.
     * @param reqBytesR The required number of bytes for the element.
     * @param reqBytesS The required number of bytes for the element.
     */
    void serializeVRS(Bytes& ret, const uint64_t& reqBytesR, const uint64_t& reqBytesS) const;

    /**
     * Serialize the transaction to a string in RLP format. [EIP-155](https://eips.ethereum.org/EIPS/eip-155) compatible.
     * @param includeSig If `true`, includes the transaction signature (v/r/s).
     * @return The serialized transaction string.
     */
    Bytes rlpSerializeInternal(bool includeSig) const;

  public:
    /**
     * Raw constructor.
     * @param bytes The raw tx bytes to parse.
     * @param requiredChainId Expected chain ID value.
     * @param verifySig `false` if signature verificaiton should be skipped, `true` to verify.
     * @throw DynamicException on malformed or unsupported type-2 input.
     */
    TxBlock(const View<Bytes> bytes, const uint64_t& requiredChainId, bool verifySig = true);

    /**
     * Parse only the chain ID field of a raw type-2 envelope, without
     * constructing a TxBlock or performing signature recovery.
     * @param bytes The raw tx bytes to inspect.
     * @return The chain ID encoded in the transaction.
     * @throw DynamicException on malformed or unsupported type-2 input.
     */
    static uint64_t peekChainId(const View<Bytes> bytes);

    /**
     * Manual constructor. Leave fields blank ("" or 0) if they're not required.
     * @param to The receiver address.
     * @param from The sender address.
     * @param data The arbitrary data string.
     * @param chainId The chain ID of the transaction.
     * @param nonce The nonce of the transaction.
     * @param value The value of the transaction.
     * @param maxPriorityFeePerGas The maximum priority fee per gas of the transaction.
     * @param maxFeePerGas The maximum fee per gas of the transaction.
     * @param gasLimit The gas limit of the transaction.
     * @param privKey The private key used to sign the transaction.
     * @throw DynamicException on signing failure or sender mismatch.
     */
    TxBlock(
      const Address& to, const Address& from, const Bytes& data,
      const uint64_t& chainId, const uint256_t& nonce, const uint256_t& value,
      const uint256_t& maxPriorityFeePerGas, const uint256_t& maxFeePerGas,
      const uint256_t& gasLimit, const PrivKey& privKey
    );

    /**
     * Manual constructor with an explicit destination-presence decision.
     * A disengaged optional is a CREATE (empty RLP "to" item); an engaged
     * optional is a CALL, including when it holds the all-zero address.
     * @param to The receiver address, or std::nullopt for contract creation.
     * @param from The sender address.
     * @param data The arbitrary data string.
     * @param chainId The chain ID of the transaction.
     * @param nonce The nonce of the transaction.
     * @param value The value of the transaction.
     * @param maxPriorityFeePerGas The maximum priority fee per gas of the transaction.
     * @param maxFeePerGas The maximum fee per gas of the transaction.
     * @param gasLimit The gas limit of the transaction.
     * @param privKey The private key used to sign the transaction.
     * @throw DynamicException on signing failure or sender mismatch.
     */
    TxBlock(
      const std::optional<Address>& to, const Address& from, const Bytes& data,
      const uint64_t& chainId, const uint256_t& nonce, const uint256_t& value,
      const uint256_t& maxPriorityFeePerGas, const uint256_t& maxFeePerGas,
      const uint256_t& gasLimit, const PrivKey& privKey,
      const std::vector<AccessListEntry>& accessList = {}
    );

    /// Copy constructor.
    TxBlock(const TxBlock& other) noexcept
    : to_(other.to_), toPresent_(other.toPresent_), from_(other.from_), data_(other.data_),
    chainId_(other.chainId_), nonce_(other.nonce_), value_(other.value_),
    maxPriorityFeePerGas_(other.maxPriorityFeePerGas_),
    maxFeePerGas_(other.maxFeePerGas_), gasLimit_(other.gasLimit_),
    v_(other.v_), r_(other.r_), s_(other.s_), hash_(other.hash_),
    accessList_(other.accessList_) {}

    /// Move constructor.
    TxBlock(TxBlock&& other) noexcept
    : to_(std::move(other.to_)), toPresent_(other.toPresent_), from_(std::move(other.from_)),
    data_(std::move(other.data_)), chainId_(std::move(other.chainId_)),
    nonce_(std::move(other.nonce_)), value_(std::move(other.value_)),
    maxPriorityFeePerGas_(std::move(other.maxPriorityFeePerGas_)),
    maxFeePerGas_(std::move(other.maxFeePerGas_)),
    gasLimit_(std::move(other.gasLimit_)), v_(std::move(other.v_)),
    r_(std::move(other.r_)), s_(std::move(other.s_)), hash_(std::move(other.hash_)),
    accessList_(std::move(other.accessList_)) {}

    ///@{
    /** Getter. */
    inline const Address& getTo() const { return this->to_; }
    /** Whether the transaction has an explicit destination (CALL) rather than CREATE. */
    inline bool hasTo() const { return this->toPresent_; }
    inline const Address& getFrom() const { return this->from_; }
    inline const Bytes& getData() const { return this->data_; }
    inline const uint64_t& getChainId() const { return this->chainId_; }
    inline const uint256_t& getNonce() const { return this->nonce_; }
    inline const uint256_t& getValue() const { return this->value_; }
    inline const uint256_t& getMaxPriorityFeePerGas() const { return this->maxPriorityFeePerGas_; }
    inline const uint256_t& getMaxFeePerGas() const { return this->maxFeePerGas_; }
    inline const uint256_t& getGasLimit() const { return this->gasLimit_; }
    inline const uint8_t& getV() const { return this->v_; }
    inline const uint256_t& getR() const { return this->r_; }
    inline const uint256_t& getS() const { return this->s_; }
    inline const Hash& hash() const { return this->hash_; }
    inline const std::vector<AccessListEntry>& getAccessList() const { return this->accessList_; }
    ///@}

    /// Getter for the recovery ID, but calculates the real ID value based on chainId.
    inline uint256_t recoverId() const { return uint256_t(uint8_t(this->v_ - (uint256_t(this->chainId_) * 2 + 35))); }

    /**
     * Calculates the size of the transaction in bytes.
     * Uses the same methods as rlpSerialize() to calculate the size, without actually serializing the transaction.
     * @return The size of the serialized transaction.
     */
    uint64_t rlpSize() const;

    /**
     * Serialize the transaction to a string in RLP format. [EIP-155](https://eips.ethereum.org/EIPS/eip-155) compatible.
     * @return The serialized transaction string.
     */
    Bytes rlpSerialize() const { return rlpSerializeInternal(true); }

    /**
     * Serialize the unsigned transaction preimage in RLP format.
     * This is the exact byte string whose keccak256 hash is signed.
     * @return The unsigned serialized transaction string.
     */
    Bytes rlpSerializeUnsigned() const { return rlpSerializeInternal(false); }

    /**
     * Convert a TxBlock to a evmc_message object.
     * @return The equivalent evmc_message object.
     */
    evmc_message txToMessage() const;

    EncodedMessageVariant toMessage(Gas& gas) const;

    /// Copy assignment operator.
    TxBlock& operator=(const TxBlock& other) {
      this->to_ = other.to_;
      this->toPresent_ = other.toPresent_;
      this->from_ = other.from_;
      this->data_ = other.data_;
      this->chainId_ = other.chainId_;
      this->nonce_ = other.nonce_;
      this->value_ = other.value_;
      this->maxPriorityFeePerGas_ = other.maxPriorityFeePerGas_;
      this->maxFeePerGas_ = other.maxFeePerGas_;
      this->gasLimit_ = other.gasLimit_;
      this->v_ = other.v_;
      this->r_ = other.r_;
      this->s_ = other.s_;
      this->hash_ = other.hash_;
      this->accessList_ = other.accessList_;
      return *this;
    }

    /// Move assignment operator.
    TxBlock& operator=(TxBlock&& other) {
      this->to_ = std::move(other.to_);
      this->toPresent_ = other.toPresent_;
      this->from_ = std::move(other.from_);
      this->data_ = std::move(other.data_);
      this->chainId_ = std::move(other.chainId_);
      this->nonce_ = std::move(other.nonce_);
      this->value_ = std::move(other.value_);
      this->maxPriorityFeePerGas_ = std::move(other.maxPriorityFeePerGas_);
      this->maxFeePerGas_ = std::move(other.maxFeePerGas_);
      this->gasLimit_ = std::move(other.gasLimit_);
      this->v_ = std::move(other.v_);
      this->r_ = std::move(other.r_);
      this->s_ = std::move(other.s_);
      this->hash_ = std::move(other.hash_);
      this->accessList_ = std::move(other.accessList_);
      return *this;
    }

    /// Equality operator. Checks if both transaction hashes are equal.
    bool operator==(const TxBlock& tx) const { return this->hash() == tx.hash(); }
};

/// Helper struct for separating additional (not required for tracing) data from a transaction.
struct TxAdditionalData {
  Hash hash;  ///< The transaction's hash.
  uint64_t gasUsed; ///< The gas charged to the sender (the declared gas limit after activation).
  bool succeeded; ///< Whether the transaction suceeded or not.
  Address contractAddress;  ///< The address of the contract that made the transaction.
  /// Gas the transaction really used, max(gross gas, EIP-7623 floor). Absent for
  /// transactions included up to ContractActivation::lastLegacyHeight, where
  /// `gasUsed` already is that value.
  std::optional<uint64_t> executionGasUsed = std::nullopt;

  /// Fixed row layout shared with every earlier version. `executionGasUsed` is
  /// not part of it: Storage appends it after these fields when it is present.
  constexpr static auto serialize(auto& archive, auto& self) {
    return archive(self.hash, self.gasUsed, self.succeeded, self.contractAddress);
  }
};

#endif // TX_H
