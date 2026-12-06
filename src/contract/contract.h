/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef CONTRACT_H
#define CONTRACT_H

#include "../utils/address.h"
#include "../utils/hash.h"
#include "../utils/db.h"

#include "../utils/uintconv.h"
#include "../utils/strconv.h"
#include "../utils/dynamicexception.h"
#include <atomic>
#include <memory>
#include <mutex>

// Forward declarations.
class ContractHost;
class State;
class ExecutionContext;

// A context owns this token. Contracts retain only a weak binding, so an
// execution cannot leave a dangling pointer in a persistent native object.
struct ExecutionCapabilityState {
    std::atomic<bool> readOnly{false};

    void requireMutable() const {
      if (readOnly.load(std::memory_order_relaxed)) {
        throw DynamicException("Read-only call cannot change state");
      }
    }
};

/// Class that maintains global variables for contracts.
class ContractGlobals {
  protected:
    static thread_local Address coinbase_;         ///< Bound execution's Ethereum coinbase.
    static thread_local Hash blockHash_;
    static thread_local uint64_t blockHeight_;
    static thread_local uint64_t blockTimestamp_;

  public:
    ///@{
    /** Getter. */
    static const Address& getCoinbase() { return ContractGlobals::coinbase_; }
    static const Hash& getBlockHash() { return ContractGlobals::blockHash_; }
    static const uint64_t& getBlockHeight() { return ContractGlobals::blockHeight_; }
    static const uint64_t& getBlockTimestamp() { return ContractGlobals::blockTimestamp_; }
    ///@}

    // Legacy native getters retain their ABI. Each host binds them from its
    // immutable ExecutionContext, restoring the enclosing frame on every exit.
    class Scope {
      Address coinbase = coinbase_;
      Hash hash = blockHash_;
      uint64_t height = blockHeight_, time = blockTimestamp_;
    public:
      Scope(View<Address> nextCoinbase, View<Hash> nextHash, uint64_t nextHeight, uint64_t nextTime) {
        coinbase_ = Address(nextCoinbase); blockHash_ = Hash(nextHash);
        blockHeight_ = nextHeight; blockTimestamp_ = nextTime;
      }
      Scope(const Scope&) = delete;
      Scope& operator=(const Scope&) = delete;
      void publish() noexcept {
        coinbase = coinbase_; hash = blockHash_; height = blockHeight_; time = blockTimestamp_;
      }
      ~Scope() {
        coinbase_ = coinbase; blockHash_ = hash; blockHeight_ = height; blockTimestamp_ = time;
      }
    };

    /// State can update private global vars (e.g. before starting transaction execution).
    friend class State;
};

/// Class that maintains local variables for contracts.
class ContractLocals : public ContractGlobals {
  public: // TODO: revert this to private
    // TODO: DONT RELY ON ContractLocals, INSTEAD, USE CONTRACTHOST TO STORE LOCALS
    mutable Address caller_;  ///< Who sent the transaction.
    mutable uint256_t value_; ///< Value sent within the transaction.

  protected:
    ///@{
    /** Getter. */
    const Address& getCaller() const { return this->caller_; }
    const uint256_t& getValue() const { return this->value_; }
    ///@}

    /// ContractCallLogger can update private local vars (e.g. before ethCall() within a contract).
    friend class ContractHost;
};

/**
 * Base class for all contracts.
 * NOTE: All contracts know how to serialize themselves by overriding dump() and
 * how to deserialize themselves by taking a DB& in one of their constructor and
 * loading their instance data from the DB (given the contract instance address,
 * which is the instance key in the DB file).
 */
class BaseContract : public ContractLocals {
  private:
    const Address contractAddress_;  ///< Address where the contract is deployed.
    const Bytes dbPrefix_;     ///< Prefix for the contract DB.
    const std::string contractName_; ///< Name of the contract, used to identify the Contract Class.
    const Address contractCreator_;  ///< Address of the creator of the contract.
    const uint64_t contractChainId_; ///< Chain where the contract is deployed.
    mutable std::mutex capabilityMutex_;
    mutable std::weak_ptr<ExecutionCapabilityState> capability_;

