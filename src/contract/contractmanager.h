/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef CONTRACTMANAGER_H
#define CONTRACTMANAGER_H

#include "../utils/contractreflectioninterface.h" // contract/abi.h -> utils.h -> strings.h, libs/json.hpp -> boost/unordered/unordered_flat_map.hpp
#include "contract.h"
#include "../utils/strconv.h"
#include "../utils/safehash.h"
#include "../utils/options.h"
#include "../utils/db.h"
#include "../core/typedefs.h"

/**
 * Class that holds all current contract instances in the blockchain state.
 * Responsible for creating and deploying contracts in the chain.
 * Also acts as an access point for contracts to access each other.
 */
class ContractManager : public BaseContract {
  private:
    /// Boolean that accompanies the PointerNullifier for EVM calls
    bool nullifiable_ = true;

    /// Reference of currently deployed contracts, owned by State.
    ContractsContainerType& contracts_;

    /// Reference to contract creation function list, owned by State.
    CreateContractFuncsType& createContractFuncs_;
    const CreateContractFuncsType* legacyCreateContractFuncs_;

    const CreateContractFuncsType& creationFuncs(const ExecutionContext& context) const noexcept;

    /**
     * Get all deployed contracts.
     * Results are ordered by ascending lexicographic comparison of the
     * complete 20 raw address bytes, independent of insertion order.
     * struct Contract { string name; address addr; }
     * function getDeployedContracts() public view returns (Contract[] memory) {
     */
    std::vector<std::tuple<std::string, Address>> getDeployedContracts() const;

    /**
     * Get all deployed contracts from a specific creator address.
     * The filtered results use the same ascending 20-byte raw address order
     * as getDeployedContracts().
     * function getDeployedContractsForCreator(Address creator) public view returns (Contract[] memory) {
     */
    std::vector<std::tuple<std::string, Address>> getDeployedContractsForCreator(const Address& creator) const;

    /**
     * Helper function to load all contracts from the database.
     * @tparam Tuple The tuple of contracts to load.
     * @tparam Is The indices of the tuple.
     * @param contract The contract to load.
     * @param contractAddress The address of the contract.
     * @param db Reference to the database.
     * @return `true` if the contract exists in the database, `false` otherwise.
     */
    template <typename Tuple, std::size_t... Is>
    bool loadFromDBHelper(const auto& contract, const Address& contractAddress, const DB& db, std::index_sequence<Is...>) {
      return (loadFromDBT<std::tuple_element_t<Is, Tuple>>(contract, contractAddress, db) || ...);
    }

    /**
     * Load all contracts from the database.
     * @tparam Tuple The tuple of contracts to load.
     * @param contract The contract to load.
     * @param contractAddress The address of the contract.
     * @param db Reference to the database.
     * @return `true` if the contract exists in the database, `false` otherwise.
     */
    template <typename T>
    bool loadFromDBT(const auto& contract, const Address& contractAddress, const DB& db) {
      // Here we disable this template when T is a tuple
      static_assert(!Utils::is_tuple<T>::value, "Must not be a tuple");
      if (StrConv::bytesToString(contract.value) == Utils::getRealTypeName<T>()) {
        // Decode and validate every versioned native-relation row into the
        // candidate scope before any native object is constructed. A malformed
        // or unsupported nested layout is rejected here, so no live State,
        // contract, approval or height can observe a partially decoded row.
        validatePersistedNestedRows(Utils::getRealTypeName<T>(), contractAddress, db);
        this->contracts_.insert(std::make_pair(
          contractAddress, std::make_unique<T>(contractAddress, db)
        ));
        return true;
      }
      return false;
    }

    /**
     * Validate the versioned native-relation (nested map) rows of a persisted
     * contract before native construction. Rejects mixed, malformed or
     * unsupported nested layouts without mutating any live State container.
     * @param realTypeName The persisted contract class name.
     * @param contractAddress The persisted contract address.
     * @param db Reference to the snapshot database.
     * @throw DynamicException if a nested row has an unsupported layout.
     */
    static void validatePersistedNestedRows(
      const std::string& realTypeName, const Address& contractAddress, const DB& db
    );

    /**
     * Load all contracts from the database using the helper function.
     * @tparam Tuple The tuple of contracts to load.
     * @param contract The contract to load.
     * @param contractAddress The address of the contract.
     * @param db Reference to the database.
     * @return `true` if the contract exists in the database, `false` otherwise.
     */
    template <typename Tuple> requires Utils::is_tuple<Tuple>::value bool loadFromDB(
      const auto& contract, const Address& contractAddress, const DB& db
    ) {
      return loadFromDBHelper<Tuple>(
        contract, contractAddress, db, std::make_index_sequence<std::tuple_size<Tuple>::value>{}
      );
    }

  public:
    /**
     * Constructor. Automatically loads contracts from the database and deploys them.
     * @param db Reference to the database.
     * @param contracts Reference to the contracts map.
     * @param manager Reference to the database dumping manager.
     * @param options Reference to the options singleton.
     * @throw DynamicException if contract address doesn't exist in the database.
     */
    ContractManager(ContractsContainerType& contracts,
                    CreateContractFuncsType& createContractFuncs,
                    const Options& options,
                    const CreateContractFuncsType* legacyCreateContractFuncs = nullptr);

    ~ContractManager() override; ///< Destructor. Automatically saves contracts to the database before wiping them.

    /**
     * Inspect a registered encoded creation call before its attached value is
     * transferred to this manager. Unknown selectors and view calls are not
     * creation calls and keep their ordinary dispatch behavior.
     */
    bool creationDestinationCollides(
      View<Bytes> input, View<Address> creator, const ExecutionContext& context
    ) const;

    /**
     * Override the default contract function call.
     * ContractManager processes things in a non-standard way
     * (you cannot use SafeVariables as contract creation actively writes to DB).
     * @param callInfo The call info to process.
     * @param host Pointer to the contract host.
     * @throw DynamicException if the call is not valid.
     */
    void ethCall(const evmc_message& callInfo, ContractHost* host) override;

    /**
     * Override the default contract function call.
     * ContractManager processes things in a non-standard way
     * (you cannot use SafeVariables as contract creation actively writes to DB).
     * @param callInfo The call info to process.
     * @return The bytes from the call
     * @throw DynamicException if the call is not valid.
     */
    Bytes evmEthCall(const evmc_message& callInfo, ContractHost* host) override;

    /**
     * Override the default contract view function call.
     * ContractManager process things in a non-standard way
     * (you cannot use SafeVariables as contract creation actively writes to DB).
     * @param data The call info to process.
     * @param host Pointer to the contract host.
     * @return A string with the requested info.
     * @throw DynamicException if the call is not valid.
     */
    Bytes ethCallView(const evmc_message& data, ContractHost* host) const override;

    /**
     * The state of a ContractManager instance is a mapping of all deployed contract
     * addresses to the contract name, which identifies the class of the CPP
     * contract template for that deployed contract.
     * @return Speedb write batch with a mapping of all deployed contract addresses
     * to the template contract class name.
     */
    DBBatch dump() const override;

    friend class State;
};

#endif // CONTRACTMANAGER_H
