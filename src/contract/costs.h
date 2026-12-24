#ifndef BDK_CONTRACT_COSTS_H
#define BDK_CONTRACT_COSTS_H

#include <cstdint>

constexpr uint64_t CONTRACT_EXECUTION_COST = 21'000;
constexpr uint64_t EVM_CONTRACT_CREATION_COST = 100'000;
constexpr uint64_t CPP_CONTRACT_CREATION_COST = 50'000;
constexpr uint64_t CPP_CONTRACT_CALL_COST = 1'000;
constexpr uint64_t EVM_CONTRACT_CALL_COST = 5'000; // NOT USED DUE TO NOT BEING COMPATIBLE WITH ETHEREUM STANDARD (YELLOW PAPER)

// Gas for native work that grows with the state.
// Charged only above ContractActivation::lastLegacyHeight, on the active
// native frame, before the state-proportional work or allocation starts.
// Reference price: one cold SLOAD (EIP-2929, 2100 gas) per 32-byte word that
// the native method reads from state or returns ABI-encoded, i.e. no more work
// per gas than an EVM contract reading the same data from storage.
constexpr uint64_t NATIVE_WORK_WORD_COST = 2'100;
// OrderBook Order (id, timestamp, owner, amount, price, type): 6 ABI words.
constexpr uint64_t ORDERBOOK_ORDER_ITEM_COST = 6 * NATIVE_WORK_WORD_COST;
// OrderBook StopOrder (8 fields): 8 ABI words.
constexpr uint64_t ORDERBOOK_STOP_ITEM_COST = 8 * NATIVE_WORK_WORD_COST;
// getUserOrders scans every entry's owner word (1 word per scanned entry);
// a matching entry then pays its remaining words.
constexpr uint64_t ORDERBOOK_SCAN_ITEM_COST = NATIVE_WORK_WORD_COST;
// DEXV2Factory allPairs: one address word per pair.
constexpr uint64_t DEXV2_PAIR_ITEM_COST = NATIVE_WORK_WORD_COST;
// ContractManager list entry (string name, address) in a dynamic array:
// element offset + name offset + address + name length + one name word
// (every registered native type name is at most 32 bytes) = 5 words.
constexpr uint64_t CONTRACT_LIST_ITEM_COST = 5 * NATIVE_WORK_WORD_COST;
// getDeployedContractsForCreator reads each entry's creator word.
constexpr uint64_t CONTRACT_LIST_SCAN_ITEM_COST = NATIVE_WORK_WORD_COST;
// SystemContract delegate/undelegate scan validators_ in memory: one comparison
// of a 33-byte PubKey per candidate, at the price of a warm EVM read. A storage
// price would let a few thousand candidates that nobody votes for push every
// delegate and undelegate over the transaction gas limit.
constexpr uint64_t SYSTEM_VALIDATOR_SCAN_ITEM_COST = 100;

// The flat native prices cover ordinary calldata. What is above these sizes pays
// extra after the last legacy height, before it is decoded.
// Creation keeps its arguments (names, symbols) in the state for ever: the price
// of EVM contract code.
constexpr uint64_t CPP_CONTRACT_CREATION_FREE_BYTES = 512;
constexpr uint64_t CPP_CONTRACT_CREATION_BYTE_COST = 200;
// A call copies its arguments: the price of an EVM memory copy, per 32 bytes.
constexpr uint64_t CPP_CONTRACT_CALL_FREE_BYTES = 1'024;
constexpr uint64_t CPP_CONTRACT_CALL_WORD_COST = 3;

#endif // BDK_CONTRACT_COSTS_H