    void bindExecutionCapability(const std::shared_ptr<ExecutionCapabilityState>& capability) const {
      std::lock_guard lock(capabilityMutex_);
      if (auto current = capability_.lock(); current != nullptr && current != capability) {
        throw DynamicException("Contract is active in another execution context");
      }
      capability_ = capability;
    }

    friend class ExecutionContext;

  protected:
    mutable ContractHost* host_ = nullptr; ///< Reference to the ContractHost instance.
    bool reentrancyLock_ = false; ///< Lock (for reentrancy).

    void requireMutableBoundContext() const {
      std::shared_ptr<ExecutionCapabilityState> capability;
      {
        std::lock_guard lock(capabilityMutex_);
        capability = capability_.lock();
      }
      if (capability != nullptr) capability->requireMutable();
    }

    /**
     * True only while this contract runs in a
     * native frame bound to a host whose block height is above
     * ContractActivation::lastLegacyHeight. Host-less (off-chain) use and
     * every height <= lastLegacyHeight return false, so legacy execution is
     * unchanged.
     */
    bool isPostLegacyNativeFrame() const;

    /**
     * From the first post-legacy height, charge `items * gasPerItem`
     * on the gas meter of the active native frame before the state-proportional
     * work starts. A product that does not fit 256 bits charges the maximum,
     * which always runs the meter out of gas. No-op when
     * isPostLegacyNativeFrame() is false.
     * @throw OutOfGas (meter drained) when the frame cannot pay.
     */
    void chargeNativeWork(const uint256_t& items, uint64_t gasPerItem) const;

    /**
     * From the first post-legacy height, charge
     * NATIVE_WORK_WORD_COST for every 32-byte word (ceil(size / 32), minimum
     * one word) of a creator- or caller-sized string returned by a registered
     * getter, before the string is copied. No-op when
     * isPostLegacyNativeFrame() is false.
     * @throw OutOfGas (meter drained) when the frame cannot pay.
     */
    void chargeReturnedBytes(std::size_t size) const;

  public:
    /**
     * Scoped native execution frame. Binds the active host, the immediate
     * caller and the exact value for the duration of one native dispatch and
     * restores the exact parent frame tuple on every exit path, including
     * exceptional exits. Nested frames therefore cannot leave a null or stale
     * host pointer behind for the parent frame.
     */
    class NativeExecutionFrame {
      public:
        NativeExecutionFrame(
          BaseContract& contract, ContractHost* host,
          const Address& caller, const uint256_t& value
        ) : contract_(contract),
            previousHost_(contract.host_),
            previousCaller_(contract.caller_),
            previousValue_(contract.value_) {
          contract_.host_ = host;
          contract_.caller_ = caller;
          contract_.value_ = value;
        }

        ~NativeExecutionFrame() {
          contract_.host_ = previousHost_;
          contract_.caller_ = previousCaller_;
          contract_.value_ = previousValue_;
        }

        NativeExecutionFrame(const NativeExecutionFrame&) = delete;
        NativeExecutionFrame& operator=(const NativeExecutionFrame&) = delete;
        NativeExecutionFrame(NativeExecutionFrame&&) = delete;
        NativeExecutionFrame& operator=(NativeExecutionFrame&&) = delete;

      private:
        BaseContract& contract_;
        ContractHost* previousHost_;
        Address previousCaller_;
        uint256_t previousValue_;
    };

    /**
     * Constructor from scratch.
     * @param contractName The name of the contract.
     * @param address The address where the contract will be deployed.
     * @param creator The address of the creator of the contract.
     * @param chainId The chain where the contract will be deployed.
     */
    BaseContract(const std::string& contractName, const Address& address,
      const Address& creator, const uint64_t& chainId
    ) : contractAddress_(address),
        dbPrefix_([&]() {
              Bytes prefix = DBPrefix::contracts;
              prefix.reserve(prefix.size() + address.size());
              prefix.insert(prefix.end(), address.cbegin(), address.cend());
              return prefix;
            }()),
        contractName_(contractName), contractCreator_(creator), contractChainId_(chainId) {
    }

    /**
     * Generate a DB write delta with global/absolute keys that contain
     * the entire state of this contract instance such that the instance's
     * state can be completely restored just by reading the key/value pairs
     * inserted by this delta.
     * @return A DBBatch object containing the write delta.
     */
    virtual DBBatch dump() const {
      DBBatch batch;
      batch.push_back(StrConv::stringToBytes("contractName_"), StrConv::stringToBytes(contractName_), this->getDBPrefix());
      batch.push_back(StrConv::stringToBytes("contractAddress_"), contractAddress_, this->getDBPrefix());
      batch.push_back(StrConv::stringToBytes("contractCreator_"), contractCreator_, this->getDBPrefix());
      batch.push_back(StrConv::stringToBytes("contractChainId_"), UintConv::uint64ToBytes(contractChainId_), this->getDBPrefix());
      return batch;
    }

    /**
     * Constructor from load.
     * @param address The address where the contract will be deployed.
     * @param db Pointer to the DB instance.
     */
    BaseContract(const Address &address, const DB& db) :
      contractAddress_(address),
      dbPrefix_([&]() {
        Bytes prefix = DBPrefix::contracts;
        prefix.reserve(prefix.size() + address.size());
        prefix.insert(prefix.end(), address.cbegin(), address.cend());
        return prefix;
      }()),
      contractName_([&]() {
        return StrConv::bytesToString(db.get(std::string("contractName_"), dbPrefix_));
      }()),
      contractCreator_([&]() {
        return Address(db.get(std::string("contractCreator_"), dbPrefix_));
      }()),
      contractChainId_([&]() {
        return UintConv::bytesToUint64(db.get(std::string("contractChainId_"), dbPrefix_));
      }())
    {}

    virtual ~BaseContract() = default;  ///< Destructor. All derived classes should override it in order to call DB functions.

    /**
     * Invoke a contract function using a tuple of (from, to, gasLimit, gasPrice,
     * value, data). Should be overriden by derived classes.
     * @param data The tuple of (from, to, gasLimit, gasPrice, value, data).
     * @param host Pointer to the contract host.
     * @throw DynamicException if the derived class does not override this.
     */
    virtual void ethCall(const evmc_message& data, ContractHost* host);

    /**
     * Invoke a contract function and returns the ABI serialized output.
     * To be used by EVM -> CPP calls.
     * @param data The tuple of (from, to, gasLimit, gasPrice, value, data).
     * @param host Pointer to the contract host.
     * @throw DynamicException if the derived class does not override this.
     * @returns The ABI serialized output.
     */
    virtual Bytes evmEthCall(const evmc_message& data, ContractHost* host);

    /**
     * Do a contract call to a view function.
     * Should be overriden by derived classes.
     * @param data The tuple of (from, to, gasLimit, gasPrice, value, data).
     * @param host Pointer to the contract host.
     * @return A string with the answer to the call.
     * @throw DynamicException if the derived class does not override this.
     */
    virtual Bytes ethCallView(const evmc_message &data, ContractHost* host) const;

    ///@{
    /** Getter. */
    inline const Address& getContractAddress() const { return this->contractAddress_; }
    inline const Address& getContractCreator() const { return this->contractCreator_; }
    inline const uint64_t& getContractChainId() const { return this->contractChainId_; }
    inline const std::string& getContractName() const { return this->contractName_; }
    inline const Bytes& getDBPrefix() const { return this->dbPrefix_; }
    ///@}

    /**
     * Create a new DB prefix by appending a new string to the current prefix.
     * @param newPrefix The new prefix to append.
     * @return The new prefix.
     */
    Bytes getNewPrefix(std::string_view newPrefix) const {
      Bytes prefix = this->dbPrefix_;
      prefix.reserve(prefix.size() + newPrefix.size());
      prefix.insert(prefix.end(), newPrefix.cbegin(), newPrefix.cend());
      return prefix;
    }

    Address getOrigin() const; ///< Get the origin of the transaction.
    uint64_t getNonce(const Address& address) const; ///< Get the nonce of an address.
};

#endif // CONTRACT_H
