/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"
#include "libs/base64.hpp" // To decode the base64-encoded key strings
#include "libs/toml.hpp"   // To inspect the emitted config.toml types independently

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <sstream>
#include <thread>
#include <vector>

// Include the dependencies of core/comet.h first so that `private` is only
// redefined for comet.h itself (mirrors the regression harness pattern). This
// exposes Comet::impl_ so the consensus-parameter oracle below can invoke the
// real InitChain ABCI handler directly, with no network or CometBFT process.
#include <boost/process.hpp>
#include "utils/options.h"
#include "utils/logger.h"
#define private public
#include "core/comet.h"
#undef private

#include "net/abci/abcihandler.h"

#include "utils/uintconv.h"

#include "../../sdktestsuite.hpp"
#include "../../regression/entry-binary-fixture.h"

#include <sys/prctl.h>    // For prctl and PR_SET_PDEATHSIG
#include <sys/resource.h> // For RLIMIT_FSIZE in the atomic config.toml regression
#include <sys/wait.h>     // For waitpid and WIFEXITED
#include <signal.h>    // For SIGTERM
#include <fstream>     // For reading/writing config.toml in the forced-tables regression
#include <sstream>     // For std::ostringstream in the forced-tables regression
#include <fcntl.h>     // For open/O_APPEND in the disposable child process
#include <stdlib.h>    // For setenv in the close-failure injection child
#include <unistd.h>    // For dup2/close/_exit in the disposable child process

#include "utils/utils.h" // For Utils::sha256 and Utils::getSignalName

// Helper to convert an int64_t into Bytes
Bytes serializeInt64(int64_t value) {
  BytesArr<8> arr = UintConv::uint64ToBytes(static_cast<uint64_t>(value));
  return Bytes(arr.begin(), arr.end());
}

// Binary hash deserialization helper (to hex string without "0x" prefix)
std::string bytesToString(const Bytes& appHash) {
  return Hex::fromBytes(appHash, false).get();
}

/**
 * A simple stateful execution environment to test a Comet blockchain.
 *
 * Transactions must be ASCII strings in the following space-separated format:
 *  "<Signature> <Nonce> <Operation> <Value>"
 * Nonce is any string (whatever makes sense for the testcase).
 * The machine has a single memory cell that stores a signed integer and starts at 0.
 * A valid signature is "SIG", an invalid signature is "BADSIG", anything else is a badly formatted transaction.
 * Valid operations are + (add), - (subtract), = (set) and ? (assert value) to the memory cell.
 * The apphash is just set to the current block height at the end (h_).
 */
class TestMachine : public CometListener {
private:
  /**
   * Parse a TestMachine transaction string into its four components.
   * @param tx Transaction to be parsed (it is a plain ASCII string).
   * @param sig Parsed signature (outparam).
   * @param nonce Parsed nonce string (outparam).
   * @param op Parsed operation char (outparam) to be applied over m_.
   * @param val Parsed numeric value operand (outparam) to be appled to op over m_.
   * @return `true` if the transaction is valid and could be fully parsed, `false` otherwise.
   */
  bool parseTransaction(const Bytes& tx, std::string &sig, std::string& nonce, std::string& op, std::string& val) {
    std::string tx_str(tx.begin(), tx.end());
    std::istringstream iss(tx_str);
    if (!(iss >> sig >> nonce >> op >> val)) { return false; }
    std::string extra;
    if (iss >> extra) { return false; }
    if (sig == "BADSIG") { return false; }
    if (sig != "SIG") { return false; }
    if (op != "+" && op != "-" && op != "=" && op != "?" && op != "REVERT") { return false; }
    char* endptr;
    strtoll(val.c_str(), &endptr, 10);
    if (*endptr != '\0') { return false; }
    return true;
  }

  std::atomic<bool> enableAppHash_ = false; // Enables computing the app_hash based on m_ (instead of leaving it empty)

public:
  std::atomic<int64_t> m_ = 0; // machine state
  std::atomic<uint64_t> h_ = 0; // current block height (0 = genesis)
  std::atomic<uint64_t> incomingHeight_ = 0; // value of height we got from incomingBlock() (0 if none yet)
  std::atomic<uint64_t> incomingSyncingToHeight_ = 0; // value of syncingToHeight we got from incomingBlock() (0 if none yet)
  std::atomic<uint64_t> requiredSyncingToHeight_ = 0; // If set to != 0, requires incomingBlock(syncingToHeight) to match this value
  std::atomic<int> initChainCount_ = 0; // Flag for syncing with the cometbft InitChain callback
  Bytes appHash_; // Lastest apphash corresponding to m_ (if enableApphash_ == true)

  // ---------------------------------------------------------------------------
  // Transaction result tracker
  // ---------------------------------------------------------------------------

  // Test transaction serialization helper
  static Bytes toBytes(const std::string& str) {
    return Bytes(str.begin(), str.end());
  }

  struct TransactionDetails {
      // Fields from sendTransactionResult
      Bytes tx;
      uint64_t txId;
      bool sendSuccess;
      std::string txHash;
      std::string sendResponse;

      // Fields from checkTransactionResult
      bool checkResultArrived = false; // Indicates if a check result has been processed
      bool checkSuccess;
      std::string checkResponse;
  };
  // Map to store transaction details, indexed by txId
  std::mutex transactionMapMutex_;
  std::unordered_map<uint64_t, TransactionDetails> transactionMap_;

  std::string getSendTransactionHash(uint64_t txId) {
    std::lock_guard<std::mutex> lock(transactionMapMutex_);
    auto it = transactionMap_.find(txId);
    if (it == transactionMap_.end()) {
      LOGFATALP_THROW("Transaction ID not found: " + std::to_string(txId));
    }
    if (!it->second.sendSuccess) {
      LOGFATALP_THROW("Transaction ID wasn't successfully sent (failed or did not succeed yet): " + std::to_string(txId));
    }
    return it->second.txHash;
  }

  virtual void sendTransactionResult(
    const uint64_t tId, const bool success, const json& response,
    const std::string& txHash, const Bytes& tx
  ) override {
    GLOGDEBUG("TEST: TestMachine: Got sendTransactionResult : " + std::to_string(tId) + " hash: " + txHash + " success: " + std::to_string(success)
    + ", response: " + response.dump());
    TransactionDetails details = {tx, tId, success, txHash, response.dump(), false, false, ""};
    std::lock_guard<std::mutex> lock(transactionMapMutex_);
    transactionMap_[tId] = details;
  }

  virtual void checkTransactionResult(
    const uint64_t tId, const bool success, const json& response, const std::string& txHash
  ) override {
    GLOGDEBUG("TEST: TestMachine: Got checkTransactionResult : " + txHash + ", success: " + std::to_string(success) + ", response: " + response.dump());
    std::lock_guard<std::mutex> lock(transactionMapMutex_);
    for (auto& [txId, details] : transactionMap_) {
      if (details.txHash == txHash) {
        details.checkResultArrived = true;
        details.checkSuccess = success;
        details.checkResponse = response.dump();
        return;
      }
    }
    LOGFATALP_THROW("No matching transaction found for the given txHash.");
  }

  std::string getCheckTransactionResult(uint64_t txId) {
    std::lock_guard<std::mutex> lock(transactionMapMutex_);
    auto it = transactionMap_.find(txId);
    if (it == transactionMap_.end()) {
      LOGFATALP_THROW("Transaction ID not found: " + std::to_string(txId));
    }
    TransactionDetails& details = it->second;
    if (!details.checkResultArrived) {
      LOGFATALP_THROW("Transaction ID no check result arrived: " + std::to_string(txId));
    }
    if (!details.checkSuccess) {
      LOGFATALP_THROW("Transaction ID check result was failure: " + std::to_string(txId));
    }
    return details.checkResponse;
  }

  // ---------------------------------------------------------------------------

  TestMachine(bool enableAppHash = false) : enableAppHash_(enableAppHash) {
    updateAppHash();
  }

  /**
   * Get the appHash as a string.
   */
  std::string getAppHashString() {
    std::string ret;
    if (enableAppHash_) {
      ret = bytesToString(appHash_);
    }
    return ret;
  }

  /**
   * Recompute appHash_ based on m_ if enableAppHash_ == true.
   */
  void updateAppHash() {
    // Changing apphash generates empty blocks, making stepMode_ significantly less useful.
    // So, only compute the apphash if the testcase asks for it (via enableApphash_).
    // Don't use a proper hash here because that's just harder to debug/understand.
    appHash_.clear();
    if (enableAppHash_) {
      appHash_ = serializeInt64(m_);
    }
  }

  /**
   * Unfortunately, cometbft cannot be behind the application state, and by default if we don't have an app state
   * snapshot that we kept to match that "height" then we just reset to genesis.
   */
  void currentCometBFTHeight(const uint64_t height, const json& lastBlock) override {
    if (h_ > height) {
      // comply by resetting to genesis
      GLOGDEBUG("TEST: TestMachine: currentCometBFTHeight " + std::to_string(height) + " > " + std::to_string(h_));
      h_ = 0;
      m_ = 0;
      updateAppHash();
    }
  }

  /**
   * InitChain ABCI callback.
   */
  void initChain(
    const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
    const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash) override
  {
    GLOGDEBUG("TEST: TestMachine: initChain()");
    m_ = 0;
    h_ = 0;
    incomingHeight_ = 0;
    incomingSyncingToHeight_ = 0;
    requiredSyncingToHeight_ = 0;
    ++initChainCount_;
    updateAppHash();
    appHash = appHash_;
  }

  /**
   * CheckTx ABCI callback.
   * @param tx Transaction to check.
   * @param accept Outparam to be set to `true` if the transaction is valid, `false` otherwise.
   */
  void checkTx(const Bytes& tx, const bool, int64_t&, bool& accept) override {
    GLOGDEBUG("TEST: TestMachine: checkTx()");
    std::string sig, nonce, op, val;
    accept = parseTransaction(tx, sig, nonce, op, val);
  }

  /**
   * FinalizedBlock ABCI callback.
   * @param height The height of the block that is being delivered for processing to advance the app state.
   * @param syncingToHeight If the execution is still catching up to head (block replay) this is less than height.
   * @param txs All transactions in the block that need to be executed.
   * @param appHash Outparam that needs to be filled with the new state hash of the application, if any.
   */
  void incomingBlock(
    std::unique_ptr<CometBlock> block, Bytes& appHash,
    std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
  ) override
  {
    GLOGDEBUG("TEST: TestMachine: incomingBlock(): height=" + std::to_string(block->height) + "; txs.size()="+std::to_string(block->txs.size()));
    incomingHeight_ = block->height;

    // If we get a finalized block height that is different from what our internal model is,
    //  that's an error: the consensus process would be finalizing a duplicate block, meaning
    //  it didn't correctly synchronize with the applicaiton.
    // It does not matter whether it is syncing to the height or not; our own current state should have
    //  been synchronized correctly via getCurrentState(). Whatever we report as the current height via
    //  getCurrentState() should be respected by cometbft so it doesn't give us a block that doesn't
    //  respect that current state, ever.
    if (block->height != h_ + 1) {
      GLOGFATAL_THROW("incomingBlock with out-of-sync height " + std::to_string(block->height) + "; app current height = " + std::to_string(h_));
    }

    // We need to process each transaction
    try {
      GLOGTRACE("incomingBlock: transaction count: " + std::to_string(block->txs.size()));
      for (const Bytes& tx : block->txs) {
        CometExecTxResult txRes; // Default tx result execution object: code: 0 (success)
        // parse and validate the transaction
        std::string sig, nonce, op, val;
        bool accept = parseTransaction(tx, sig, nonce, op, val);
        if (!accept) {
          GLOGFATAL_THROW("incomingBlock: the transaction is somehow invalid");
        }
        // parse value as int
        char* endptr;
        int64_t value = strtoll(val.c_str(), &endptr, 10);
        if (*endptr != '\0') {
          // Should not reach here since we validated the tx already
          GLOGFATAL_THROW("incomingBlock: transaction has an invalid value operand");
        }
        if (op == "+") {
          m_ += value;
        } else if (op == "-") {
          m_ -= value;
        } else if (op == "=") {
          m_ = value;
        } else if (op == "?") {
          // Reverts the transaction if the assert fails
          txRes.code = (m_ != value);
        } else if (op == "REVERT") {
          txRes.code = 1;
        } else {
          // Should not reach here since we validated the tx already
          GLOGFATAL_THROW("incomingBlock: transaction has an invalid operation");
        }
        GLOGXTRACE("TestMachine: incomingBlock updated m_ == " + std::to_string(m_));
        // Must provide Comet a tx result object for each transaction executed
        txResults.push_back(txRes);
      }
      // If all transactions are processed successfully, advance the height
      h_ = block->height;
      GLOGXTRACE("TestMachine: incomingBlock updated h_ == " + std::to_string(h_));
      // recompute the app_hash and return it
      updateAppHash();
      appHash = appHash_;
    } catch (...) {
      GLOGFATAL_THROW("incomingBlock: unexpected exception caugth");
    }
  }

  /**
   * PrepareProposal ABCI callback.
   * @param block The block being proposed (for reading; if you need to keep it, you must copy it explicitly).
   * @param accept Outparam to be set to `true` if the proposed block is valid, `false` otherwise.
   */
  void validateBlockProposal(const CometBlock& block, bool& accept) override {
    GLOGDEBUG("TEST: TestMachine: validateBlockProposal(): height=" + std::to_string(block.height) + "; txs.size()="+std::to_string(block.txs.size()));
    accept = true;
    for (const Bytes& tx : block.txs) {
      bool tx_accept;
      int64_t gas_limit;
      checkTx(tx, false, gas_limit, tx_accept);
      if (!tx_accept) {
        accept = false;
        return;
      }
    }
  }

  /**
   * Info ABCI callback.
   * @param height Outparam that must be set to the current block height that the execution environment is in.
   * @param appHash Outparam that must be set to the current state hash of the application, if any.
   */
  void getCurrentState(uint64_t& height, Bytes& appHash, std::string& appSemVer, uint64_t& appVersion) override {
    GLOGDEBUG("TEST: TestMachine: getCurrentState(): h_=" + std::to_string(h_));
    // return the currently computed apphash and the current height
    appHash = appHash_;
    height = h_;
    appSemVer = "1.0.0";
    appVersion = 0;
  }

  /**
   * Answers cometbft about what's the earliest block in the chain it shouldn't prune.
   * @param height Height of the first block in the chain that should not be deleted.
   */
  void persistState(uint64_t& height) override {
    GLOGDEBUG("TEST: TestMachine: persistState()");
    height = 0; // retain all blocks forever
  }
};

// FIXME/TODO: must time out of all future threads so testcases will eventually cleanup/exit
//             Or, actually, we should probably create helper classes (with or without help from macros)
//             that do away with the std::future boilerplate we are using to wait for conditions then
//             REQUIRE() that they are met.
namespace TComet {
  auto createTestDumpPath = SDKTestSuite::createTestDumpPath;
  auto generateCometTestPorts = SDKTestSuite::generateCometTestPorts;

  TEST_CASE("Comet Tests", "[integration][core][comet]") {
    // Very simple test flow that runs a single cometbft node that runs a single-validator blockchain
    // that can thus advance with a single validator producing blocks.
    // NOTE: This test showcases the ideal version of our std::future boilerplate for waiting for a condition to be met,
    //       but perhaps instead of copying it everywhere we should just replace this with something shorter (we would
    //       probably need macros that then call the REQUIRE() etc. macros within them).
    SECTION("CometBootTest") {
      std::string testDumpPath = createTestDumpPath("CometBootTest");

      GLOGDEBUG("TEST: Constructing Comet");

      // get free ports to run tests on
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();

      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2p_port, rpc_port);

      // Create a simple listener that just records that we got InitChain and what the current height is.
      class TestCometListener : public CometListener {
      public:
        std::atomic<bool> gotInitChain = false;
        std::atomic<uint64_t> finalizedHeight = 0;
        virtual void initChain(
          const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
          const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
        ) override
        {
          appHash.clear();
          GLOGDEBUG("TestCometListener: got initChain");
          gotInitChain = true;
        }
        virtual void incomingBlock(
          std::unique_ptr<CometBlock> block, Bytes& appHash,
          std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
        ) override
        {
          GLOGDEBUG("TestCometListener: got incomingBlock " + std::to_string(block->height));
          finalizedHeight = block->height;
          appHash.clear();
          txResults.resize(block->txs.size());

          // Here we just show that Eth addresses and CometBFT addresses differ,
          //   even though they are both derived from the same Secp256k1 private key.
          // Validator 0 should have these (keys are base64):
          // address: "A146C3E02DB4F8AAD5E859E35F4F7BCC094F0B13"
          // pubkey: "AiA6uTAC2S62d1DcwRAAj0hSosCdkCa1aTWlXWJeFA9W"
          // privkey: "+8+j8W0W3B9H68JbLoUTieIU4aNWjsumkuU8fQPN6tY=",
          Bytes addressBytes = Hex::toBytes(cometTestKeys[0].address);
          REQUIRE(Hex::toBytes("A146C3E02DB4F8AAD5E859E35F4F7BCC094F0B13") == addressBytes);
          Bytes pubBytes = base64::decode_into<Bytes>(cometTestKeys[0].pub_key);
          Bytes privBytes = base64::decode_into<Bytes>(cometTestKeys[0].priv_key);
          REQUIRE(block->proposerAddr == addressBytes);
          PubKey pubKey(pubBytes); // Compressed key (33 bytes)
          Address generatedAddress = Secp256k1::toAddress(pubKey); // Generate Eth address from validator pub key
          Address expectedAddress(addressBytes); // Validator address given to us by CometBFT, computed from the same validator pub key
          REQUIRE(generatedAddress != expectedAddress); // They are not the same, as expected
          Bytes emulCometAddrBytes = Comet::getCometAddressFromPubKey(pubBytes); // Let's emulate what CometBFT does to compute an address
          Address emulCometAddr(emulCometAddrBytes);
          GLOGDEBUG("Expected CometBFT address: " + Hex::fromBytes(addressBytes).get());
          GLOGDEBUG("Computed CometBFT address: " + Hex::fromBytes(emulCometAddrBytes).get());
          REQUIRE(emulCometAddr == expectedAddress); // Now they do match, so we know how to compute CometBFT addresses on our end
        }
      };
      TestCometListener cometListener;

      // Set up comet with single validator
      Comet comet(&cometListener, "", options);

      // Set pause at configured
      comet.setPauseState(CometState::CONFIGURED);

      GLOGDEBUG("TEST: Starting");

      // Start comet.
      comet.start();

      // --- config check ---

      GLOGDEBUG("TEST: Waiting configuration");

      // Waits for the pause state or error status
      REQUIRE(comet.waitPauseState(10000) == "");

      // --- start ABCI server ---

      comet.setPauseState(CometState::STARTED_ABCI);

      GLOGDEBUG("TEST: Waiting for ABCI server to be successfully started");

      // Waits for the pause state or error status
      REQUIRE(comet.waitPauseState(10000) == "");

      // --- start cometbft ---

      comet.setPauseState(CometState::STARTED_COMET);

      GLOGDEBUG("TEST: Waiting for 'cometbft start' to be successfully started");

      // Waits for the pause state or error status
      REQUIRE(comet.waitPauseState(10000) == "");

      // --- test ABCI connection ---

      // Set pause at tested the comet gRPC connection
      comet.setPauseState(CometState::TESTED_COMET);

      GLOGDEBUG("TEST: Waiting for ABCI connection test");

      // Waits for the pause state or error status
      REQUIRE(comet.waitPauseState(10000) == "");

      // --- Wait for an InitChain ABCI callback ---

      GLOGDEBUG("TEST: Waiting for CometBFT InitChain");

      const int initChainTimeoutSecs = 5;
      auto futureInitChain = std::async(std::launch::async, [&]() {
        auto startTime = std::chrono::steady_clock::now();
        auto endTime = startTime + std::chrono::seconds(initChainTimeoutSecs + 1);
        while (!cometListener.gotInitChain && std::chrono::steady_clock::now() < endTime) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureInitChain.wait_for(std::chrono::seconds(initChainTimeoutSecs)) != std::future_status::timeout);
      REQUIRE(cometListener.gotInitChain);
      REQUIRE_NOTHROW(futureInitChain.get());

      // --- Wait for a FinalizeBlock ABCI callback for a few blocks ---

      GLOGDEBUG("TEST: Waiting for CometBFT FinalizeBlock for 3 blocks");
      const int targetHeight = 3;
      const int finalizeBlockTimeoutSecs = 60;
      auto futureFinalizeBlock = std::async(std::launch::async, [&]() {
        auto startTime = std::chrono::steady_clock::now();
        auto endTime = startTime + std::chrono::seconds(finalizeBlockTimeoutSecs + 1);
        while (cometListener.finalizedHeight < targetHeight && std::chrono::steady_clock::now() < endTime) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock.wait_for(std::chrono::seconds(finalizeBlockTimeoutSecs)) != std::future_status::timeout);
      REQUIRE(cometListener.finalizedHeight >= targetHeight);
      REQUIRE_NOTHROW(futureFinalizeBlock.get());

      // --- stop ---

      GLOGDEBUG("TEST: Stopping...");

      REQUIRE(comet.getStatus()); // no error reported (must check before stop())

      // Stop comet.
      comet.stop();

      GLOGDEBUG("TEST: Stopped");

      REQUIRE(comet.getState() == CometState::STOPPED);

      GLOGDEBUG("TEST: Finished");
    }

    // Simple test that runs a blockchain/genesis with two validators, that is:
    //       getOptionsForCometTest( path , 0 , 2 );   // instance 1 of 2
    //       getOptionsForCometTest( path , 1 , 2 );   // instance 2 of 2
    // This is just another trivial test that ensures we can run a CometBFT blockchain
    //   with more than one validator being required to finalize and advance state.
    SECTION("CometBootTest2") {
      GLOGDEBUG("TEST: Constructing two Comet instances");

      // get free ports to run tests on
      auto ports = generateCometTestPorts(2);

      // Create two test dump (i.e. BDK options rootPath) directories, one for each comet instance.
      // This is needed because each BDK instance only supports one running comet instance normally,
      //   so each options/rootPath has one "comet" subdirectory in it to be the cometbft home dir.
      std::string testDumpPath0 = createTestDumpPath("CometBootTest2_0");
      const Options options0 = SDKTestSuite::getOptionsForTest(testDumpPath0, false, "", ports[0].p2p, ports[0].rpc, 0, 2, ports); // key 0 (totals 2 keys: 0 and 1)

      std::string testDumpPath1 = createTestDumpPath("CometBootTest2_1");
      const Options options1 = SDKTestSuite::getOptionsForTest(testDumpPath1, false, "", ports[1].p2p, ports[1].rpc, 1, 2, ports); // key 1 (totals 2 keys: 0 and 1)

      // Create a simple listener that just records that we got InitChain and what the current height is.
      class TestCometListener : public CometListener {
      public:
        std::atomic<bool> gotInitChain = false;
        std::atomic<uint64_t> finalizedHeight = 0;
        virtual void initChain(
          const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
          const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
        ) override
        {
          appHash.clear();
          GLOGDEBUG("TestCometListener: got initChain");
          gotInitChain = true;
        }
        virtual void incomingBlock(
          std::unique_ptr<CometBlock> block, Bytes& appHash,
          std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
        ) override
        {
          GLOGDEBUG("TestCometListener: got incomingBlock " + std::to_string(block->height));
          finalizedHeight = block->height;
          appHash.clear();
          txResults.resize(block->txs.size());
        }
      };

      // Instantiate the listener object twice, one for each running Comet instance
      TestCometListener cometListener0;
      TestCometListener cometListener1;

      // Set up our two running Comet instances
      Comet comet0(&cometListener0, "Comet0", options0);
      Comet comet1(&cometListener1, "Comet1", options1);

      // Start both Comet instances.
      GLOGDEBUG("TEST: Starting both Comet instances");
      comet0.start();
      comet1.start();

      // Wait for both Comet instances to find one finalized block
      GLOGDEBUG("TEST: Waiting for CometBFT FinalizeBlock to be called 3 times on both instances");
      int targetHeight = 3;
      auto futureFinalizeBlock = std::async(std::launch::async, [&]() {
        while (cometListener0.finalizedHeight < targetHeight || cometListener1.finalizedHeight < targetHeight) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock.wait_for(std::chrono::seconds(30)) != std::future_status::timeout);
      REQUIRE(cometListener0.finalizedHeight >= targetHeight);
      REQUIRE(cometListener1.finalizedHeight >= targetHeight);

      // Stop both cometbft instances
      GLOGDEBUG("TEST: Stopping both instances...");
      REQUIRE(comet0.getStatus()); // no error reported (must check before stop())
      comet0.stop();
      REQUIRE(comet1.getStatus()); // no error reported (must check before stop())
      comet1.stop();
      GLOGDEBUG("TEST: Stopped both instances");
      REQUIRE(comet0.getState() == CometState::STOPPED);
      REQUIRE(comet1.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Test Comet::getBlock() --> CometListener::getBlockResult()
    SECTION("CometGetBlockTest") {
      std::string testDumpPath = createTestDumpPath("CometGetBlockTest");

      GLOGDEBUG("TEST: Constructing Comet");

      const int64_t initialAppState = 0;
      const std::string initialAppHashString = bytesToString(serializeInt64(initialAppState));

      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();
      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, initialAppHashString, p2p_port, rpc_port);

      // Create a listener to trap getBlockResult
      class TestCometListener : public CometListener {
      public:
        std::atomic<int64_t> state = initialAppState;
        std::atomic<uint64_t> finalizedHeight = 0;
        std::atomic<uint64_t> blockResults = 0;
        std::string finalizedBlockHashStr;
        virtual void initChain(
          const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
          const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
        ) {
          appHash = serializeInt64(state);
        }
        virtual void getCurrentState(uint64_t& height, Bytes& appHash, std::string& appSemVer, uint64_t& appVersion) {
          height = finalizedHeight;
          appHash = serializeInt64(state);
          appSemVer = "1.0.0";
          appVersion = 0;
        }
        virtual void sendTransactionResult(const uint64_t tId, const bool success, const json& response, const std::string& txHash, const Bytes& tx) override {
          GLOGDEBUG("TestCometListener: got sendTransactionResult(): " + response.dump() + ", txHash: " + txHash + ", success: " + std::to_string(success));
          REQUIRE(success == true);
        }
        virtual void incomingBlock(
          std::unique_ptr<CometBlock> block, Bytes& appHash,
          std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
        ) override
        {
          // false = no 0x ; true = uppercase ABCDEF (since that's what CometBFT gives us when answering the getblock RPC call)
          finalizedBlockHashStr = Hash(block->hash).hex(false, true).get();
          GLOGDEBUG(
            "TestCometListener: got incomingBlock(): height = " + std::to_string(block->height) +
            ", tx count: " + std::to_string(block->txs.size()) +
            ", hash = " + finalizedBlockHashStr
          );
          finalizedHeight = block->height;
          state += block->txs.size(); // state is a transaction counter, tx content is empty/ignored
          appHash = serializeInt64(state);
          txResults.resize(block->txs.size()); // just accept
        }
        virtual void getBlockResult(
          const uint64_t tId, const bool success, const json& response, const uint64_t blockHeight
        ) override {
          GLOGDEBUG(
            "TestCometListener: getBlockResult(): height = " + std::to_string(blockHeight) +
            " response = " + response.dump()
          );
          REQUIRE(success == true);
          REQUIRE(finalizedHeight == blockHeight);
          REQUIRE(finalizedBlockHashStr == response["result"]["block_id"]["hash"].get<std::string>());
          ++blockResults;
        }
      };
      TestCometListener cometListener;
      Comet comet(&cometListener, "", options);

      // Need to wait for RUNNING state
      comet.setPauseState(CometState::RUNNING);
      GLOGDEBUG("TEST: Starting comet...");
      comet.start();
      GLOGDEBUG("TEST: Waiting RUNNING state...");
      REQUIRE(comet.waitPauseState(30000) == "");
      comet.setPauseState();

      // Sleep a bit because we don't want to pick up the first block.
      // Just so we get a block JSON in the logs that has e.g. an actual previous block.
      std::this_thread::sleep_for(std::chrono::seconds(2));

      // Send three transactions that should be included in whatever the next block height happens to be.
      GLOGDEBUG("TEST: Send 3 transactions");
      REQUIRE(comet.sendTransaction({1}) > 0);
      REQUIRE(comet.sendTransaction({2}) > 0);
      REQUIRE(comet.sendTransaction({3}) > 0);

      // Wait until the state advances to a height that has the three transactions
      GLOGDEBUG("TEST: Wait for the 3 transactions to be in a finalized block");
      for (int millisecs = 0; cometListener.state < 3; ++millisecs) {
        REQUIRE(millisecs < 5000);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }

      // Whatever the head block is now, that's the one we are going to fetch
      // Capturing the height here works since blocks take a lot longer than 1ms to be produced
      uint64_t getBlockHeight = cometListener.finalizedHeight;

      // Request block via RPC
      GLOGDEBUG("TEST: getBlock(" + std::to_string(getBlockHeight) + ")");
      bool success = comet.getBlock(getBlockHeight);
      REQUIRE(success == true);

      // Wait for block result
      GLOGDEBUG("TEST: Wait for getBlockResult()...");
      for (int millisecs = 0; cometListener.blockResults < 1; ++millisecs) {
        REQUIRE(millisecs < 5000);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }

      // Don't need to unpause, can just stop
      GLOGDEBUG("TEST: Stopping...");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Simple test that checks we can control block production with dispatching
    // one transaction per block while running cometbft in stepMode_ == true.
    SECTION("CometTxTest") {
      std::string testDumpPath = createTestDumpPath("CometTxTest");

      GLOGDEBUG("TEST: Constructing Comet");

      // get free ports to run tests on
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();

      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, true, "", p2p_port, rpc_port); // stepMode enabled

      const int txSize = 1048576;

      const uint8_t txContentByte = 0xde;
      const uint8_t txBorderByte = 0xad;

      // Default sha256 computed by CometBFT
      //static const std::string transactionHash = "2A62F69DB37417A3EB7E72219BDE4D6ADCD1A9878527DA245D4CC30FD1F899AB";
      // Eth sha3 computed by our patched CometBFT
      static const std::string transactionHash = "98922D4C7850BC46439DFFE434AAC9523F64A5D711B74ADDF8D5665184E0F2C3";

      // Create a simple listener that just records that we got InitChain and what the current height is.
      class TestCometListener : public CometListener {
      public:
        std::atomic<bool> gotInitChain = false;
        std::atomic<uint64_t> finalizedHeight = 0;
        std::atomic<int> txCount = 0;
        std::atomic<int> gotTxCheck = 0;
        virtual void initChain(
          const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
          const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
        ) override
        {
          appHash.clear();
          GLOGDEBUG("TestCometListener: got initChain");
          gotInitChain = true;
        }
        virtual void incomingBlock(
          std::unique_ptr<CometBlock> block, Bytes& appHash,
          std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
        ) override
        {
          GLOGDEBUG("TestCometListener: got incomingBlock " + std::to_string(block->height));
          if (block->txs.size() != 0) {
            REQUIRE(block->txs.size() == 1);
            REQUIRE(block->txs[0].size() == txSize);
            REQUIRE(block->txs[0][0] == txBorderByte);
            bool err = false;
            for (int i = 1; i < block->txs[0].size() - 1; ++i) {
              if (block->txs[0][i] != txContentByte) {
                err = true;
                break;
              }
            }
            REQUIRE(err == false);
            REQUIRE(block->txs[0][block->txs[0].size()-1] == txBorderByte);
            ++txCount;
          }
          finalizedHeight = block->height;
          appHash.clear();
          txResults.resize(block->txs.size());
        }
        virtual void sendTransactionResult(const uint64_t tId, const bool success, const json& response, const std::string& txHash, const Bytes& tx) override {
          GLOGDEBUG("TestCometListener: got sendTransactionResult: " + response.dump() + ", txHash: " + txHash + ", success: " + std::to_string(success));
          REQUIRE(success == true);
          REQUIRE(tx.size() == txSize);
          REQUIRE(txHash == transactionHash);
        }
        virtual void checkTransactionResult(const uint64_t tId, const bool success, const json& response, const std::string& txHash) override {
          size_t jsonSize = response.dump().size();
          GLOGDEBUG("TestCometListener: got checkTransactionResult: " + std::to_string(jsonSize) + " response json bytes.");
          REQUIRE(jsonSize > txSize); // between json overhead and base64 encoding, this has to hold
          REQUIRE(success == true);
          ++gotTxCheck;
        }
      };
      TestCometListener cometListener;

      // Set up comet with single validator, no empty blocks and very large timeouts,
      //   which essentially makes cometbft only produce a block when we send a tx.
      Comet comet(&cometListener, "", options);

      // Start comet
      comet.start();

      // Wait for InitChain
      GLOGDEBUG("TEST: Waiting for CometBFT InitChain");
      auto futureInitChain = std::async(std::launch::async, [&]() {
        while (!cometListener.gotInitChain) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureInitChain.wait_for(std::chrono::seconds(5)) != std::future_status::timeout);
      REQUIRE(cometListener.gotInitChain);

      // Wait for chain to advance to height==1
      // This also ensures we are in RUNNING state, which is required now for sendTransaction()
      // Apparently, even with produce empty blocks set to false, it produces the first block without
      //   any transactions for some reason.
      GLOGDEBUG("TEST: Waiting for CometBFT FinalizeBlock for height 1 (block 1 is created even when set to not create empty blocks)");
      auto futureFinalizeBlock1 = std::async(std::launch::async, [&]() {
        while (cometListener.finalizedHeight < 1) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock1.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);
      REQUIRE(cometListener.finalizedHeight == 1); // require exactly height 1

      // Sleep for a while: this is where block production could have
      //   most certainly advanced by now if we are allowing empty blocks
      //   to be produced and the block interval params were otherwise correct.
      // This 10s wait time is probably overkill, but we need at least one test
      //   to waste this time to ensure that stepMode_ is indeed working.
      GLOGDEBUG("TEST: Waiting to check that chain does not advance past height 1 until a transaction is sent (10s)");
      std::this_thread::sleep_for(std::chrono::seconds(10));

      // Ensure blockchain has indeed not advanced at all
      GLOGDEBUG("TEST: Checking that chain has not advanced past height 1 without a transaction");
      REQUIRE(cometListener.finalizedHeight == 1);

      // Build a large transaction
      Bytes largeTransaction(txSize, txContentByte);
      largeTransaction[0] = txBorderByte;
      largeTransaction[largeTransaction.size()-1] = txBorderByte;

      // Utils::sha256() should match the expected CometBFT-produced transaction hash
      // hex(false, true) returns a Hex object without "0x" and uppercase "ABCDEF" (char data)
      // Hex::get() returns itself as a std::string
      //Hash sha256txHash;
      //Utils::sha256(largeTransaction, sha256txHash);
      //REQUIRE(sha256txHash.hex(false, true).get() == transactionHash);
      //
      // With our patched CometBFT, it must match eth sha3 instead.
      Hash sha3txHash = Utils::sha3(largeTransaction);
      REQUIRE(sha3txHash.hex(false, true).get() == transactionHash);

      // Send the transaction to cause a block to be produced
      GLOGDEBUG("TEST: Sending transaction");
      uint64_t tId = comet.sendTransaction(largeTransaction);
      REQUIRE(tId > 0); // Ensure RPC was actually called

      // Wait for chain to advance
      GLOGDEBUG("TEST: Waiting for CometBFT FinalizeBlock for height 2");
      auto futureFinalizeBlock2 = std::async(std::launch::async, [&]() {
        while (cometListener.finalizedHeight < 2) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock2.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);
      REQUIRE(cometListener.finalizedHeight == 2); // require exactly height 2

      // Require successful processing of the transaction we sent
      REQUIRE(cometListener.txCount == 1);

      // Check the transaction
      // Actually, you need to loop making multiple checkTransaction() calls until you get one
      // that succeeds, since CometBFT takes some time to index the transaction AFTER it has successfully
      // been included in a block.
      // In any case, it has to be able to index the successful transaction that DID go in a block in
      // say 3 seconds, so it's fine if we just wait upfront and then send one check request (simpler).
      std::this_thread::sleep_for(std::chrono::seconds(3));
      comet.checkTransaction(transactionHash);
      GLOGDEBUG("TEST: Waiting for transaction check...");
      auto futureCheckTx = std::async(std::launch::async, [&]() {
        while (cometListener.gotTxCheck < 1) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureCheckTx.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);
      REQUIRE(cometListener.gotTxCheck == 1);

      // Stop
      GLOGDEBUG("TEST: Stopping...");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Simple test that checks that failed transactions are returned to the listener.
    SECTION("CometTxFailTest") {
      std::string testDumpPath = createTestDumpPath("CometTxFailTest");

      GLOGDEBUG("TEST: Constructing Comet");

      const int txSize = 10000000; // Transaction is too large (10 MB)

      // Create a simple listener that just records that we got InitChain and what the current height is.
      class TestCometListener : public CometListener {
      public:
        std::atomic<uint64_t> expectedTxId_ = 0;
        std::atomic<int> failTxCount = 0;
        virtual void sendTransactionResult(const uint64_t tId, const bool success, const json& response, const std::string& txHash, const Bytes& tx) override {
          GLOGDEBUG("TestCometListener: got sendTransactionResult: " + response.dump() + ", txHash: " + txHash);
          REQUIRE(success == false); // we expect the only tx sent by this testcase to fail
          REQUIRE(tId == expectedTxId_);
          REQUIRE(tx.size() == txSize);
          ++failTxCount;
        }
      };
      TestCometListener cometListener;

      // get free ports to run tests on
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();

      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, true, "", p2p_port, rpc_port); // stepMode enabled

      // Set up comet with single validator
      Comet comet(&cometListener, "", options);

      // Start comet
      comet.start();

      // Need to wait for RUNNING state before sending transactions now unfortunately
      GLOGDEBUG("TEST: Waiting RUNNING state before sending transaction....");
      comet.setPauseState(CometState::RUNNING);
      REQUIRE(comet.waitPauseState(30000) == "");
      comet.setPauseState();

      // Send a transaction to cause a block to be produced
      GLOGDEBUG("TEST: Sending transaction");
      std::vector<uint8_t> largeTransaction(txSize, 0x00);
      cometListener.expectedTxId_ = comet.sendTransaction(largeTransaction);
      REQUIRE(cometListener.expectedTxId_ > 0); // ensure it got sent

      // Wait for failTxCount
      GLOGDEBUG("TEST: Waiting for sendTransaction to fail");
      auto futureFailTx = std::async(std::launch::async, [&]() {
        while (cometListener.failTxCount < 1) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFailTx.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);

      // Require that the transaction has failed
      REQUIRE(cometListener.failTxCount == 1);

      // Stop
      GLOGDEBUG("TEST: Stopping...");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Test for transaction results such as reverted transaction or transaction return data
    SECTION("CometTxResultTest") {
      std::string testDumpPath = createTestDumpPath("CometTxResultTest");

      GLOGDEBUG("TEST: Constructing Comet");

      // Create a TestMachine with app_hash enabled.
      TestMachine cometListener(true);

      // get free ports to run tests on
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();

      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, cometListener.getAppHashString(), p2p_port, rpc_port);

      // Set up comet with single validator and no stepMode.
      Comet comet(&cometListener, "", options);

      // Start comet.
      GLOGDEBUG("TEST: Starting Comet");
      comet.start();

      // Need to wait for RUNNING state before sending transactions now unfortunately
      GLOGDEBUG("TEST: Waiting RUNNING state before sending transaction....");
      comet.setPauseState(CometState::RUNNING);
      REQUIRE(comet.waitPauseState(30000) == "");
      comet.setPauseState();

      // Send transactions
      uint64_t succeedAssertTxId = comet.sendTransaction(TestMachine::toBytes("SIG 1 ? 0")); // m_ == 0 so this returndata is true
      REQUIRE(succeedAssertTxId > 0);
      uint64_t failAssertTxId = comet.sendTransaction(TestMachine::toBytes("SIG 2 ? 9876")); // m_ == 0 so this returndata is false
      REQUIRE(failAssertTxId > 0);
      uint64_t revertTxId = comet.sendTransaction(TestMachine::toBytes("SIG 3 REVERT 1111")); // operand (1111) is ignored when REVERT op
      REQUIRE(revertTxId > 0);

      // It's just simpler to wait for some large amount of time which guarantees that the transactions were included in a block
      std::this_thread::sleep_for(std::chrono::seconds(5));

      // After waiting a lot we can just call checkTransaction() to get the results since the txHash will already have resolved
      // and the /tx endpoint will return the transaction result (sufficient time for the successful tx indexing to run also)
      comet.checkTransaction(cometListener.getSendTransactionHash(succeedAssertTxId));
      comet.checkTransaction(cometListener.getSendTransactionHash(failAssertTxId));
      comet.checkTransaction(cometListener.getSendTransactionHash(revertTxId));

      // And now just wait a little longer so that the Comet engine can make the 3 /tx RPC calls for sure
      std::this_thread::sleep_for(std::chrono::seconds(3));

      // After this long wait we expect the whole send/check pipeline must have resolved for all transactions
      std::string succeedAssertResult = cometListener.getCheckTransactionResult(succeedAssertTxId);
      std::string failAssertResult = cometListener.getCheckTransactionResult(failAssertTxId);
      std::string revertResult = cometListener.getCheckTransactionResult(revertTxId);

      GLOGDEBUG("TEST: succeedAssertResult: " + succeedAssertResult);
      GLOGDEBUG("TEST: failAssertResult: " + failAssertResult);
      GLOGDEBUG("TEST: revertResult: " + revertResult);

      // It's faster if we just assert for the expected code field substring in the json string
      REQUIRE(succeedAssertResult.find("\"code\":0,") != std::string::npos); // code == 0: not reverted
      REQUIRE(failAssertResult.find("\"code\":1,") != std::string::npos); // code == 1: reverted
      REQUIRE(revertResult.find("\"code\":1,") != std::string::npos); // code == 1: reverted

      // Stop
      GLOGDEBUG("TEST: Stopping...");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Stop at block M and restart test with no block replay, 1 validator
    // (snapshotted state at M before shutdown reported by Info on restart)
    // Non-empty transactions and verify that it reaches the same end state
    SECTION("CometRestartTest") {
      std::string testDumpPath = createTestDumpPath("CometRestartTest");

      GLOGDEBUG("TEST: Constructing Comet");

      TestMachine cometListener;

      // get free ports to run tests on
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();

      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, true, cometListener.getAppHashString(), p2p_port, rpc_port); // stepMode enabled

      // Set up comet with single validator
      Comet comet(&cometListener, "", options);

      // Start comet.
      GLOGDEBUG("TEST: Starting Comet");
      comet.start();

      // Need to wait for RUNNING state before sending transactions now unfortunately
      GLOGDEBUG("TEST: Waiting RUNNING state before sending transaction....");
      comet.setPauseState(CometState::RUNNING);
      REQUIRE(comet.waitPauseState(30000) == "");
      comet.setPauseState();

      // Should stop at height 10
      // Don't send a transation for height 1, since height 1 is seemingly produced
      // even without a transaction from the app (empty block even with produce
      // empty blocks option disabled).
      GLOGDEBUG("TEST: Sending several ++m_ transactions...");
      int targetHeight = 10;
      int expectedMachineMemoryValue = 0;
      for (int i = 1; i <= targetHeight; ++i) {

        GLOGDEBUG("TEST: Height=" + std::to_string(i));
        // send a transaction (skip height==1 as that height is produced regardless).
        if (i != 1) {
          // transaction increments the memory cell (++cometListener.m_)
          // The second parameter (i) is serving as the nonce (need to uniquify the transaction
          //   otherwise it is understood as a replay).
          std::string transaction = "SIG " + std::to_string(i) + " + 1";
          GLOGDEBUG("TEST: Sending transaction: " + transaction);
          Bytes transactionBytes(transaction.begin(), transaction.end());
          comet.sendTransaction(transactionBytes);
          ++expectedMachineMemoryValue;
        }

        // Wait for chain to advance
        auto futureFinalizeBlock = std::async(std::launch::async, [&]() {
          while (cometListener.h_ < i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        });
        REQUIRE(futureFinalizeBlock.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);

        // Ensure the block and transaction had the intended effect on the machine
        GLOGDEBUG("TEST: Checking we are at block " + std::to_string(i) + " and m_ == " + std::to_string(expectedMachineMemoryValue));
        REQUIRE(cometListener.h_ == i);
        REQUIRE(cometListener.m_ == expectedMachineMemoryValue);
      }

      // Stop comet.
      GLOGDEBUG("TEST: Stopping comet (before restart step)");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);

      // Before stopping again, ensure that we are in the running state (otherwise we can
      // finish replay before we get to opening our RPC connection, which generates
      // unnecessary logging and RPC connection retries).
      comet.setPauseState(CometState::RUNNING);

      // Restart comet
      GLOGDEBUG("TEST: Restarting");
      comet.start();
      GLOGDEBUG("TEST: Restarted");

      // This behavior actually depends on the app hash / commit hash changes;
      // cometbft produces empty blocks regardless of the create-empty-blocks setting if
      // there's a change in app hash / commit hash (not sure why or how that works exactly).
      // In any case, we can't depend on it; the empty blocks option is for optimizing the
      // network, not creating a step-mode for block production / debugging.
      //
      //   So it turns out that upon a successful restart, we should get a block produced
      //    that is empty (again, ignoring our "dont't produce empty blocks) config.
      //   That's actually useful, because it gives us a condition to wait for here.
      //   In addition, the TestMachine class will error out if the restart generates a
      //    bad incomingBlock() callback that would ignore what getCurrentState() is
      //    informing cometbft.
      //
      // Wait for the last non-empty block we created before (targetHeight)
      auto futureFinalizeBlock = std::async(std::launch::async, [&]() {
        while (cometListener.h_ < targetHeight) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);
      REQUIRE(cometListener.h_ >= targetHeight); // We *might* produce more blocks (empty blocks), which is fine
      REQUIRE(cometListener.m_ == expectedMachineMemoryValue); // Double-check that we didn't screw up the previous state

      // Waits for RUNNING so we know we are past RPC connection established and so we can just stop now.
      REQUIRE(comet.waitPauseState(60000) == "");
      comet.setPauseState(); // unset the pause state (not needed since stop() does it, but nicer)

      // Stop
      GLOGDEBUG("TEST: Stopping...");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Stop at block M and restart test with block replay from M/2, 1 validator
    // (Info on restart reports block M/2 thus replays M/2+1 to M)
    // Non-empty transactions and verify that it reaches the same end state
    SECTION("CometReplayTest") {
      std::string testDumpPath = createTestDumpPath("CometReplayTest");

      GLOGDEBUG("TEST: Constructing Comet");

      TestMachine cometListener;

      // get free ports to run tests on
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();

      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, true, cometListener.getAppHashString(), p2p_port, rpc_port); // stepMode enabled

      // Set up comet with single validator
      Comet comet(&cometListener, "", options);

      // Start comet.
      GLOGDEBUG("TEST: Starting Comet");
      comet.start();

      // Need to wait for RUNNING state before sending transactions now unfortunately
      GLOGDEBUG("TEST: Waiting RUNNING state before sending transaction....");
      comet.setPauseState(CometState::RUNNING);
      REQUIRE(comet.waitPauseState(30000) == "");
      comet.setPauseState();

      // Should stop at height 10
      // Don't send a transation for height 1, since height 1 is seemingly produced
      // even without a transaction from the app (empty block even with produce
      // empty blocks option disabled).
      GLOGDEBUG("TEST: Sending several ++m_ transactions...");
      int targetHeight = 10;
      int expectedMachineMemoryValue = 0;
      for (int i = 1; i < targetHeight; ++i) {

        GLOGDEBUG("TEST: Height=" + std::to_string(i));
        // send a transaction (skip height==1 as that height is produced regardless).
        if (i != 1) {
          // transaction increments the memory cell (++cometListener.m_)
          // The second parameter (i) is serving as the nonce (need to uniquify the transaction
          //   otherwise it is understood as a replay).
          std::string transaction = "SIG " + std::to_string(i) + " + 1";
          GLOGDEBUG("TEST: Sending transaction: " + transaction);
          Bytes transactionBytes(transaction.begin(), transaction.end());
          comet.sendTransaction(transactionBytes);
          ++expectedMachineMemoryValue;
        }

        // Wait for chain to advance
        auto futureFinalizeBlock = std::async(std::launch::async, [&]() {
          while (cometListener.h_ < i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        });
        REQUIRE(futureFinalizeBlock.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);

        // Ensure the block and transaction had the intended effect on the machine
        GLOGDEBUG("TEST: Checking we are at block " + std::to_string(i) + " and m_ == " + std::to_string(expectedMachineMemoryValue));
        REQUIRE(cometListener.h_ == i);
        REQUIRE(cometListener.m_ == expectedMachineMemoryValue);
      }

      // Stop comet.
      GLOGDEBUG("TEST: Stopping comet (before restart step)");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);

      // Here we will pretend that our node has crashed, and thus we have rolled back
      // our state to a previously-saved snapshot state, and so we need cometbft to
      // replay some blocks for us.
      GLOGDEBUG("TEST: Rolling back state (h_ == " + std::to_string(cometListener.h_) + ", m_ == " + std::to_string(cometListener.m_) + ")");
      int finalAppState = cometListener.m_;
      int finalAppHeight = cometListener.h_;
      int snapshotAppHeight = cometListener.h_ / 2;
      for (int i = finalAppHeight; i > snapshotAppHeight; --i) {
        // Since all transactions we send to the app do ++m_, then each
        //  height we unstack from the blockchain means we need to do --m_
        //  (remember that this doesn't apply to height==1 since the first
        //  block is empty because cometbft doesn't strictly respect the
        //  "don't produce empty blocks" option, but since we are unstacking
        //  it only back to h_/2, and h_ is like 9 here, then we should be
        //  well clear off of accidentally unstacking the NOP block 1.)
        --cometListener.h_;
        --cometListener.m_;
        cometListener.updateAppHash(); // since we changed m_
      }
      GLOGDEBUG("TEST: Rolled back state (h_ == " + std::to_string(cometListener.h_) + ", m_ == " + std::to_string(cometListener.m_) + ")");

      // Set the requiredSyncingToHeight_ into the machine (will throw if it doesn't match)
      cometListener.requiredSyncingToHeight_ = finalAppHeight;

      // Before stopping again, ensure that we are in the running state (otherwise we can
      // finish replay before we get to opening our RPC connection, which generates
      // unnecessary logging and RPC connection retries).
      comet.setPauseState(CometState::RUNNING);

      // Restart comet
      GLOGDEBUG("TEST: Restarting");
      comet.start();
      GLOGDEBUG("TEST: Restarted");

      // Wait until we get back to the finalAppHeight we recorded before the rollback.
      auto futureFinalizeBlock = std::async(std::launch::async, [&]() {
        while (cometListener.h_ < finalAppHeight) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);
      REQUIRE(cometListener.h_ == finalAppHeight);
      REQUIRE(cometListener.m_ == finalAppState); // Double-check we reproduced the state after the replay

      // Reset the required syncing to height, no longer syncing
      cometListener.requiredSyncingToHeight_ = 0;

      // Sleep a bit and ensure we didn't get some garbage added to the chain afterwards
      std::this_thread::sleep_for(std::chrono::seconds(10));
      REQUIRE(cometListener.h_ == finalAppHeight);
      REQUIRE(cometListener.m_ == finalAppState);

      // Waits for RUNNING so we know we are past RPC connection established and so we can just stop now.
      REQUIRE(comet.waitPauseState(60000) == "");
      comet.setPauseState(); // unset the pause state (not needed since stop() does it, but nicer)

      // Stop
      GLOGDEBUG("TEST: Stopping...");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Produce some blocks (without stepMode), stop, rewind to genesis and replay,
    // with app_hash computing over m_ enabled.
    SECTION("CometReplayAppHashTest") {
      std::string testDumpPath = createTestDumpPath("CometReplayAppHashTest");

      GLOGDEBUG("TEST: Constructing Comet");

      // Create a TestMachine with app_hash enabled.
      TestMachine cometListener(true);

      // get free ports to run tests on
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();

      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, cometListener.getAppHashString(), p2p_port, rpc_port);

      // Set up comet with single validator and no stepMode.
      Comet comet(&cometListener, "", options);

      // Start comet.
      GLOGDEBUG("TEST: Starting Comet");
      comet.start();

      // Need to wait for RUNNING state before sending transactions now unfortunately
      GLOGDEBUG("TEST: Waiting RUNNING state before sending transaction....");
      comet.setPauseState(CometState::RUNNING);
      REQUIRE(comet.waitPauseState(30000) == "");
      comet.setPauseState();

      // Send several transactions across different blocks (stepMode is disabled,
      // so cometbft can produce empty blocks).
      GLOGDEBUG("TEST: Sending several ++m_ transactions...");
      int numTxs = 10;
      int64_t expectedMachineMemoryValue = 0;
      for (int i = 0; i < numTxs; ++i) {

        // transaction increments the memory cell (++cometListener.m_)
        // The second parameter (i) is serving as the nonce (need to uniquify the transaction
        //   otherwise it is understood as a replay).
        std::string transaction = "SIG " + std::to_string(i) + " + 1";
        GLOGDEBUG("TEST: Sending transaction: " + transaction);
        Bytes transactionBytes(transaction.begin(), transaction.end());
        comet.sendTransaction(transactionBytes);
        ++expectedMachineMemoryValue;

        // Wait for memory cell to update (meaning the transaction was picked up)
        GLOGDEBUG("TEST: Waiting for m_ == " + std::to_string(expectedMachineMemoryValue));
        auto futureMemoryUpdated = std::async(std::launch::async, [&]() {
          while (cometListener.m_ != expectedMachineMemoryValue) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        });
        REQUIRE(futureMemoryUpdated.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);

        // Log the appHash
        GLOGDEBUG("TEST: AppHash is now: " + bytesToString(cometListener.appHash_));

        // Ensure the block and transaction had the intended effect on the machine
        GLOGDEBUG("TEST: Checking m_ == " + std::to_string(expectedMachineMemoryValue));
        REQUIRE(cometListener.m_ == expectedMachineMemoryValue);
      }

      // Stop comet.
      GLOGDEBUG("TEST: Stopping comet (before restart step)");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);

      // Roll back the application state to genesis state.
      GLOGDEBUG("TEST: Rolling back state to genesis");
      cometListener.h_ = 0;
      cometListener.m_ = 0;
      cometListener.updateAppHash(); // since we changed m_

      // Before stopping again, ensure that we are in the running state (otherwise we can
      // finish replay before we get to opening our RPC connection, which generates
      // unnecessary logging and RPC connection retries).
      comet.setPauseState(CometState::RUNNING);

      // Restart comet
      GLOGDEBUG("TEST: Restarting");
      comet.start();
      GLOGDEBUG("TEST: Restarted");

      // Wait until m_ is restored (we don't have to determine in what height this happens).
      GLOGDEBUG("TEST: Waiting for catch up to m_ == " + std::to_string(expectedMachineMemoryValue));
      auto futureMemoryUpdated = std::async(std::launch::async, [&]() {
        while (cometListener.m_ != expectedMachineMemoryValue) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureMemoryUpdated.wait_for(std::chrono::seconds(60)) != std::future_status::timeout);
      GLOGDEBUG("TEST: Final check for m_ == " + std::to_string(expectedMachineMemoryValue));
      REQUIRE(cometListener.m_ == expectedMachineMemoryValue);

      // Waits for RUNNING so we know we are past RPC connection established and so we can just stop now.
      REQUIRE(comet.waitPauseState(60000) == "");
      comet.setPauseState(); // unset the pause state (not needed since stop() does it, but nicer)

      // Stop
      GLOGDEBUG("TEST: Stopping...");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Validator produces blocks, then launch another non-validator node
    // that connects to it and syncs from some block height.
    SECTION("CometSyncTest") {
      GLOGDEBUG("TEST: Constructing two Comet instances");

      // Instantiate the listener object twice, one for each running Comet instance
      TestMachine cometListener0(true);
      TestMachine cometListener1(true);

      // get free ports to run tests on
      auto ports = generateCometTestPorts(2);

      // Create two test dump (i.e. BDK options rootPath) directories, one for each comet instance.
      // This is needed because each BDK instance only supports one running comet instance normally,
      //   so each options/rootPath has one "comet" subdirectory in it to be the cometbft home dir.
      // numKeys == 2 (keys 0 and 1), and numNonValidators (last param) == 1, since only comet0 is
      //   a validator; comet1 is a nonvalidator that will sync to the chain mined only by comet0.
      std::string testDumpPath0 = createTestDumpPath("CometSyncTest_0");
      const Options options0 = SDKTestSuite::getOptionsForTest(testDumpPath0, false, cometListener0.getAppHashString(), ports[0].p2p, ports[0].rpc, 0, 2, ports, 1);

      std::string testDumpPath1 = createTestDumpPath("CometSyncTest_1");
      const Options options1 = SDKTestSuite::getOptionsForTest(testDumpPath1, false, cometListener1.getAppHashString(), ports[1].p2p, ports[1].rpc, 1, 2, ports, 1);

      // Set up our two running Comet instances
      Comet comet0(&cometListener0, "Comet0", options0);
      Comet comet1(&cometListener1, "Comet1", options1);

      // Start the validator first so the chain can advance to the target block height.
      GLOGDEBUG("TEST: Starting validator (node 0)");
      comet0.start();

      // Need to wait for RUNNING state before sending transactions now unfortunately
      GLOGDEBUG("TEST: Waiting RUNNING state before sending transaction....");
      comet0.setPauseState(CometState::RUNNING);
      REQUIRE(comet0.waitPauseState(30000) == "");
      comet0.setPauseState();

      // Send several transactions across different blocks (stepMode is disabled,
      // so cometbft can produce empty blocks).
      GLOGDEBUG("TEST: Sending several ++m_ transactions...");
      int numTxs = 3;
      int64_t expectedMachineMemoryValue = 0;
      for (int i = 0; i < numTxs; ++i) {

        // transaction increments the memory cell (++cometListener.m_)
        // The second parameter (i) is serving as the nonce (need to uniquify the transaction
        //   otherwise it is understood as a replay).
        std::string transaction = "SIG " + std::to_string(i) + " + 1";
        GLOGDEBUG("TEST: Sending transaction: " + transaction);
        Bytes transactionBytes(transaction.begin(), transaction.end());
        comet0.sendTransaction(transactionBytes);
        ++expectedMachineMemoryValue;

        // Wait for memory cell to update (meaning the transaction was picked up)
        GLOGDEBUG("TEST: Waiting for m_ == " + std::to_string(expectedMachineMemoryValue));
        auto futureMemoryUpdated = std::async(std::launch::async, [&]() {
          while (cometListener0.m_ != expectedMachineMemoryValue) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        });
        REQUIRE(futureMemoryUpdated.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);

        // Log the appHash
        GLOGDEBUG("TEST: AppHash is now: " + cometListener0.getAppHashString()); //std::to_string(Utils::bytesToInt64(cometListener0.appHash_)));

        // Ensure the block and transaction had the intended effect on the machine
        GLOGDEBUG("TEST: Checking m_ == " + std::to_string(expectedMachineMemoryValue));
        REQUIRE(cometListener0.m_ == expectedMachineMemoryValue);
      }

      // Fetch the current block height (any value here is good, even if this is racing
      // block production, since any h_ value here is guaranteed to have the state after
      // the test transactions above, which is what matters).
      uint64_t comet1StartHeight = cometListener0.h_;
      uint64_t comet1StartMachineMemoryValue = cometListener0.m_;
      Bytes comet1StartAppHash = cometListener0.appHash_;
      std::string comet1StartAppHashStr = bytesToString(comet1StartAppHash);

      GLOGDEBUG(
        "TEST: comet1StartHeight will be " + std::to_string(comet1StartHeight) +
        ", comet1StartMachineMemoryValue will be " + std::to_string(comet1StartMachineMemoryValue) +
        ", comet1StartAppHash will be " + comet1StartAppHashStr
      );

      // Wait for comet0 to produce at least one more block
      auto futureFinalizeBlock = std::async(std::launch::async, [&]() {
        while (cometListener0.h_ <= comet1StartHeight) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);
      REQUIRE(cometListener0.h_ > comet1StartHeight);

      // Add another set of transactions to produce a final target state
      // Send several transactions across different blocks (stepMode is disabled,
      // so cometbft can produce empty blocks).
      GLOGDEBUG("TEST: Sending more ++m_ transactions...");
      int startTxs = numTxs;
      numTxs = 3;
      for (int i = startTxs; i < startTxs + numTxs; ++i) {

        // transaction increments the memory cell (++cometListener.m_)
        // The second parameter (i) is serving as the nonce (need to uniquify the transaction
        //   otherwise it is understood as a replay).
        std::string transaction = "SIG " + std::to_string(i) + " + 1";
        GLOGDEBUG("TEST: Sending transaction: " + transaction);
        Bytes transactionBytes(transaction.begin(), transaction.end());
        comet0.sendTransaction(transactionBytes);
        ++expectedMachineMemoryValue;

        // Wait for memory cell to update (meaning the transaction was picked up)
        GLOGDEBUG("TEST: Waiting for m_ == " + std::to_string(expectedMachineMemoryValue));
        auto futureMemoryUpdated = std::async(std::launch::async, [&]() {
          while (cometListener0.m_ != expectedMachineMemoryValue) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        });
        REQUIRE(futureMemoryUpdated.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);

        // Log the appHash
        GLOGDEBUG("TEST: AppHash is now: " + cometListener0.getAppHashString());

        // Ensure the block and transaction had the intended effect on the machine
        GLOGDEBUG("TEST: Checking m_ == " + std::to_string(expectedMachineMemoryValue));
        REQUIRE(cometListener0.m_ == expectedMachineMemoryValue);
      }

      // Here comet0 will just keep running.
      // Whatever h_ comet0 is in now will be the sync target for comet1, as it will already
      //   have the second batch of test transactions applied to it.
      uint64_t comet1TargetHeight = cometListener0.h_;
      uint64_t comet1TargetMachineMemoryValue = cometListener0.m_;
      Bytes comet1TargetAppHash = cometListener0.appHash_;
      std::string comet1TargetAppHashStr = bytesToString(comet1TargetAppHash);
      GLOGDEBUG(
        "TEST: comet1TargetHeight will be " + std::to_string(comet1TargetHeight) +
        ", comet1TargetMachineMemoryValue will be " + std::to_string(comet1TargetMachineMemoryValue) +
        ", comet1TargetAppHash will be " + comet1TargetAppHashStr
      );

      // Now we switch to testing comet1
      // Start by rigging the cometListener1 to start at the start height and memory value,
      //   as if it had loaded a BDK app state DB/snapshot.
      // NOTE: These will be simply ignored, since cometbft height is 0 (this is a fresh node).
      //       TestMachine will force its h_ to genesis when it is notified of this.
      cometListener1.h_ = comet1StartHeight;
      cometListener1.m_ = comet1StartMachineMemoryValue;
      cometListener1.appHash_ = comet1StartAppHash;

      // Start comet1 at the start height
      GLOGDEBUG("TEST: Starting non-validator (node 1) at comet1Start* values as logged above");
      comet1.start();

      // Wait for comet1 to reach the taget height
      auto futureFinalizeBlock1 = std::async(std::launch::async, [&]() {
        while (cometListener1.h_ <= comet1TargetHeight) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock1.wait_for(std::chrono::seconds(10)) != std::future_status::timeout);
      REQUIRE(cometListener1.h_ > comet1TargetHeight);

      // comet1 must have synced to the target state
      REQUIRE(cometListener1.m_ == comet1TargetMachineMemoryValue);
      REQUIRE(cometListener1.appHash_ == comet1TargetAppHash);

      // Stop both cometbft instances
      GLOGDEBUG("TEST: Stopping both instances...");
      REQUIRE(comet0.getStatus()); // no error reported (must check before stop())
      comet0.stop();
      REQUIRE(comet1.getStatus()); // no error reported (must check before stop())
      comet1.stop();
      GLOGDEBUG("TEST: Stopped both instances");
      REQUIRE(comet0.getState() == CometState::STOPPED);
      REQUIRE(comet1.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Start chain with two validators 0 and 1 (both are required to advance the chain since need 2/3 votes).
    // Change validator set to add validator 2.
    // Change validator set to remove validator 0 (now both 1 and 2 are required to advance the chain, but not 0).
    // Stop validator 0, verify that chain continues advancing normally.
    SECTION("CometValidatorSetTest") {
      GLOGDEBUG("TEST: Constructing three Comet instances");

      // IMPORTANT: Catch2 REQUIRE() isn't thread-safe!
      // Need to sync all the CometListener callbacks doing REQUIRE()s,
      static std::mutex requireMutex;

      // Listener that tracks the validator set
      class TestCometListener : public CometListener {
      public:
        std::atomic<uint64_t> finalizedHeight_ = 0;
        virtual void initChain(
          const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
          const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
        ) override
        {
          appHash.clear();
          GLOGDEBUG("TestCometListener: got initChain");
          // the genesis state has nodes 0 and 1 as validators only
          {
            std::scoped_lock lock(requireMutex);
            REQUIRE(initialValidators.size() == 2);
            REQUIRE(initialValidators[0].publicKey.size() == 33); // Secp256k1 keys are 33 bytes
            REQUIRE(initialValidators[1].publicKey.size() == 33);
          }
          std::string vs0 = base64::encode_into<std::string>(initialValidators[0].publicKey.begin(), initialValidators[0].publicKey.end());
          std::string vs1 = base64::encode_into<std::string>(initialValidators[1].publicKey.begin(), initialValidators[1].publicKey.end());
          // for some reason they can be flipped around (we can't use the order in the vector, although we should be able to get them in order...)
          // so we have to search the validator keys in the whole vector
          bool foundKey0 = vs0 == cometTestKeys[0].pub_key || vs1 == cometTestKeys[0].pub_key;
          bool foundKey1 = vs0 == cometTestKeys[1].pub_key || vs1 == cometTestKeys[1].pub_key;
          {
            std::scoped_lock lock(requireMutex);
            REQUIRE(foundKey0);
            REQUIRE(foundKey1);
          }
        }
        virtual void incomingBlock(
          std::unique_ptr<CometBlock> block, Bytes& appHash,
          std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
        ) override
        {
          GLOGDEBUG("TestCometListener: got incomingBlock " + std::to_string(block->height));
          finalizedHeight_ = block->height;
          appHash.clear();

          // At height == 2, we add node 2, so now the validator set has nodes 0, 1, and 2
          if (block->height == 2) {
            CometValidatorUpdate update;
            update.publicKey = base64::decode_into<Bytes>(cometTestKeys[2].pub_key);
            {
              std::scoped_lock lock(requireMutex);
              REQUIRE(update.publicKey.size() == 33);
            }
            update.power = 10;
            validatorUpdates.push_back(update);
          }

          // At height == 5, we remove node 0, so now the validator set has nodes 1 and 2 only
          if (block->height == 5) {
            CometValidatorUpdate update;
            update.publicKey = base64::decode_into<Bytes>(cometTestKeys[0].pub_key);
            {
              std::scoped_lock lock(requireMutex);
              REQUIRE(update.publicKey.size() == 33);
            }
            update.power = 0;
            validatorUpdates.push_back(update);
          }
        }
      };
      TestCometListener cometListener0;
      TestCometListener cometListener1;
      TestCometListener cometListener2;

      // get free ports to run tests on
      auto ports = generateCometTestPorts(3);

      // Create nodes 0 and 1 as validators, and node 2 as a non-validator (it will be promoted to validator later)
      // The validator/non-validator setup here affects the validator set for genesis; we're free to change the validator
      //   set as we go as the non-validator nodes also get public/private validator keypairs even if those aren't initially
      //   listed in the genesis validator set.
      std::string testDumpPath0 = createTestDumpPath("CometValidatorSetTest_0");
      const Options options0 = SDKTestSuite::getOptionsForTest(testDumpPath0, false, "", ports[0].p2p, ports[0].rpc, 0, 3, ports, 1);
      std::string testDumpPath1 = createTestDumpPath("CometValidatorSetTest_1");
      const Options options1 = SDKTestSuite::getOptionsForTest(testDumpPath1, false, "", ports[1].p2p, ports[1].rpc, 1, 3, ports, 1);
      std::string testDumpPath2 = createTestDumpPath("CometValidatorSetTest_2");
      const Options options2 = SDKTestSuite::getOptionsForTest(testDumpPath2, false, "", ports[2].p2p, ports[2].rpc, 2, 3, ports, 1);

      // Create the three nodes
      Comet comet0(&cometListener0, "Comet0", options0);
      Comet comet1(&cometListener1, "Comet1", options1);
      Comet comet2(&cometListener2, "Comet2", options2);

      // Start all of them
      GLOGDEBUG("TEST: Starting all validators");
      comet0.start();
      comet1.start();
      comet2.start();

      // Wait for block 8 on validator 1
      GLOGDEBUG("TEST: Waiting for node 1 to reach block 8...");
      auto futureFinalizeBlock = std::async(std::launch::async, [&]() {
        while (cometListener1.finalizedHeight_ < 8) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock.wait_for(std::chrono::seconds(60)) != std::future_status::timeout);
      REQUIRE(cometListener1.finalizedHeight_ >= 8);

      // Stop node 0
      GLOGDEBUG("TEST: Stopping node 0 (chain must continue since node0 is no longer a validator)...");
      REQUIRE(comet0.getStatus()); // no error reported (must check before stop())
      comet0.stop();
      REQUIRE(comet0.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Stopped node 0");

      // Wait for block 11 on validator 1
      GLOGDEBUG("TEST: Waiting for node 1 to reach block 11...");
      auto futureFinalizeBlock2 = std::async(std::launch::async, [&]() {
        while (cometListener1.finalizedHeight_ < 11) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });
      REQUIRE(futureFinalizeBlock2.wait_for(std::chrono::seconds(20)) != std::future_status::timeout);
      REQUIRE(cometListener1.finalizedHeight_ >= 11);

      // Stop both remaining cometbft instances
      GLOGDEBUG("TEST: Stopping node 1 and node 2...");
      REQUIRE(comet1.getStatus()); // no error reported (must check before stop())
      comet1.stop();
      REQUIRE(comet2.getStatus()); // no error reported (must check before stop())
      comet2.stop();
      GLOGDEBUG("TEST: Stopped node1 and node 2.");
      REQUIRE(comet1.getState() == CometState::STOPPED);
      REQUIRE(comet2.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // Test Comet RPC call API
    SECTION("CometRPCCallTest") {
      std::string testDumpPath = createTestDumpPath("CometRPCCallTest");

      GLOGDEBUG("TEST: Constructing Comet");

      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();
      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2p_port, rpc_port);

      // Just use the dummy default listener
      CometListener cometListener;
      Comet comet(&cometListener, "", options);

      // Set pause at inspect so we can use RPC calls on inspect
      comet.setPauseState(CometState::INSPECT_RUNNING);
      GLOGDEBUG("TEST: Starting comet...");
      comet.start();
      GLOGDEBUG("TEST: Waiting for cometbft inspect RPC to be up...");
      REQUIRE(comet.waitPauseState(10000) == "");

      // Make an RPC call
      GLOGDEBUG("TEST: Making rpcSyncCall()...");
      json healthResult;
      bool success = comet.rpcSyncCall("header", json::object(), healthResult);
      GLOGDEBUG("TEST: rpcSyncCall() result: " + healthResult.dump());
      REQUIRE(success == true);
      // expect null block header from latest block since the chain is empty
      REQUIRE(healthResult.contains("result"));
      REQUIRE(healthResult["result"].contains("header"));
      REQUIRE(healthResult["result"]["header"].is_null());

      // Don't need to unpause, can just stop
      GLOGDEBUG("TEST: Stopping...");
      REQUIRE(comet.getStatus()); // no error reported (must check before stop())
      comet.stop();
      GLOGDEBUG("TEST: Stopped");
      REQUIRE(comet.getState() == CometState::STOPPED);
      GLOGDEBUG("TEST: Finished");
    }

    // setpriv test. setpriv is not *really* optional -- you must have setpriv in your path
    // to run the tests, otherwise this test will just fail.
    SECTION("CometSetprivTest") {
      // setpriv must be available, if not always then at least for running tests
      boost::filesystem::path setpriv_path = boost::process::search_path("setpriv");
      REQUIRE(!setpriv_path.empty());

      std::string testDumpPath = createTestDumpPath("CometSetprivTest");
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();
      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2p_port, rpc_port);
      CometListener cometListener;
      Comet comet(&cometListener, "", options);

      // Expected test behavior (if tasks take a minimally-reasonable time to complete):
      // < 5s: child process has cometbft inspect server running
      // at 5s: parent process sees RPC port to cometbft inspect is open
      // at 10s: child process terminates itself, making setpriv-wrapped cometbft inspect
      //         terminate itself soon after.
      // at 15s: parent process sees RPC port to cometbft inspect is closed

      // Spawn a disposable child process of the tester with a different PID that will actually call
      // comet.start(), and then the parent tester process will kill that process, which should kill
      // its child process (cometbft inspect) due to its setpriv wrapper.
      pid_t pid = fork();
      // Fork must have succeeded
      REQUIRE(pid != -1);
      if (pid == 0) {
        // Redirect stdout and stderr to /dev/null so we don't get any duplicate
        // Catch2 harness output generated, which is confusing and which we do get
        // if the prctrl() below goes into effect (i.e. we get a SIGTERM)
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull == -1) {
          std::cerr << "ERROR: CometSetprivTest: can't open /dev/null" << std::endl;
          _exit(1); // _exit with underscore guarantees we immediately die
        }
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        close(devnull);
        // This is the tester child process, which wraps setpriv, which wraps cometbft inspect
        // Make sure this child process dies if the parent tester dies first for whatever reason
        // so we don't get dangling processes.
        std::cout << "CometSetprivTest: In child process." << std::endl;
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) == -1) {
          std::cerr << "ERROR: CometSetprivTest: prctl() failed" << std::endl;
          _exit(1); // _exit with underscore guarantees we immediately die
        }
        // Hold the driver at "cometbft inspect" running, which is enough to test
        comet.setPauseState(CometState::INSPECT_RUNNING);
        // Only start the driver in the child process
        comet.start();
        comet.waitPauseState(10000);
        std::cout << "CometSetprivTest: Child process reached CometState::INSPECT_RUNNING" << std::endl;
        std::this_thread::sleep_for(std::chrono::seconds(10));
        std::cout << "CometSetprivTest: Child process forcefully terminating itself" << std::endl;
        // We just kill ourselves after exactly 10 seconds -- we don't receive an
        // external SIGTERM, which is problematic. Instead, which is easier and simpler,
        // we just quit, so we can check that the setpriv mechanism is working.
        // This emulates any kind of failure condition where the BDK node (parent of the
        // cometbft process) dies for whatever reason.
        _exit(0); // _exit with underscore guarantees we immediately die
      }

      // Everything from here on runs in the parent tester process only
      GLOGDEBUG("TEST: Waiting 5s to test RPC port of child with PID = " + std::to_string(pid));

      // Give the child time to run prctrl() and then actually start cometbft inspect
      std::this_thread::sleep_for(std::chrono::seconds(5));

      // try to connect to the cometbft inspect RPC port. this should succeed, meaning that
      // starting cometbft inspect actually worked in the first place.
      GLOGDEBUG("TEST: Testing RPC port (must be open)");
      try {
        boost::asio::io_context io_context;
        boost::asio::ip::tcp::socket socket(io_context);
        boost::asio::ip::tcp::endpoint endpoint(boost::asio::ip::make_address("127.0.0.1"), rpc_port);
        socket.connect(endpoint);
        GLOGDEBUG("TEST: cometbft inspect RPC port is open as expected: " + std::to_string(rpc_port));
        socket.close();
      } catch (const std::exception& e) {
        FAIL("TEST: ERROR, failed to connect to RPC port when it should be open: " + std::to_string(rpc_port) + ": " + std::string(e.what()));
      }

      // Give the child time to decide to terminate on its own, and time for
      // the setpriv wrapper to detect that its parent process has died, so
      // it sends SIGTERM to cometbft inspect, which then closes the RPC port.
      GLOGDEBUG("TEST: Waiting another 10s to test RPC port of child with PID = " + std::to_string(pid));
      std::this_thread::sleep_for(std::chrono::seconds(10));

      // try to connect to the cometbft inspect RPC port. this should fail,
      // which is enough for us to conclude that the cometbft inspect process is dead.
      GLOGDEBUG("TEST: Testing RPC port (must be closed)");
      try {
        boost::asio::io_context io_context;
        boost::asio::ip::tcp::socket socket(io_context);
        boost::asio::ip::tcp::endpoint endpoint(boost::asio::ip::make_address("127.0.0.1"), rpc_port);
        socket.connect(endpoint);
        FAIL("TEST: ERROR: connection to cometbft inspect RPC port succeeded, but port should be closed: " + std::to_string(rpc_port));
        socket.close();
      } catch (const std::exception& e) {
        GLOGDEBUG("TEST: SUCCESS, failed to connect to cometbft inspect RPC port, which was expected: " + std::string(e.what()));
      }
    }
  }

  // Regression oracle for numeric type preservation in the JSON -> config.toml merge.
  // The single unique tag is used as the exact Catch2 filter for the focused check.
  TEST_CASE("Comet config.toml numeric override type preservation", "[comet-config-numeric]") {
    std::string testDumpPath = createTestDumpPath("CometConfigNumericOverride");
    const int p2pPort = SDKTestSuite::getTestPort();
    const int rpcPort = SDKTestSuite::getTestPort();
    const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2pPort, rpcPort);
    const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";

    auto readFile = [](const std::string& path) {
      std::ifstream in(path, std::ios::binary);
      std::ostringstream out;
      out << in.rdbuf();
      return out.str();
    };

    // Phase 1: supported overrides keep their JSON scalar types in the emitted TOML.
    const json goodOverrides = json::parse(R"JSON({
      "p2p": { "max_num_inbound_peers": 42 },
      "consensus": { "timeout_commit": 2 },
      "rpc": { "timeout_broadcast_tx_commit": 5 },
      "moniker": "bdk-config-numeric-probe",
      "bdk_probe_int": 9007199254740993,
      "bdk_probe_float": 1.25,
      "bdk_probe_bool": true
    })JSON");

    {
      CometListener listener;
      Comet comet(&listener, "", options, goodOverrides);
      comet.setPauseState(CometState::CONFIGURED);
      REQUIRE(comet.start());
      REQUIRE(comet.waitPauseState(20000) == "");
      REQUIRE(comet.getState() == CometState::CONFIGURED);
      REQUIRE(std::filesystem::exists(configTomlPath));

      const std::string emittedText = readFile(configTomlPath);
      REQUIRE(emittedText.find("9007199254740993") != std::string::npos);

      toml::table emitted = toml::parse_file(configTomlPath);
      toml::table& p2pTable = *emitted["p2p"].as_table();
      REQUIRE(p2pTable["max_num_inbound_peers"].is_integer());
      REQUIRE(p2pTable["max_num_inbound_peers"].value<int64_t>() == 42);
      toml::table& consensusTable = *emitted["consensus"].as_table();
      REQUIRE(consensusTable["timeout_commit"].is_string());
      REQUIRE(consensusTable["timeout_commit"].value<std::string>() == "2s");
      toml::table& rpcTable = *emitted["rpc"].as_table();
      REQUIRE(rpcTable["timeout_broadcast_tx_commit"].is_string());
      REQUIRE(rpcTable["timeout_broadcast_tx_commit"].value<std::string>() == "5s");
      REQUIRE(emitted["moniker"].is_string());
      REQUIRE(emitted["moniker"].value<std::string>() == "bdk-config-numeric-probe");
      REQUIRE(emitted["bdk_probe_int"].is_integer());
      REQUIRE(emitted["bdk_probe_int"].value<int64_t>() == 9007199254740993LL);
      REQUIRE(emitted["bdk_probe_float"].is_floating_point());
      REQUIRE(emitted["bdk_probe_float"].value<double>() == 1.25);
      REQUIRE(emitted["bdk_probe_bool"].is_boolean());
      REQUIRE(emitted["bdk_probe_bool"].value<bool>() == true);

      REQUIRE(comet.getStatus());
      comet.stop();
      REQUIRE(comet.getState() == CometState::STOPPED);
    }

    const std::string baselineToml = readFile(configTomlPath);
    REQUIRE(!baselineToml.empty());

    // Each negative case snapshots config.toml immediately before its own attempt,
    // so the byte comparison proves that this specific failed run did not replace
    // the file (a prior successful run may already have rewritten it once).
    auto expectConfigRejection = [&](const json& overrides) {
      const std::string before = readFile(configTomlPath);
      CometListener listener;
      Comet comet(&listener, "", options, overrides);
      comet.setPauseState(CometState::CONFIGURED);
      REQUIRE(comet.start());
      REQUIRE(comet.waitPauseState(20000) != "");
      REQUIRE(comet.getState() != CometState::CONFIGURED);
      REQUIRE(comet.getErrorCode() == CometError::CONFIG);
      comet.stop();
      REQUIRE(readFile(configTomlPath) == before);
    };

    // Phase 2: an out-of-range unsigned override fails with CONFIG before the
    // existing config.toml is replaced (the file must stay byte-identical).
    expectConfigRejection(json::parse(R"JSON({
      "p2p": { "max_num_inbound_peers": 18446744073709551615 }
    })JSON"));

    // Phase 3: a numeric override of a real non-duration string key is rejected
    // before the write instead of silently changing its TOML type.
    expectConfigRejection(json::parse(R"JSON({
      "moniker": 7
    })JSON"));

    // Phase 4: restarting the same temporary home with the same operator-supplied
    // overrides must not migrate or otherwise change the persisted configuration
    // values or types. BDK's options are authoritative on every start, so a real
    // restart with unchanged options re-supplies the same overrides; an empty
    // override set would instead legitimately re-apply the sdktestsuite default
    // consensus.timeout_commit="0s" from tests/sdktestsuite.cpp.
    // (A rewrite through toml++ may legitimately re-render comments/formatting, so
    // this compares the parsed semantics and exact numeric tokens, not raw bytes.)
    {
      CometListener listener;
      Comet comet(&listener, "", options, goodOverrides);
      comet.setPauseState(CometState::CONFIGURED);
      REQUIRE(comet.start());
      REQUIRE(comet.waitPauseState(20000) == "");
      REQUIRE(comet.getState() == CometState::CONFIGURED);
      comet.stop();
      REQUIRE(comet.getState() == CometState::STOPPED);
    }
    const std::string postRestartToml = readFile(configTomlPath);
    REQUIRE(postRestartToml.find("9007199254740993") != std::string::npos);
    {
      toml::table restarted = toml::parse_file(configTomlPath);
      // Whole-file semantic comparison against the pre-restart configuration: no
      // key was added, removed or re-typed by the restart.
      REQUIRE(restarted == toml::parse(baselineToml));
      toml::table& restartedP2P = *restarted["p2p"].as_table();
      REQUIRE(restartedP2P["max_num_inbound_peers"].is_integer());
      REQUIRE(restartedP2P["max_num_inbound_peers"].value<int64_t>() == 42);
      toml::table& restartedConsensus = *restarted["consensus"].as_table();
      REQUIRE(restartedConsensus["timeout_commit"].is_string());
      REQUIRE(restartedConsensus["timeout_commit"].value<std::string>() == "2s");
      toml::table& restartedRpc = *restarted["rpc"].as_table();
      REQUIRE(restartedRpc["timeout_broadcast_tx_commit"].is_string());
      REQUIRE(restartedRpc["timeout_broadcast_tx_commit"].value<std::string>() == "5s");
      REQUIRE(restarted["moniker"].is_string());
      REQUIRE(restarted["moniker"].value<std::string>() == "bdk-config-numeric-probe");
      REQUIRE(restarted["bdk_probe_int"].is_integer());
      REQUIRE(restarted["bdk_probe_int"].value<int64_t>() == 9007199254740993LL);
      REQUIRE(restarted["bdk_probe_float"].is_floating_point());
      REQUIRE(restarted["bdk_probe_float"].value<double>() == 1.25);
      REQUIRE(restarted["bdk_probe_bool"].is_boolean());
      REQUIRE(restarted["bdk_probe_bool"].value<bool>() == true);
    }

    // Phase 5: a fractional override of an existing integer-typed key must fail
    // explicitly before the write rather than silently becoming a TOML float.
    expectConfigRejection(json::parse(R"JSON({
      "p2p": { "max_num_inbound_peers": 42.5 }
    })JSON"));

    // Phase 6: an integer override of an existing floating-typed key must fail
    // explicitly before the write rather than silently becoming a TOML integer.
    expectConfigRejection(json::parse(R"JSON({
      "bdk_probe_float": 7
    })JSON"));

    // Phase 7: a numeric override of an existing boolean key must fail explicitly
    // before the write rather than silently changing its TOML type.
    expectConfigRejection(json::parse(R"JSON({
      "bdk_probe_bool": 1
    })JSON"));
  }

  // Regression oracle for the duration-key identity rule: acceptance of an
  // integer override of an existing TOML string is decided by the key's identity,
  // not by whether the persisted value happens to parse as a duration literal.
  // The single unique tag is used as the exact Catch2 filter for this check.
  TEST_CASE("Comet config.toml duration override requires duration key identity", "[comet-config-numeric-duration-key]") {
    std::string testDumpPath = createTestDumpPath("CometConfigNumericDurationKey");
    const int p2pPort = SDKTestSuite::getTestPort();
    const int rpcPort = SDKTestSuite::getTestPort();
    const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2pPort, rpcPort);
    const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";

    auto readFile = [](const std::string& path) {
      std::ifstream in(path, std::ios::binary);
      std::ostringstream out;
      out << in.rdbuf();
      return out.str();
    };

    // Phase 1: persist a duration-like value on a real non-duration string key.
    {
      CometListener listener;
      Comet comet(&listener, "", options, json::parse(R"JSON({"moniker": "2s"})JSON"));
      comet.setPauseState(CometState::CONFIGURED);
      REQUIRE(comet.start());
      REQUIRE(comet.waitPauseState(20000) == "");
      REQUIRE(comet.getState() == CometState::CONFIGURED);
      toml::table emitted = toml::parse_file(configTomlPath);
      REQUIRE(emitted["moniker"].is_string());
      REQUIRE(emitted["moniker"].value<std::string>() == "2s");
      comet.stop();
      REQUIRE(comet.getState() == CometState::STOPPED);
    }

    // Phase 2: an integer override of that now-duration-like non-duration string
    // key must fail with CometError::CONFIG and leave config.toml byte-identical.
    // The previous value-syntax heuristic silently rewrote this to moniker = "7s".
    {
      const std::string before = readFile(configTomlPath);
      // toml++'s default formatter may serialize a simple string as a literal
      // single-quoted string (for example moniker = '2s'), so assert the
      // persisted value semantically rather than by raw double-quote text.
      toml::table beforeToml = toml::parse_file(configTomlPath);
      REQUIRE(beforeToml["moniker"].is_string());
      REQUIRE(beforeToml["moniker"].value<std::string>() == "2s");
      CometListener listener;
      Comet comet(&listener, "", options, json::parse(R"JSON({"moniker": 7})JSON"));
      comet.setPauseState(CometState::CONFIGURED);
      REQUIRE(comet.start());
      REQUIRE(comet.waitPauseState(20000) != "");
      REQUIRE(comet.getState() != CometState::CONFIGURED);
      REQUIRE(comet.getErrorCode() == CometError::CONFIG);
      comet.stop();
      REQUIRE(readFile(configTomlPath) == before);
    }

    // Phase 3: positive control. A real CometBFT duration key still accepts an
    // integer override and emits the vendor-native "<integer>s" string.
    {
      CometListener listener;
      Comet comet(&listener, "", options, json::parse(R"JSON({"consensus": {"peer_gossip_sleep_duration": 2}})JSON"));
      comet.setPauseState(CometState::CONFIGURED);
      REQUIRE(comet.start());
      REQUIRE(comet.waitPauseState(20000) == "");
      REQUIRE(comet.getState() == CometState::CONFIGURED);
      toml::table emitted = toml::parse_file(configTomlPath);
      toml::table& consensusTable = *emitted["consensus"].as_table();
      REQUIRE(consensusTable["peer_gossip_sleep_duration"].is_string());
      REQUIRE(consensusTable["peer_gossip_sleep_duration"].value<std::string>() == "2s");
      comet.stop();
      REQUIRE(comet.getState() == CometState::STOPPED);
    }
  }

  inline uint64_t configNumericNowMs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
  }

  // Recursively list the regular files under `root` as sorted paths relative to
  // `root`. `includePath` lets a caller exclude volatile files whose content or
  // presence legitimately changes while the node is running.
  inline std::vector<std::string> configNumericListTree(
    const std::string& root, const std::function<bool(const std::string&)>& includePath
  ) {
    std::vector<std::string> paths;
    if (!std::filesystem::exists(root)) return paths;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
      if (!entry.is_regular_file()) continue;
      const std::string relative = std::filesystem::relative(entry.path(), root).generic_string();
      if (includePath(relative)) paths.push_back(relative);
    }
    std::sort(paths.begin(), paths.end());
    return paths;
  }

  // Sorted names of the entries directly under `<cometHome>/data`. LevelDB and
  // WAL internals change file names/content as the node runs, so only the
  // top-level data artifacts are compared across a restart.
  inline std::vector<std::string> configNumericListDataEntries(const std::string& cometHome) {
    std::vector<std::string> names;
    const std::string dataPath = cometHome + "/data";
    if (!std::filesystem::exists(dataPath)) return names;
    for (const auto& entry : std::filesystem::directory_iterator(dataPath)) {
      names.push_back(entry.path().filename().generic_string());
    }
    std::sort(names.begin(), names.end());
    return names;
  }

  // Independent pinned-node acceptance run. The emitted config.toml from the
  // numeric overrides is handed to the real pinned cometbft-bdk
  // 0.38.19-keccak256 binary, so this proves vendor decoding of the real
  // integer/duration fields rather than only BDK's TOML rendering.
  TEST_CASE("Comet config.toml numeric overrides accepted by pinned node", "[comet-config-numeric-pinned]") {
    std::string testDumpPath = createTestDumpPath("CometConfigNumericPinned");
    const int p2pPort = SDKTestSuite::getTestPort();
    const int rpcPort = SDKTestSuite::getTestPort();
    const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2pPort, rpcPort);
    const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";
    const std::string genesisPath = options.getRootPath() + "/comet/config/genesis.json";

    auto readFile = [](const std::string& path) {
      std::ifstream in(path, std::ios::binary);
      std::ostringstream out;
      out << in.rdbuf();
      return out.str();
    };

    class BlockListener : public CometListener {
      public:
        std::atomic<bool> gotInitChain{false};
        std::atomic<uint64_t> height{0};
        std::atomic<uint64_t> blockCount{0};
        std::atomic<uint64_t> firstBlockMs{0};
        std::atomic<uint64_t> thirdBlockMs{0};
        void initChain(
          const uint64_t, const std::string&, const Bytes&, const uint64_t,
          const std::vector<CometValidatorUpdate>&, Bytes& appHash
        ) override {
          appHash.clear();
          gotInitChain = true;
        }
        void incomingBlock(
          std::unique_ptr<CometBlock> block, Bytes& appHash,
          std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>&
        ) override {
          appHash.clear();
          txResults.resize(block->txs.size());
          const uint64_t count = blockCount.fetch_add(1) + 1;
          if (count == 1) firstBlockMs = configNumericNowMs();
          if (count == 3) thirdBlockMs = configNumericNowMs();
          height = block->height;
        }
    };

    // Only real CometBFT fields here: the pinned binary must decode every one.
    const json pinnedOverrides = json::parse(R"JSON({
      "p2p": { "max_num_inbound_peers": 42, "pex": false },
      "consensus": { "timeout_commit": 2 },
      "rpc": { "timeout_broadcast_tx_commit": 5 },
      "mempool": { "recheck": false },
      "moniker": "bdk-config-numeric-pinned"
    })JSON");

    BlockListener listener;
    Comet comet(&listener, "", options, pinnedOverrides);

    auto waitFor = [](auto predicate, int timeoutSecs) {
      const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSecs);
      while (!predicate() && std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      return predicate();
    };

    comet.start();
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);

    // The pinned binary has to accept the emitted real-field types before it can
    // reach InitChain and finalize blocks.
    comet.setPauseState(CometState::STARTED_ABCI);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::TESTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");

    REQUIRE(waitFor([&]() { return listener.gotInitChain.load(); }, 30));
    REQUIRE(waitFor([&]() { return listener.blockCount.load() >= 3; }, 90));
    REQUIRE(listener.height.load() >= 3);

    // consensus.timeout_commit=2 must be decoded as two seconds, not two
    // nanoseconds; two committed-block intervals therefore span seconds.
    const uint64_t firstMs = listener.firstBlockMs.load();
    const uint64_t thirdMs = listener.thirdBlockMs.load();
    REQUIRE(thirdMs > firstMs);
    const uint64_t twoBlockIntervalMs = thirdMs - firstMs;
    REQUIRE(twoBlockIntervalMs >= 1500);
    REQUIRE(twoBlockIntervalMs <= 20000);

    REQUIRE(comet.getStatus());
    const std::string firstConfig = readFile(configTomlPath);
    const std::string firstGenesis = readFile(genesisPath);
    const uint64_t heightBeforeRestart = listener.height.load();

    // Snapshot the temporary home before the second start. Volatile database/WAL
    // bytes legitimately change as the chain advances, so the comparison covers
    // the durable file layout (every relative path, so an unintended migration
    // that adds or removes files is detected) plus the bytes of every
    // non-volatile file.
    const std::string cometHome = options.getRootPath() + "/comet";
    const auto isDataPath = [](const std::string& relative) {
      return relative.rfind("data/", 0) == 0;
    };
    // addrbook.json is volatile P2P peer bookkeeping, not replay-relevant
    // configuration or consensus state: the pinned node assigns a fresh random
    // address-book ID on startup and rewrites the file on shutdown, so its bytes
    // legitimately differ across a restart of the same home. It is therefore
    // excluded from both the layout and byte comparisons below; every other
    // non-data file (config.toml, genesis.json, node_key.json,
    // priv_validator_key.json, ...) is still required to be byte-identical.
    const auto isVolatilePeerBook = [](const std::string& relative) {
      return relative == "config/addrbook.json";
    };
    const std::vector<std::string> homeLayoutBefore =
      configNumericListTree(cometHome, [&](const std::string& relative) {
        return !isDataPath(relative) && !isVolatilePeerBook(relative);
      });
    const std::vector<std::string> dataEntriesBefore = configNumericListDataEntries(cometHome);
    std::map<std::string, std::string> durableHomeBefore;
    for (const std::string& relative : homeLayoutBefore) {
      durableHomeBefore[relative] = readFile(cometHome + "/" + relative);
    }
    REQUIRE(!homeLayoutBefore.empty());
    REQUIRE(!durableHomeBefore.empty());
    REQUIRE(!dataEntriesBefore.empty());

    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);

    // Restart the same temporary home with the same operator overrides. The
    // persisted configuration must not migrate and chain state must resume and
    // keep advancing from the height reached before the stop.
    comet.setPauseState(CometState::RUNNING);
    comet.start();
    REQUIRE(comet.waitPauseState(90000) == "");
    REQUIRE(waitFor([&]() { return listener.height.load() > heightBeforeRestart; }, 90));
    REQUIRE(listener.height.load() > heightBeforeRestart);
    REQUIRE(comet.getStatus());
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);

    REQUIRE(readFile(configTomlPath) == firstConfig);
    REQUIRE(readFile(genesisPath) == firstGenesis);

    // No unintended configuration/state migration on restart: the durable file
    // layout and every non-volatile file are byte-identical, while the height
    // above shows the chain resumed rather than restarting from a migrated state.
    const std::vector<std::string> homeLayoutAfter =
      configNumericListTree(cometHome, [&](const std::string& relative) {
        return !isDataPath(relative) && !isVolatilePeerBook(relative);
      });
    REQUIRE(homeLayoutAfter == homeLayoutBefore);
    REQUIRE(configNumericListDataEntries(cometHome) == dataEntriesBefore);
    for (const auto& [relative, content] : durableHomeBefore) {
      REQUIRE(readFile(cometHome + "/" + relative) == content);
    }
  }

  // Negative pinned-node oracle. BDK's own merge validation is covered by the
  // socket-free case; here a deliberately mistyped real CometBFT field is
  // injected after BDK's config.toml rewrite (at the CONFIGURED pause) so the
  // pinned binary itself must reject the file. If the vendor silently accepted
  // the mistyped value the worker would reach STARTED_ABCI and this oracle fails.
  TEST_CASE("Pinned CometBFT rejects mistyped real config field", "[comet-config-numeric-pinned-negative]") {
    std::string testDumpPath = createTestDumpPath("CometConfigNumericPinnedNegative");
    const int p2pPort = SDKTestSuite::getTestPort();
    const int rpcPort = SDKTestSuite::getTestPort();
    const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2pPort, rpcPort);
    const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";

    CometListener listener;
    Comet comet(&listener, "", options, json::parse(R"JSON({
      "p2p": { "max_num_inbound_peers": 42 }
    })JSON"));
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);
    REQUIRE(std::filesystem::exists(configTomlPath));

    {
      toml::table tampered = toml::parse_file(configTomlPath);
      toml::table* p2pTable = tampered["p2p"].as_table();
      REQUIRE(p2pTable != nullptr);
      p2pTable->insert_or_assign("max_num_inbound_peers", toml::value(std::string("not-an-integer")));
      std::ofstream out(configTomlPath, std::ios::binary | std::ios::trunc);
      REQUIRE(out.is_open());
      out << tampered;
      out.close();
      REQUIRE(!out.fail());
    }

    comet.setPauseState(CometState::STARTED_ABCI);
    REQUIRE(comet.waitPauseState(30000) != "");
    REQUIRE(comet.getState() != CometState::STARTED_ABCI);
    comet.stop();
  }

  // Behavioral regression oracle for secret redaction in CometBFT startup logs.
  // Disposable unique sentinels are injected into the node key, validator key
  // and config.toml. The unpatched baseline logs them at INFO/TRACE, while the
  // fixed build must never emit them into active or rotated bdk.log files.
  TEST_CASE("CometBFT config and key values stay out of logs", "[comet-config-secret-logging]") {
    const std::string testDumpPath = createTestDumpPath("CometConfigSecretLogging");
    const int p2pPort = SDKTestSuite::getTestPort();
    const int rpcPort = SDKTestSuite::getTestPort();

    const std::string uniqueSuffix =
      std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    const std::string nodeKeySentinel = "BDK_SECRET_NODE_KEY_" + uniqueSuffix;
    const std::string validatorKeySentinel = "BDK_SECRET_VALIDATOR_KEY_" + uniqueSuffix;
    const std::string configSentinel = "BDK_SECRET_CONFIG_" + uniqueSuffix;

    const Options options = SDKTestSuite::getOptionsForTest(
      testDumpPath, false, "", p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
      nodeKeySentinel, validatorKeySentinel
    );

    const std::string nodeKeyPath = options.getRootPath() + "/comet/config/node_key.json";
    const std::string privValidatorKeyPath =
      options.getRootPath() + "/comet/config/priv_validator_key.json";
    const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";

    auto readFile = [](const std::string& path) {
      std::ifstream in(path, std::ios::binary);
      std::ostringstream out;
      out << in.rdbuf();
      return out.str();
    };

    auto allLogText = [&]() {
      std::string text;
      std::error_code ec;
      for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::current_path(), ec)) {
        if (!entry.is_regular_file()) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind("bdk.log", 0) != 0) continue;
        text += readFile(entry.path().string());
        text += "\n";
      }
      return text;
    };

    auto waitForLog = [&](const std::string& marker, int timeoutSecs) {
      for (int i = 0; i < timeoutSecs * 20; ++i) {
        if (allLogText().find(marker) != std::string::npos) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      return false;
    };

    const LogType previousLevel = Logger::getLogLevel();
    Logger::setLogLevel(LogType::XTRACE);
    Logger::setLogLineLimit(40);
    Logger::setLogFileLimit(0);

    const json overrides = json::parse(std::string("{\"moniker\":\"") + configSentinel + "\"}");

    {
      // Success path at the CONFIGURED pause: the files must receive the
      // sentinel values, and startup logging must not.
      CometListener listener;
      Comet comet(&listener, "", options, overrides);
      comet.setPauseState(CometState::CONFIGURED);
      REQUIRE(comet.start());
      REQUIRE(comet.waitPauseState(20000) == "");
      REQUIRE(comet.getState() == CometState::CONFIGURED);
      REQUIRE(readFile(nodeKeyPath).find(nodeKeySentinel) != std::string::npos);
      REQUIRE(readFile(privValidatorKeyPath).find(validatorKeySentinel) != std::string::npos);
      REQUIRE(readFile(configTomlPath).find(configSentinel) != std::string::npos);
      REQUIRE(waitForLog("Validator public key: ", 20));
      comet.stop();
      REQUIRE(comet.getState() == CometState::STOPPED);
    }

    {
      // Restart path: the same home and overrides are exercised again.
      CometListener listener;
      Comet comet(&listener, "", options, overrides);
      comet.setPauseState(CometState::CONFIGURED);
      REQUIRE(comet.start());
      REQUIRE(comet.waitPauseState(20000) == "");
      REQUIRE(comet.getState() == CometState::CONFIGURED);
      comet.stop();
      REQUIRE(comet.getState() == CometState::STOPPED);
    }

    {
      // Failure path: BDK logs the supplied options before rejecting the
      // oversized numeric override with CometError::CONFIG.
      CometListener listener;
      Comet comet(&listener, "", options, json::parse(
        std::string("{\"moniker\":\"") + configSentinel +
        "\",\"p2p\":{\"max_num_inbound_peers\":18446744073709551615}}"
      ));
      comet.setPauseState(CometState::CONFIGURED);
      REQUIRE(comet.start());
      REQUIRE(comet.waitPauseState(20000) != "");
      REQUIRE(comet.getState() != CometState::CONFIGURED);
      REQUIRE(comet.getErrorCode() == CometError::CONFIG);
      comet.stop();
    }

    // Flush barrier: the logger queue is asynchronous, so wait for a unique
    // nonsecret marker before scanning every active/rotated log file.
    const std::string scanMarker = "BDK_SECRET_LOG_SCAN_COMPLETE_" + uniqueSuffix;
    GLOGINFO(std::string(scanMarker));
    REQUIRE(waitForLog(scanMarker, 20));

    const std::string logs = allLogText();
    REQUIRE(!logs.empty());
    // The baseline build logs all three sentinels; the fixed build must not.
    // Evaluate each category independently (CHECK, not REQUIRE) so a leaking
    // baseline reports every sentinel it emits instead of stopping at the first.
    CHECK(logs.find(nodeKeySentinel) == std::string::npos);
    CHECK(logs.find(validatorKeySentinel) == std::string::npos);
    CHECK(logs.find(configSentinel) == std::string::npos);

    Logger::setLogLevel(previousLevel);
    Logger::setLogLineLimit(500000);
    Logger::setLogFileLimit(0);
  }
}

// ---------------------------------------------------------------------------
// Regression coverage for the forced [storage] / [rpc] sub-table handling.
//
// A user-editable CometBFT config.toml may omit a sub-table entirely, or may
// contain a non-table value under that key (e.g. `storage = "scalar"`). The
// driver always forces storage.discard_abci_responses and rpc.max_body_bytes.
// Those forced writes must create a missing table and must reject a non-table
// value with a bounded CometError::CONFIG failure -- never a null-pointer
// dereference. A disposable child isolates warm-up and configure failures,
// including fatal signals, from the parent test process.
// ---------------------------------------------------------------------------
TEST_CASE("Comet forced tables configuration worker", "[.comet-forced-tables-worker]") {
  Logger::setEchoToCout(true);
  const json request = json::parse(std::cin);
  const bool pauseAtConfigured = request.at("pause_at_configured").get<bool>();

  Options base = SDKTestSuite::getOptionsForTest(
    request.at("root").get<std::string>(), false, "",
    request.at("p2p_port").get<int>(), request.at("rpc_port").get<int>(),
    0, 1, {}, 0, 1000, "1s", "0s", -1, request.at("extra_config_toml"));
  // The options helper always sets rpc for the listen address. Inject the
  // scalar after building an otherwise valid option set.
  auto makeOptions = [&] {
    if (!request.at("rpc_scalar").get<bool>()) return base;
    json cometBft = base.getCometBFT();
    cometBft["config.toml"]["rpc"] = "scalar";
    return Options(
      base.getRootPath(), base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
      base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(),
      base.getEventBlockCap(), base.getEventLogCap(), base.getStateDumpTrigger(),
      base.getIndexingMode(), cometBft);
  };
  const Options options = makeOptions();
  CometListener listener;
  Comet comet(&listener, "", options);
  comet.setPauseState(CometState::CONFIGURED);
  REQUIRE(comet.start());
  const std::string pauseError = comet.waitPauseState(20000);
  CAPTURE(pauseError);
  if (pauseAtConfigured) {
    REQUIRE(pauseError.empty());
    REQUIRE(comet.getState() == CometState::CONFIGURED);
  } else {
    REQUIRE_FALSE(pauseError.empty());
    REQUIRE(pauseError != "TIMEOUT");
    REQUIRE(comet.getErrorCode() == CometError::CONFIG);
  }
  REQUIRE(comet.stop());
}

TEST_CASE("Comet config forced tables", "[comet-config-forced-tables]") {
  auto createTestDumpPath = SDKTestSuite::createTestDumpPath;

  // Scope every disposable Comet home to this process. The dump root is the
  // fixed "testdump/<name>" path and createTestDumpPath deletes/recreates it,
  // so two jobs running this filter in parallel in the same checkout can
  // delete or rewrite one another's config.toml between the on-disk mutation
  // and the child start. That race made the on-disk rpc scalar section report
  // "no throw and no CONFIG" (child exit 4) in the sanitizer build while the
  // release build passed. The pid suffix keeps the oracle's mutated file
  // authoritative for its own child.
  const std::string processSuffix = "-p" + std::to_string(static_cast<long long>(getpid()));
  auto uniqueDumpPath = [&](const std::string& name) {
    return createTestDumpPath(name + processSuffix);
  };

  auto configTomlPathFor = [](const std::string& rootPath) {
    return rootPath + "/comet/config/config.toml";
  };

  auto readWholeFile = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream contents;
    contents << in.rdbuf();
    return contents.str();
  };

  auto writeWholeFile = [](const std::string& path, const std::string& contents) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << contents;
    out.close();
  };

  // Remove a top-level TOML table (header plus body) from a serialized config.
  auto stripTable = [](const std::string& contents, const std::string& tableName) {
    const std::string header = "[" + tableName + "]";
    size_t pos = contents.find(header);
    if (pos == std::string::npos) return contents;
    size_t lineStart = contents.rfind('\n', pos);
    lineStart = (lineStart == std::string::npos) ? 0 : lineStart + 1;
    size_t nextHeader = contents.find("\n[", pos);
    if (nextHeader == std::string::npos) return contents.substr(0, lineStart);
    return contents.substr(0, lineStart) + contents.substr(nextHeader + 1);
  };

  // Insert a top-level scalar before the first table header.
  auto prependScalar = [](const std::string& contents, const std::string& key) {
    return key + " = \"scalar\"\n" + contents;
  };

  struct ForcedTablesListener : public CometListener {
    std::atomic<bool> gotInitChain{false};
    std::atomic<uint64_t> finalizedHeight{0};
    void initChain(
      const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
      const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
    ) override
    {
      appHash.clear();
      gotInitChain = true;
    }
    void incomingBlock(
      std::unique_ptr<CometBlock> block, Bytes& appHash,
      std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
    ) override
    {
      finalizedHeight = block->height;
      appHash.clear();
      txResults.resize(block->txs.size());
    }
  };

  // Exact content hash of a file, used to prove that a rejected config was not
  // rewritten and that key material survives a start/restart cycle unchanged.
  auto fileSha256 = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream contents;
    contents << in.rdbuf();
    const std::string data = contents.str();
    const Bytes bytes(data.begin(), data.end());
    return Utils::sha256(bytes).hex(false, false).get();
  };

  auto readTail = [](const std::string& path, size_t maxBytes) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream contents;
    contents << in.rdbuf();
    const std::string all = contents.str();
    return all.size() <= maxBytes ? all : all.substr(all.size() - maxBytes);
  };

  auto appendEvidence = [](const std::string& rootPath, const std::string& line) {
    std::ofstream out(rootPath + "/forced-tables-evidence.jsonl", std::ios::app);
    out << line << "\n";
  };

  // Run one Comet instance in a disposable child process.
  //  - pauseAtConfigured == false: the child expects configure to fail with
  //    CometError::CONFIG (exit 0 only in that case).
  //  - pauseAtConfigured == true: the child expects to reach the CONFIGURED
  //    pause (exit 0 only in that case).
  // Exec a fresh test process so the child's C++ code and logger are independent
  // of the full suite's threads and their locks. Close the parent's descriptors
  // before exec so the child cannot write into the parent reporter's stream.
  int childRun = 0;
  auto runChild = [&](const std::string& rootPath, int p2pPort, int rpcPort, const json& extraConfigToml,
                      bool pauseAtConfigured, bool rpcScalarInOptionsJson = false) {
    const std::string logPath = rootPath + "/forced-tables-child.log";
    const std::string requestPath = rootPath + "/forced-tables-request-" + std::to_string(++childRun) + ".json";
    {
      std::ofstream request(requestPath);
      request << json{
        {"root", rootPath}, {"p2p_port", p2pPort}, {"rpc_port", rpcPort},
        {"extra_config_toml", extraConfigToml}, {"pause_at_configured", pauseAtConfigured},
        {"rpc_scalar", rpcScalarInOptionsJson}
      }.dump();
      request.close();
      REQUIRE(request.good());
    }

    entry_test::SpawnOptions spawn;
    REQUIRE(posix_spawn_file_actions_addopen(&spawn.files, STDIN_FILENO, requestPath.c_str(), O_RDONLY, 0) == 0);
    REQUIRE(posix_spawn_file_actions_addopen(&spawn.files, STDOUT_FILENO, logPath.c_str(),
                                           O_WRONLY | O_CREAT | O_APPEND, 0644) == 0);
    REQUIRE(posix_spawn_file_actions_adddup2(&spawn.files, STDOUT_FILENO, STDERR_FILENO) == 0);
    REQUIRE(posix_spawn_file_actions_addclosefrom_np(&spawn.files, STDERR_FILENO + 1) == 0);
    REQUIRE(posix_spawnattr_setpgroup(&spawn.attributes, 0) == 0);
    REQUIRE(posix_spawnattr_setflags(&spawn.attributes, POSIX_SPAWN_SETPGROUP) == 0);
    auto executable = std::filesystem::read_symlink("/proc/self/exe").string();
    char selection[] = "[.comet-forced-tables-worker]~[pebble]";
    char optionsSeparator[] = "--";
    char logLimit[] = "--loglinelimit=0";
    char* argv[] = {executable.data(), selection, optionsSeparator, logLimit, nullptr};
    pid_t pid = -1;
    REQUIRE(posix_spawn(&pid, executable.c_str(), &spawn.files, &spawn.attributes, argv, environ) == 0);

    // Allow bounded process startup and cleanup in addition to the worker's
    // unchanged 20-second CONFIGURED deadline.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(35);
    siginfo_t observed{};
    int waitError = 0;
    while (std::chrono::steady_clock::now() < deadline) {
      if (waitid(P_PID, pid, &observed, WEXITED | WNOHANG | WNOWAIT) == 0) {
        if (observed.si_pid == pid) break;
      } else if (errno != EINTR) {
        waitError = errno;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const bool timedOut = waitError == 0 && observed.si_pid != pid;
    // Keep the PID reserved until cleanup has signaled the owned process group.
    if (waitError != ECHILD) ::kill(-pid, SIGKILL);
    int status = 0;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    const bool exited = waited == pid && WIFEXITED(status);
    const bool signaled = waited == pid && WIFSIGNALED(status);
    const int exitCode = exited ? WEXITSTATUS(status) : -1;
    const int termSignal = signaled ? WTERMSIG(status) : 0;
    const std::string configPath = configTomlPathFor(rootPath);
    const std::string nodeKeyPath = rootPath + "/comet/config/node_key.json";
    const std::string genesisPath = rootPath + "/comet/config/genesis.json";
    std::ostringstream record;
    record << "{\"root\":\"" << rootPath << "\""
           << ",\"child_run\":" << childRun
           << ",\"expect_pause_at_configured\":" << (pauseAtConfigured ? "true" : "false")
           << ",\"timed_out\":" << (timedOut ? "true" : "false")
           << ",\"wait_error\":" << waitError
           << ",\"exited\":" << (exited ? "true" : "false")
           << ",\"exit_code\":" << exitCode
           << ",\"signaled\":" << (signaled ? "true" : "false")
           << ",\"term_signal\":" << termSignal
           << ",\"term_signal_name\":\"" << (signaled ? Utils::getSignalName(termSignal) : std::string("none")) << "\""
           << ",\"config_toml_sha256\":\"" << fileSha256(configPath) << "\""
           << ",\"node_key_sha256\":\"" << fileSha256(nodeKeyPath) << "\""
           << ",\"genesis_sha256\":\"" << fileSha256(genesisPath) << "\""
           << ",\"exit_code_meaning\":\"0=worker passed CONFIG or CONFIGURED assertions\""
           << "}";
    appendEvidence(rootPath, record.str());
    INFO("child evidence: " << record.str());
    INFO("child log tail: " << readTail(logPath, 2048));
    REQUIRE(waitError == 0);
    REQUIRE_FALSE(timedOut);
    REQUIRE(waited == pid);
    REQUIRE(exited);
    REQUIRE(exitCode == 0);
  };

  // Warm up a fresh home so that cometbft init has generated a full config.toml.
  auto warmUp = [&](const std::string& rootPath, int p2pPort, int rpcPort) {
    runChild(rootPath, p2pPort, rpcPort, json::object(), true);
    REQUIRE(readWholeFile(configTomlPathFor(rootPath)).find("[storage]") != std::string::npos);
    REQUIRE(readWholeFile(configTomlPathFor(rootPath)).find("[rpc]") != std::string::npos);
  };

  SECTION("options JSON storage scalar is rejected with CONFIG") {
    std::string rootPath = uniqueDumpPath("CometConfigForcedTablesOptionsScalar");
    int p2pPort = SDKTestSuite::getTestPort();
    int rpcPort = SDKTestSuite::getTestPort();
    warmUp(rootPath, p2pPort, rpcPort);

    // The options JSON replaces the on-disk [storage] table with a scalar
    // before the always-forced write happens.
    json extraConfigToml = {{"storage", "scalar"}};
    runChild(rootPath, p2pPort, rpcPort, extraConfigToml, false);
  }

  SECTION("on-disk storage scalar is rejected with CONFIG and config.toml is untouched") {
    std::string rootPath = uniqueDumpPath("CometConfigForcedTablesDiskStorageScalar");
    int p2pPort = SDKTestSuite::getTestPort();
    int rpcPort = SDKTestSuite::getTestPort();
    warmUp(rootPath, p2pPort, rpcPort);

    const std::string configPath = configTomlPathFor(rootPath);
    std::string mutated = prependScalar(stripTable(readWholeFile(configPath), "storage"), "storage");
    REQUIRE(mutated.find("[storage]") == std::string::npos);
    REQUIRE(mutated.find("storage = \"scalar\"") == 0);
    writeWholeFile(configPath, mutated);
    const std::string mutatedHash = fileSha256(configPath);

    runChild(rootPath, p2pPort, rpcPort, json::object(), false);
    // A CONFIG failure must happen before config.toml is rewritten.
    REQUIRE(readWholeFile(configPath) == mutated);
    REQUIRE(fileSha256(configPath) == mutatedHash);
  }

  SECTION("missing on-disk storage table is created and forced value applied") {
    std::string rootPath = uniqueDumpPath("CometConfigForcedTablesDiskStorageMissing");
    int p2pPort = SDKTestSuite::getTestPort();
    int rpcPort = SDKTestSuite::getTestPort();
    warmUp(rootPath, p2pPort, rpcPort);

    const std::string configPath = configTomlPathFor(rootPath);
    std::string mutated = stripTable(readWholeFile(configPath), "storage");
    REQUIRE(mutated.find("[storage]") == std::string::npos);
    writeWholeFile(configPath, mutated);

    runChild(rootPath, p2pPort, rpcPort, json::object(), true);
    const std::string rewritten = readWholeFile(configPath);
    REQUIRE(rewritten.find("[storage]") != std::string::npos);
    REQUIRE(rewritten.find("discard_abci_responses = true") != std::string::npos);
  }

  SECTION("options JSON rpc scalar is rejected with CONFIG and config.toml is untouched") {
    std::string rootPath = uniqueDumpPath("CometConfigForcedTablesOptionsRpcScalar");
    int p2pPort = SDKTestSuite::getTestPort();
    int rpcPort = SDKTestSuite::getTestPort();
    warmUp(rootPath, p2pPort, rpcPort);

    const std::string configPath = configTomlPathFor(rootPath);
    const std::string beforeHash = fileSha256(configPath);
    // storage is forced first and succeeds; the scalar rpc must then fail
    // closed before the file rewrite instead of dereferencing a null table.
    // getOptionsForTest installs a valid rpc table for the listen address, so
    // inject the non-table rpc value after the base options are built; the
    // scalar must then fail closed before the config.toml rewrite.
    runChild(rootPath, p2pPort, rpcPort, json::object(), false, true);
    REQUIRE(fileSha256(configPath) == beforeHash);
  }

  SECTION("options JSON storage boolean false is rejected with CONFIG and config.toml is untouched") {
    std::string rootPath = uniqueDumpPath("CometConfigForcedTablesOptionsStorageBoolean");
    int p2pPort = SDKTestSuite::getTestPort();
    int rpcPort = SDKTestSuite::getTestPort();
    warmUp(rootPath, p2pPort, rpcPort);

    const std::string configPath = configTomlPathFor(rootPath);
    const std::string beforeHash = fileSha256(configPath);
    // A non-table JSON scalar of a different TOML type must take the same
    // bounded CONFIG path as a string scalar.
    json extraConfigToml = {{"storage", false}};
    runChild(rootPath, p2pPort, rpcPort, extraConfigToml, false);
    REQUIRE(fileSha256(configPath) == beforeHash);
  }

  SECTION("missing on-disk rpc table is created and forced value applied") {
    std::string rootPath = uniqueDumpPath("CometConfigForcedTablesDiskRpcMissing");
    int p2pPort = SDKTestSuite::getTestPort();
    int rpcPort = SDKTestSuite::getTestPort();
    warmUp(rootPath, p2pPort, rpcPort);

    const std::string configPath = configTomlPathFor(rootPath);
    std::string mutated = stripTable(readWholeFile(configPath), "rpc");
    REQUIRE(mutated.find("[rpc]") == std::string::npos);
    writeWholeFile(configPath, mutated);

    runChild(rootPath, p2pPort, rpcPort, json::object(), true);
    const std::string rewritten = readWholeFile(configPath);
    REQUIRE(rewritten.find("[rpc]") != std::string::npos);
    REQUIRE(rewritten.find("max_body_bytes = 200000000") != std::string::npos);
    // The forced value must be a TOML integer, never a quoted string.
    REQUIRE(rewritten.find("max_body_bytes = \"") == std::string::npos);
  }

  SECTION("on-disk rpc scalar is rejected with CONFIG and config.toml is untouched") {
    std::string rootPath = uniqueDumpPath("CometConfigForcedTablesDiskRpcScalar");
    int p2pPort = SDKTestSuite::getTestPort();
    int rpcPort = SDKTestSuite::getTestPort();
    warmUp(rootPath, p2pPort, rpcPort);

    const std::string configPath = configTomlPathFor(rootPath);
    std::string mutated = prependScalar(stripTable(readWholeFile(configPath), "rpc"), "rpc");
    REQUIRE(mutated.find("[rpc]") == std::string::npos);
    REQUIRE(mutated.find("rpc = \"scalar\"") == 0);
    writeWholeFile(configPath, mutated);
    const std::string mutatedHash = fileSha256(configPath);

    runChild(rootPath, p2pPort, rpcPort, json::object(), false);
    REQUIRE(readWholeFile(configPath) == mutated);
    REQUIRE(fileSha256(configPath) == mutatedHash);
  }

  SECTION("valid tables start, produce a block, and restart") {
    std::string rootPath = uniqueDumpPath("CometConfigForcedTablesPositive");
    int p2pPort = SDKTestSuite::getTestPort();
    int rpcPort = SDKTestSuite::getTestPort();
    warmUp(rootPath, p2pPort, rpcPort);

    auto runOnce = [&]() {
      Options options = SDKTestSuite::getOptionsForTest(
        rootPath, false, "", p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, json::object());
      ForcedTablesListener listener;
      Comet comet(&listener, "", options);

      comet.setPauseState(CometState::CONFIGURED);
      comet.start();
      REQUIRE(comet.waitPauseState(20000) == "");

      comet.setPauseState(CometState::STARTED_ABCI);
      REQUIRE(comet.waitPauseState(20000) == "");

      comet.setPauseState(CometState::STARTED_COMET);
      REQUIRE(comet.waitPauseState(20000) == "");

      comet.setPauseState(CometState::TESTED_COMET);
      REQUIRE(comet.waitPauseState(20000) == "");

      auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
      while (listener.finalizedHeight < 1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      REQUIRE(listener.finalizedHeight >= 1);

      REQUIRE(comet.getStatus());
      comet.stop();
      REQUIRE(comet.getState() == CometState::STOPPED);
    };

    // Child-process positive control: the same valid home must reach the
    // CONFIGURED pause and exit 0 (evidence line records its exact hashes).
    runChild(rootPath, p2pPort, rpcPort, json::object(), true);

    const std::string configPath = configTomlPathFor(rootPath);
    const std::string nodeKeyPath = rootPath + "/comet/config/node_key.json";
    const std::string genesisPath = rootPath + "/comet/config/genesis.json";
    const std::string configHashBefore = fileSha256(configPath);
    const std::string nodeKeyHash = fileSha256(nodeKeyPath);
    const std::string genesisHash = fileSha256(genesisPath);

    runOnce();
    runOnce();

    const std::string finalConfig = readWholeFile(configPath);
    REQUIRE(finalConfig.find("[storage]") != std::string::npos);
    REQUIRE(finalConfig.find("discard_abci_responses = true") != std::string::npos);
    REQUIRE(finalConfig.find("[rpc]") != std::string::npos);
    REQUIRE(finalConfig.find("max_body_bytes = 200000000") != std::string::npos);
    // Forced values must keep their native TOML types after a restart.
    REQUIRE(finalConfig.find("discard_abci_responses = \"") == std::string::npos);
    REQUIRE(finalConfig.find("max_body_bytes = \"") == std::string::npos);
    // The driver is the only config writer here: start/restart must be
    // idempotent, and key/genesis material must never be regenerated.
    REQUIRE(fileSha256(configPath) == configHashBefore);
    REQUIRE(fileSha256(nodeKeyPath) == nodeKeyHash);
    REQUIRE(fileSha256(genesisPath) == genesisHash);
    appendEvidence(rootPath,
      "{\"root\":\"" + rootPath + "\",\"expect_pause_at_configured\":true,\"exited\":true,\"exit_code\":0,"
      "\"signaled\":false,\"term_signal\":0,\"term_signal_name\":\"none\","
      "\"config_toml_sha256\":\"" + configHashBefore + "\","
      "\"node_key_sha256\":\"" + nodeKeyHash + "\","
      "\"genesis_sha256\":\"" + genesisHash + "\","
      "\"exit_code_meaning\":\"positive in-process start/restart completed and produced a finalized block\"}");
  }
}

// ---------------------------------------------------------------------------
// Regression oracle for the pinned CometBFT string-array config keys.
//
// The pinned custom CometBFT schema declares rpc.cors_allowed_origins,
// rpc.cors_allowed_methods and rpc.cors_allowed_headers as []string. Before the
// fix every JSON array override was rejected with CometError::CONFIG, so a
// supported operator override could never be applied. After the fix only these
// three key identities accept JSON arrays of strings (including the empty
// array); every other array, every non-string element and every override of an
// existing non-array node still fails with a bounded CONFIG error before the
// config.toml rewrite. The single unique tag is used as the exact Catch2 filter
// for the focused check.
// ---------------------------------------------------------------------------
TEST_CASE("Comet config.toml string array override support", "[comet-config-array]") {
  std::string testDumpPath = SDKTestSuite::createTestDumpPath("CometConfigArrayOverride");
  const int p2pPort = SDKTestSuite::getTestPort();
  const int rpcPort = SDKTestSuite::getTestPort();
  const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2pPort, rpcPort);
  const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";

  auto readFile = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
  };

  auto stringArrayEquals = [](const toml::node& node, const std::vector<std::string>& expected) {
    const toml::array* array = node.as_array();
    if (array == nullptr || array->size() != expected.size()) {
      return false;
    }
    size_t index = 0;
    for (const auto& element : *array) {
      if (!element.is_string() || element.value<std::string>() != expected[index]) {
        return false;
      }
      ++index;
    }
    return true;
  };

  auto applyOverrides = [&](const json& overrides) {
    CometListener listener;
    Comet comet(&listener, "", options, overrides);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  };

  auto hashFile = [&](const std::string& path) {
    const std::string data = readFile(path);
    return Utils::sha256(Bytes(data.begin(), data.end())).hex(false, false).get();
  };

  const std::string nodeKeyPath = options.getRootPath() + "/comet/config/node_key.json";
  const std::string privValidatorKeyPath = options.getRootPath() + "/comet/config/priv_validator_key.json";
  const std::string genesisPath = options.getRootPath() + "/comet/config/genesis.json";

  // Each negative case snapshots config.toml, node_key.json,
  // priv_validator_key.json and genesis.json immediately before its own
  // attempt, so the comparisons prove this specific failed run did not replace
  // the config or silently rewrite any key/genesis file.
  auto expectConfigRejection = [&](const json& overrides) {
    const std::string before = readFile(configTomlPath);
    const std::string nodeKeyBefore = hashFile(nodeKeyPath);
    const std::string privValidatorKeyBefore = hashFile(privValidatorKeyPath);
    const std::string genesisBefore = hashFile(genesisPath);
    CometListener listener;
    Comet comet(&listener, "", options, overrides);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) != "");
    REQUIRE(comet.getState() != CometState::CONFIGURED);
    REQUIRE(comet.getErrorCode() == CometError::CONFIG);
    comet.stop();
    REQUIRE(readFile(configTomlPath) == before);
    REQUIRE(hashFile(nodeKeyPath) == nodeKeyBefore);
    REQUIRE(hashFile(privValidatorKeyPath) == privValidatorKeyBefore);
    REQUIRE(hashFile(genesisPath) == genesisBefore);
  };

  struct ArrayListener : public CometListener {
    std::atomic<bool> gotInitChain{false};
    std::atomic<uint64_t> finalizedHeight{0};
    void initChain(
      const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
      const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
    ) override
    {
      appHash.clear();
      gotInitChain = true;
    }
    void incomingBlock(
      std::unique_ptr<CometBlock> block, Bytes& appHash,
      std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
    ) override
    {
      finalizedHeight = block->height;
      appHash.clear();
      txResults.resize(block->txs.size());
    }
  };

  auto fileSha256 = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream contents;
    contents << in.rdbuf();
    const std::string data = contents.str();
    const Bytes bytes(data.begin(), data.end());
    return Utils::sha256(bytes).hex(false, false).get();
  };

  // Acceptance-critical positive control: run the pinned custom CometBFT with
  // the same JSON override through the complete startup path (CONFIGURED ->
  // STARTED_ABCI -> STARTED_COMET -> TESTED_COMET -> finalized block), record
  // the exact file hashes, worker status and emitted TOML, then stop. Proving
  // only that toml++ renders an array is not enough; the pinned Comet schema
  // must accept the emitted []string config.
  auto runFullStartup = [&](const json& overrides) {
    ArrayListener listener;
    Comet comet(&listener, "", options, overrides);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_ABCI);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::TESTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (listener.finalizedHeight < 1 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(listener.gotInitChain);
    REQUIRE(listener.finalizedHeight >= 1);
    REQUIRE(comet.getStatus());
    const std::string emittedToml = readFile(configTomlPath);
    json evidence = {
      {"root", options.getRootPath()},
      {"worker_status", comet.getStatus()},
      {"worker_state", static_cast<int>(comet.getState())},
      {"finalized_height", listener.finalizedHeight.load()},
      {"config_toml_sha256", fileSha256(configTomlPath)},
      {"node_key_sha256", fileSha256(nodeKeyPath)},
      {"priv_validator_key_sha256", fileSha256(privValidatorKeyPath)},
      {"genesis_sha256", fileSha256(genesisPath)}
    };
    // Record the emitted TOML for the three pinned keys verbatim so the
    // evidence shows the exact []string representation the pinned node read.
    {
      toml::table emitted = toml::parse(emittedToml);
      toml::table* rpcTable = emitted["rpc"].as_table();
      REQUIRE(rpcTable != nullptr);
      std::ostringstream corsLines;
      for (const char* corsKey : {"cors_allowed_origins", "cors_allowed_methods", "cors_allowed_headers"}) {
        const toml::node& corsNode = rpcTable->at(corsKey);
        const toml::array* corsArray = corsNode.as_array();
        REQUIRE(corsArray != nullptr);
        corsLines << corsKey << " = [";
        bool firstElement = true;
        for (const auto& corsElement : *corsArray) {
          REQUIRE(corsElement.is_string());
          if (!firstElement) corsLines << ", ";
          firstElement = false;
          corsLines << '"' << corsElement.value<std::string>().value_or("") << '"';
        }
        corsLines << "]\n";
      }
      evidence["emitted_rpc_cors_toml"] = corsLines.str();
    }
    {
      std::ofstream evidenceOut(options.getRootPath() + "/array-evidence.jsonl", std::ios::app);
      evidenceOut << evidence.dump() << "\n";
    }
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  };

  // Phase 1: the three pinned string-array keys accept JSON arrays of strings,
  // replacing the existing TOML arrays (the positive existing-TOML-array
  // control), while bool/number/string overrides keep their previous behavior.
  const json goodOverrides = json::parse(R"JSON({
    "rpc": {
      "cors_allowed_origins": ["https://a.example", "https://b.example"],
      "cors_allowed_methods": ["GET", "POST"],
      "cors_allowed_headers": ["Content-Type", "X-Probe"]
    },
    "moniker": "bdk-config-array-probe",
    "bdk_probe_bool": true,
    "p2p": { "max_num_inbound_peers": 42 }
  })JSON");
  applyOverrides(goodOverrides);

  REQUIRE(std::filesystem::exists(configTomlPath));
  const std::string baselineToml = readFile(configTomlPath);
  REQUIRE(!baselineToml.empty());
  {
    toml::table emitted = toml::parse_file(configTomlPath);
    toml::table* rpcTable = emitted["rpc"].as_table();
    REQUIRE(rpcTable != nullptr);
    REQUIRE(stringArrayEquals(rpcTable->at("cors_allowed_origins"), {"https://a.example", "https://b.example"}));
    REQUIRE(stringArrayEquals(rpcTable->at("cors_allowed_methods"), {"GET", "POST"}));
    REQUIRE(stringArrayEquals(rpcTable->at("cors_allowed_headers"), {"Content-Type", "X-Probe"}));
    // The emitted node is a real TOML array of strings, not a stringified array
    // and not a scalar.
    REQUIRE(rpcTable->at("cors_allowed_origins").is_array());
    REQUIRE(emitted["moniker"].is_string());
    REQUIRE(emitted["moniker"].value<std::string>() == "bdk-config-array-probe");
    REQUIRE(emitted["bdk_probe_bool"].is_boolean());
    REQUIRE(emitted["bdk_probe_bool"].value<bool>() == true);
    REQUIRE(emitted["p2p"].as_table() != nullptr);
    REQUIRE(emitted["p2p"].as_table()->at("max_num_inbound_peers").is_integer());
    REQUIRE(emitted["p2p"].as_table()->at("max_num_inbound_peers").value<int64_t>() == 42);
  }

  // Acceptance-critical positive control: drive the pinned custom CometBFT
  // through the complete startup path twice (initial start and restart) with
  // the identical JSON override, and prove the four generated config/key files
  // stay byte-identical while the node reads the emitted []string TOML.
  const std::string baselineConfigHash = fileSha256(configTomlPath);
  const std::string baselineNodeKeyHash = fileSha256(nodeKeyPath);
  const std::string baselinePrivValidatorKeyHash = fileSha256(privValidatorKeyPath);
  const std::string baselineGenesisHash = fileSha256(genesisPath);
  runFullStartup(goodOverrides);
  REQUIRE(readFile(configTomlPath) == baselineToml);
  REQUIRE(fileSha256(configTomlPath) == baselineConfigHash);
  REQUIRE(fileSha256(nodeKeyPath) == baselineNodeKeyHash);
  REQUIRE(fileSha256(privValidatorKeyPath) == baselinePrivValidatorKeyHash);
  REQUIRE(fileSha256(genesisPath) == baselineGenesisHash);
  // Restart from the same home with the same override: no accumulation, no
  // re-typing, no key rotation and no config.toml byte change.
  runFullStartup(goodOverrides);
  REQUIRE(readFile(configTomlPath) == baselineToml);
  REQUIRE(fileSha256(configTomlPath) == baselineConfigHash);
  REQUIRE(fileSha256(nodeKeyPath) == baselineNodeKeyHash);
  REQUIRE(fileSha256(privValidatorKeyPath) == baselinePrivValidatorKeyHash);
  REQUIRE(fileSha256(genesisPath) == baselineGenesisHash);

  // Restart with the identical override set: no accumulation, no re-typing and
  // no byte change once the file has been rendered by the driver.
  applyOverrides(goodOverrides);
  REQUIRE(readFile(configTomlPath) == baselineToml);
  {
    toml::table restarted = toml::parse_file(configTomlPath);
    REQUIRE(restarted == toml::parse(baselineToml));
  }

  // Phase 2: the empty array is valid for a supported key.
  applyOverrides(json::parse(R"JSON({
    "rpc": { "cors_allowed_headers": [] }
  })JSON"));
  {
    toml::table emitted = toml::parse_file(configTomlPath);
    toml::table* rpcTable = emitted["rpc"].as_table();
    REQUIRE(rpcTable != nullptr);
    REQUIRE(rpcTable->at("cors_allowed_headers").is_array());
    REQUIRE(rpcTable->at("cors_allowed_headers").as_array()->size() == 0);
    // Untouched supported keys keep their previously applied values.
    REQUIRE(stringArrayEquals(rpcTable->at("cors_allowed_origins"), {"https://a.example", "https://b.example"}));
  }

  // Phase 3: non-string elements are rejected with CONFIG and leave config.toml
  // byte-identical. Nested arrays, objects, numbers, booleans and nulls are all
  // wrong element types for a []string key.
  expectConfigRejection(json::parse(R"JSON({
    "rpc": { "cors_allowed_origins": [1] }
  })JSON"));
  expectConfigRejection(json::parse(R"JSON({
    "rpc": { "cors_allowed_methods": ["GET", 2] }
  })JSON"));
  expectConfigRejection(json::parse(R"JSON({
    "rpc": { "cors_allowed_headers": [["Content-Type"]] }
  })JSON"));
  expectConfigRejection(json::parse(R"JSON({
    "rpc": { "cors_allowed_origins": [{"origin": "https://a.example"}] }
  })JSON"));
  expectConfigRejection(json::parse(R"JSON({
    "rpc": { "cors_allowed_origins": [true] }
  })JSON"));
  expectConfigRejection(json::parse(R"JSON({
    "rpc": { "cors_allowed_origins": [null] }
  })JSON"));

  // Phase 4: arrays remain unsupported for every key outside the pinned
  // allow-list, even when the key does not exist yet or is a near-miss name.
  expectConfigRejection(json::parse(R"JSON({
    "bdk_probe_array": ["a", "b"]
  })JSON"));
  expectConfigRejection(json::parse(R"JSON({
    "rpc": { "cors_allowed_origin": ["https://a.example"] }
  })JSON"));
  // The allow-list is structural: a root-level literal key that merely spells
  // "rpc.cors_allowed_origins" is not the rpc.cors_allowed_origins field.
  expectConfigRejection(json::parse(R"JSON({
    "rpc.cors_allowed_origins": ["https://a.example"]
  })JSON"));

  // Phase 5: a supported key whose existing TOML node is not an array is
  // rejected instead of being silently re-typed. Only the disposable home is
  // mutated, and the failed run must leave those exact bytes untouched.
  {
    toml::table mutated = toml::parse_file(configTomlPath);
    toml::table* rpcTable = mutated["rpc"].as_table();
    REQUIRE(rpcTable != nullptr);
    rpcTable->insert_or_assign("cors_allowed_origins", "*");
    {
      std::ofstream out(configTomlPath, std::ios::binary | std::ios::trunc);
      out << mutated;
    }
    toml::table reloaded = toml::parse_file(configTomlPath);
    REQUIRE(reloaded["rpc"].as_table() != nullptr);
    REQUIRE(reloaded["rpc"].as_table()->at("cors_allowed_origins").is_string());
    expectConfigRejection(json::parse(R"JSON({
      "rpc": { "cors_allowed_origins": ["https://a.example"] }
    })JSON"));
  }
}

// ---------------------------------------------------------------------------
// Empty-array acceptance through the pinned custom CometBFT startup path.
//
// The pinned schema declares rpc.cors_allowed_headers as []string, so an
// operator-supplied empty JSON array must be emitted as `[]` and accepted by
// the real node through a full startup and a byte-identical restart. This is a
// CometBFT/network case and must stay serialized.
// ---------------------------------------------------------------------------
TEST_CASE("Comet config.toml empty string-array full startup", "[comet-config-array-empty-startup]") {
  std::string testDumpPath = SDKTestSuite::createTestDumpPath("CometConfigArrayEmptyStartup");
  const int p2pPort = SDKTestSuite::getTestPort();
  const int rpcPort = SDKTestSuite::getTestPort();
  const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2pPort, rpcPort);
  const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";
  const std::string nodeKeyPath = options.getRootPath() + "/comet/config/node_key.json";
  const std::string privValidatorKeyPath = options.getRootPath() + "/comet/config/priv_validator_key.json";
  const std::string genesisPath = options.getRootPath() + "/comet/config/genesis.json";

  auto readFile = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
  };
  auto hashFile = [&](const std::string& path) {
    const std::string data = readFile(path);
    return Utils::sha256(Bytes(data.begin(), data.end())).hex(false, false).get();
  };

  struct EmptyArrayListener : public CometListener {
    std::atomic<bool> gotInitChain{false};
    std::atomic<uint64_t> finalizedHeight{0};
    void initChain(
      const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
      const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
    ) override
    {
      appHash.clear();
      gotInitChain = true;
    }
    void incomingBlock(
      std::unique_ptr<CometBlock> block, Bytes& appHash,
      std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
    ) override
    {
      finalizedHeight = block->height;
      appHash.clear();
      txResults.resize(block->txs.size());
    }
  };

  const json emptyHeadersOverride = json::parse(R"JSON({
    "rpc": { "cors_allowed_headers": [] }
  })JSON");

  auto runFullStartup = [&](const json& overrides) {
    EmptyArrayListener listener;
    Comet comet(&listener, "", options, overrides);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_ABCI);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::TESTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (listener.finalizedHeight < 1 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(listener.gotInitChain);
    REQUIRE(listener.finalizedHeight >= 1);
    REQUIRE(comet.getStatus());
    const std::string emittedToml = readFile(configTomlPath);
    toml::table emitted = toml::parse(emittedToml);
    toml::table* rpcTable = emitted["rpc"].as_table();
    REQUIRE(rpcTable != nullptr);
    const toml::node& headersNode = rpcTable->at("cors_allowed_headers");
    REQUIRE(headersNode.is_array());
    REQUIRE(headersNode.as_array()->size() == 0);
    // The untouched default []string keys stay real arrays, never re-typed.
    REQUIRE(rpcTable->at("cors_allowed_origins").is_array());
    REQUIRE(rpcTable->at("cors_allowed_methods").is_array());
    json evidence = {
      {"root", options.getRootPath()},
      {"worker_status", comet.getStatus()},
      {"worker_state", static_cast<int>(comet.getState())},
      {"finalized_height", listener.finalizedHeight.load()},
      {"config_toml_sha256", hashFile(configTomlPath)},
      {"node_key_sha256", hashFile(nodeKeyPath)},
      {"priv_validator_key_sha256", hashFile(privValidatorKeyPath)},
      {"genesis_sha256", hashFile(genesisPath)},
      {"emitted_rpc_cors_headers_toml", "cors_allowed_headers = []"}
    };
    {
      std::ofstream evidenceOut(options.getRootPath() + "/array-evidence.jsonl", std::ios::app);
      evidenceOut << evidence.dump() << "\n";
    }
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  };

  runFullStartup(emptyHeadersOverride);
  const std::string firstToml = readFile(configTomlPath);
  REQUIRE(!firstToml.empty());
  const std::string firstConfigHash = hashFile(configTomlPath);
  const std::string firstNodeKeyHash = hashFile(nodeKeyPath);
  const std::string firstPrivValidatorKeyHash = hashFile(privValidatorKeyPath);
  const std::string firstGenesisHash = hashFile(genesisPath);

  // Restart from the same home with the identical empty-array override: the
  // pinned node accepts the emitted [] again with no byte accumulation and no
  // key/genesis rotation.
  runFullStartup(emptyHeadersOverride);
  REQUIRE(readFile(configTomlPath) == firstToml);
  REQUIRE(hashFile(configTomlPath) == firstConfigHash);
  REQUIRE(hashFile(nodeKeyPath) == firstNodeKeyHash);
  REQUIRE(hashFile(privValidatorKeyPath) == firstPrivValidatorKeyHash);
  REQUIRE(hashFile(genesisPath) == firstGenesisHash);
}

// ---------------------------------------------------------------------------
// No-override preservation control.
//
// With no config.toml override supplied at all, a fresh disposable home must
// keep the pinned defaults: the rpc.cors_allowed_* nodes stay real []string
// arrays, and a second full startup/restart leaves config.toml bytes and the
// node/genesis key files byte-identical. This is a CometBFT/network case and
// must stay serialized.
// ---------------------------------------------------------------------------
TEST_CASE("Comet config.toml no-override preservation control", "[comet-config-array-no-override]") {
  std::string testDumpPath = SDKTestSuite::createTestDumpPath("CometConfigArrayNoOverride");
  const int p2pPort = SDKTestSuite::getTestPort();
  const int rpcPort = SDKTestSuite::getTestPort();
  const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2pPort, rpcPort);
  const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";
  const std::string nodeKeyPath = options.getRootPath() + "/comet/config/node_key.json";
  const std::string privValidatorKeyPath = options.getRootPath() + "/comet/config/priv_validator_key.json";
  const std::string genesisPath = options.getRootPath() + "/comet/config/genesis.json";

  auto readFile = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
  };
  auto hashFile = [&](const std::string& path) {
    const std::string data = readFile(path);
    return Utils::sha256(Bytes(data.begin(), data.end())).hex(false, false).get();
  };
  auto arrayOfStrings = [](const toml::node& node) {
    std::vector<std::string> values;
    const toml::array* array = node.as_array();
    if (array == nullptr) return values;
    for (const auto& element : *array) {
      values.push_back(element.value<std::string>().value_or(""));
    }
    return values;
  };

  struct NoOverrideListener : public CometListener {
    std::atomic<bool> gotInitChain{false};
    std::atomic<uint64_t> finalizedHeight{0};
    void initChain(
      const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
      const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
    ) override
    {
      appHash.clear();
      gotInitChain = true;
    }
    void incomingBlock(
      std::unique_ptr<CometBlock> block, Bytes& appHash,
      std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
    ) override
    {
      finalizedHeight = block->height;
      appHash.clear();
      txResults.resize(block->txs.size());
    }
  };

  // Deliberately construct Comet with no config.toml override argument at all.
  auto runFullStartupNoOverride = [&]() {
    NoOverrideListener listener;
    Comet comet(&listener, "", options);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_ABCI);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::TESTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (listener.finalizedHeight < 1 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(listener.gotInitChain);
    REQUIRE(listener.finalizedHeight >= 1);
    REQUIRE(comet.getStatus());
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  };

  runFullStartupNoOverride();
  REQUIRE(std::filesystem::exists(configTomlPath));
  const std::string defaultToml = readFile(configTomlPath);
  REQUIRE(!defaultToml.empty());

  std::vector<std::string> defaultOrigins;
  std::vector<std::string> defaultMethods;
  std::vector<std::string> defaultHeaders;
  {
    toml::table defaults = toml::parse_file(configTomlPath);
    toml::table* rpcTable = defaults["rpc"].as_table();
    REQUIRE(rpcTable != nullptr);
    // No override must not have re-typed or dropped the default []string keys.
    REQUIRE(rpcTable->at("cors_allowed_origins").is_array());
    REQUIRE(rpcTable->at("cors_allowed_methods").is_array());
    REQUIRE(rpcTable->at("cors_allowed_headers").is_array());
    defaultOrigins = arrayOfStrings(rpcTable->at("cors_allowed_origins"));
    defaultMethods = arrayOfStrings(rpcTable->at("cors_allowed_methods"));
    defaultHeaders = arrayOfStrings(rpcTable->at("cors_allowed_headers"));
    REQUIRE(defaultOrigins.size() == rpcTable->at("cors_allowed_origins").as_array()->size());
    REQUIRE(defaultMethods.size() == rpcTable->at("cors_allowed_methods").as_array()->size());
    REQUIRE(defaultHeaders.size() == rpcTable->at("cors_allowed_headers").as_array()->size());
  }
  const std::string defaultConfigHash = hashFile(configTomlPath);
  const std::string defaultNodeKeyHash = hashFile(nodeKeyPath);
  const std::string defaultPrivValidatorKeyHash = hashFile(privValidatorKeyPath);
  const std::string defaultGenesisHash = hashFile(genesisPath);

  // A second no-override start/restart must preserve exact bytes and defaults.
  runFullStartupNoOverride();
  REQUIRE(readFile(configTomlPath) == defaultToml);
  REQUIRE(hashFile(configTomlPath) == defaultConfigHash);
  REQUIRE(hashFile(nodeKeyPath) == defaultNodeKeyHash);
  REQUIRE(hashFile(privValidatorKeyPath) == defaultPrivValidatorKeyHash);
  REQUIRE(hashFile(genesisPath) == defaultGenesisHash);
  {
    toml::table restarted = toml::parse_file(configTomlPath);
    toml::table* rpcTable = restarted["rpc"].as_table();
    REQUIRE(rpcTable != nullptr);
    REQUIRE(arrayOfStrings(rpcTable->at("cors_allowed_origins")) == defaultOrigins);
    REQUIRE(arrayOfStrings(rpcTable->at("cors_allowed_methods")) == defaultMethods);
    REQUIRE(arrayOfStrings(rpcTable->at("cors_allowed_headers")) == defaultHeaders);
  }
}

// ---------------------------------------------------------------------------
// Pre-validation of all deterministic Comet configuration before any node key,
// validator key or genesis file is replaced.
//
// The first run seeds a disposable home with the "old" sentinels. A second
// Comet instance is then constructed from a different Options object (the
// "new" sentinels) and given configuration that is rejected during the
// config.toml parse/override phase. The unpatched baseline writes the new
// key/genesis files before noticing the bad configuration, so the old hashes
// change and this oracle fails. The fixed build rejects first, leaving every
// preexisting file byte-identical.
//
// This case is socket-free: it pauses at CONFIGURED and never starts the
// CometBFT node, RPC or P2P listeners.
// ---------------------------------------------------------------------------
TEST_CASE("Comet config rejection leaves preexisting files untouched", "[comet-config-prevalidate-files]") {
  const std::string testDumpPath = SDKTestSuite::createTestDumpPath("CometConfigPrevalidateFiles");
  const int p2pPort = SDKTestSuite::getTestPort();
  const int rpcPort = SDKTestSuite::getTestPort();

  const std::string oldNodeSentinel = "BDK_PREVALIDATE_OLD_NODE_KEY";
  const std::string oldValidatorSentinel = "BDK_PREVALIDATE_OLD_VALIDATOR_KEY";
  const std::string newNodeSentinel = "BDK_PREVALIDATE_NEW_NODE_KEY";
  const std::string newValidatorSentinel = "BDK_PREVALIDATE_NEW_VALIDATOR_KEY";
  const std::string oldGenesisSentinel = "BDK_PREVALIDATE_OLD_APP_HASH";
  const std::string newGenesisSentinel = "BDK_PREVALIDATE_NEW_APP_HASH";

  const Options oldOptions = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, oldGenesisSentinel, p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    oldNodeSentinel, oldValidatorSentinel
  );
  const Options newOptions = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, "", p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    newNodeSentinel, newValidatorSentinel
  );

  const std::string configTomlPath = oldOptions.getRootPath() + "/comet/config/config.toml";
  const std::string nodeKeyPath = oldOptions.getRootPath() + "/comet/config/node_key.json";
  const std::string privValidatorKeyPath = oldOptions.getRootPath() + "/comet/config/priv_validator_key.json";
  const std::string genesisPath = oldOptions.getRootPath() + "/comet/config/genesis.json";

  auto readFile = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
  };
  auto hashFile = [&](const std::string& path) {
    const std::string data = readFile(path);
    return Utils::sha256(Bytes(data.begin(), data.end())).hex(false, false).get();
  };

  // Seed the disposable home with the old sentinels and stop before CometBFT
  // starts. This is the "preexisting" state every rejection must preserve.
  {
    CometListener listener;
    Comet comet(&listener, "", oldOptions);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  }
  REQUIRE(readFile(nodeKeyPath).find(oldNodeSentinel) != std::string::npos);
  REQUIRE(readFile(privValidatorKeyPath).find(oldValidatorSentinel) != std::string::npos);
  REQUIRE(readFile(genesisPath).find(oldGenesisSentinel) != std::string::npos);

  const std::string oldConfigContent = readFile(configTomlPath);
  const std::string oldConfigHash = hashFile(configTomlPath);
  const std::string oldNodeKeyHash = hashFile(nodeKeyPath);
  const std::string oldPrivValidatorKeyHash = hashFile(privValidatorKeyPath);
  const std::string oldGenesisHash = hashFile(genesisPath);

  // Rejection phase 1: an unsupported JSON override type is detected during
  // override conversion (CometError::CONFIG).
  {
    CometListener listener;
    Comet comet(&listener, "", newOptions, json::parse(R"JSON({
      "rpc": { "cors_allowed_origins": [1] }
    })JSON"));
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) != "");
    REQUIRE(comet.getState() != CometState::CONFIGURED);
    REQUIRE(comet.getErrorCode() == CometError::CONFIG);
    comet.stop();
  }
  REQUIRE(hashFile(configTomlPath) == oldConfigHash);
  REQUIRE(hashFile(nodeKeyPath) == oldNodeKeyHash);
  REQUIRE(hashFile(privValidatorKeyPath) == oldPrivValidatorKeyHash);
  REQUIRE(hashFile(genesisPath) == oldGenesisHash);

  // Rejection phase 2: an unparsable existing config.toml is a DATA error.
  // The invalid bytes become the new "preexisting" baseline for this phase.
  {
    std::ofstream out(configTomlPath, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    out << "[broken\n";
    out.close();
    REQUIRE(!out.fail());
  }
  const std::string brokenConfigHash = hashFile(configTomlPath);

  {
    CometListener listener;
    Comet comet(&listener, "", newOptions);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) != "");
    REQUIRE(comet.getState() != CometState::CONFIGURED);
    REQUIRE(comet.getErrorCode() == CometError::DATA);
    comet.stop();
  }
  REQUIRE(hashFile(configTomlPath) == brokenConfigHash);
  REQUIRE(hashFile(nodeKeyPath) == oldNodeKeyHash);
  REQUIRE(hashFile(privValidatorKeyPath) == oldPrivValidatorKeyHash);
  REQUIRE(hashFile(genesisPath) == oldGenesisHash);

  // Restore the last valid config.toml so the remaining deterministic-error
  // phases fail for their own single reason and not because of phase 2 bytes.
  {
    std::ofstream out(configTomlPath, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    out << oldConfigContent;
    out.close();
    REQUIRE(!out.fail());
  }
  REQUIRE(hashFile(configTomlPath) == oldConfigHash);

  // Rejection phase 3: a malformed priv_validator_key.json pub_key::value is a
  // DATA error detected before any preexisting file is replaced.
  const Options malformedPrivKeyOptions = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, "", p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    newNodeSentinel, newValidatorSentinel,
    json::parse(R"JSON({"priv_validator_key.json": {"pub_key": {"value": 42}}})JSON")
  );
  {
    CometListener listener;
    Comet comet(&listener, "", malformedPrivKeyOptions);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) != "");
    REQUIRE(comet.getState() != CometState::CONFIGURED);
    REQUIRE(comet.getErrorCode() == CometError::DATA);
    comet.stop();
  }
  REQUIRE(hashFile(configTomlPath) == oldConfigHash);
  REQUIRE(hashFile(nodeKeyPath) == oldNodeKeyHash);
  REQUIRE(hashFile(privValidatorKeyPath) == oldPrivValidatorKeyHash);
  REQUIRE(hashFile(genesisPath) == oldGenesisHash);

  // Rejection phase 4: a forced config.toml sub-table given a scalar value is a
  // CONFIG error detected before any preexisting file is replaced.
  {
    CometListener listener;
    Comet comet(&listener, "", newOptions, json::parse(R"JSON({"storage": "scalar"})JSON"));
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) != "");
    REQUIRE(comet.getState() != CometState::CONFIGURED);
    REQUIRE(comet.getErrorCode() == CometError::CONFIG);
    comet.stop();
  }
  REQUIRE(hashFile(configTomlPath) == oldConfigHash);
  REQUIRE(hashFile(nodeKeyPath) == oldNodeKeyHash);
  REQUIRE(hashFile(privValidatorKeyPath) == oldPrivValidatorKeyHash);
  REQUIRE(hashFile(genesisPath) == oldGenesisHash);

  // Positive phase: a valid new configuration publishes the intended
  // node/validator/genesis/TOML set and reaches CONFIGURED. A second start from
  // the same home with the identical valid configuration restarts to CONFIGURED
  // and leaves all four published files byte-identical.
  // The valid candidate carries a distinct genesis app_hash so the positive
  // phase proves genesis.json was rewritten with the intended content rather
  // than merely that some (possibly stale or empty) file exists.
  json validCometBFTOverride = json::parse(R"JSON({"genesis.json": {}})JSON");
  validCometBFTOverride["genesis.json"]["app_hash"] = newGenesisSentinel;
  const Options validOptions = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, "", p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    newNodeSentinel, newValidatorSentinel, validCometBFTOverride
  );
  const json validOverride = json::parse(R"JSON({"consensus": {"timeout_commit": "2s"}})JSON");
  auto runValidConfigToConfigured = [&]() {
    CometListener listener;
    Comet comet(&listener, "", validOptions, validOverride);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  };
  runValidConfigToConfigured();
  REQUIRE(readFile(nodeKeyPath).find(newNodeSentinel) != std::string::npos);
  REQUIRE(readFile(privValidatorKeyPath).find(newValidatorSentinel) != std::string::npos);
  REQUIRE(readFile(nodeKeyPath).find(oldNodeSentinel) == std::string::npos);
  REQUIRE(readFile(privValidatorKeyPath).find(oldValidatorSentinel) == std::string::npos);
  REQUIRE(readFile(configTomlPath).find("2s") != std::string::npos);
  REQUIRE(hashFile(configTomlPath) != oldConfigHash);
  const std::string publishedConfigHash = hashFile(configTomlPath);
  const std::string publishedNodeKeyHash = hashFile(nodeKeyPath);
  const std::string publishedPrivValidatorKeyHash = hashFile(privValidatorKeyPath);
  const std::string publishedGenesisHash = hashFile(genesisPath);
  REQUIRE(publishedNodeKeyHash != oldNodeKeyHash);
  REQUIRE(publishedPrivValidatorKeyHash != oldPrivValidatorKeyHash);
  // The published genesis must be the intended new document, not a stale,
  // missing or empty file. hashFile() never returns an empty string (an absent
  // file hashes as empty data), so the presence of the new app_hash sentinel
  // and the absence of the old one are what actually prove genesis.json was
  // rewritten with the requested override.
  REQUIRE(readFile(genesisPath).find(newGenesisSentinel) != std::string::npos);
  REQUIRE(readFile(genesisPath).find(oldGenesisSentinel) == std::string::npos);
  REQUIRE(publishedGenesisHash != oldGenesisHash);

  runValidConfigToConfigured();
  REQUIRE(hashFile(configTomlPath) == publishedConfigHash);
  REQUIRE(hashFile(nodeKeyPath) == publishedNodeKeyHash);
  REQUIRE(hashFile(privValidatorKeyPath) == publishedPrivValidatorKeyHash);
  REQUIRE(hashFile(genesisPath) == publishedGenesisHash);
}

// ---------------------------------------------------------------------------
// Atomic config.toml replacement under injected bounded write and close
// failures and an abrupt process interruption.
//
// A seed run publishes a complete config.toml. Bounded child runs then exercise
// the publication path in disposable processes:
//
//   1. RLIMIT_FSIZE with SIGXFSZ ignored: the write of the staged document fails
//      with EFBIG. The unpatched baseline truncates the destination before
//      writing, so the prior complete document is destroyed and a partial file
//      remains. The fixed build stages the whole document in a same-directory
//      temporary file and removes it, leaving config.toml byte-identical.
//   2. The test-only BDK_TEST_ONLY_COMET_CONFIG_CLOSE_FAILURE seam forces the
//      close(2) of the staged file to be reported as failed after the write and
//      fsync succeeded. The fixed build must remove the staging file and keep
//      the prior config.toml byte-identical, proving the close-verification
//      branch is not a no-op.
//   3. RLIMIT_FSIZE with the default SIGXFSZ disposition: the kernel terminates
//      the process in the middle of the staged write, so no cleanup code can
//      run. The fixed build leaves only a stale ".bdk-tmp" staging file, never a
//      partial destination; the baseline leaves a truncated config.toml.
//
// A normal run afterwards must remove the stale staging file and publish a
// complete new config.toml.
//
// Socket-free: every run pauses at CONFIGURED and never starts CometBFT, RPC
// or P2P listeners. This is a unit test and may run in parallel.
// ---------------------------------------------------------------------------
TEST_CASE(
  "Comet config.toml replacement is atomic on write failure",
  "[comet-config-atomic-replace]"
) {
  const std::string testDumpPath = SDKTestSuite::createTestDumpPath("CometConfigAtomicReplace");
  const int p2pPort = SDKTestSuite::getTestPort();
  const int rpcPort = SDKTestSuite::getTestPort();

  // Fixed key sentinels keep every run byte-deterministic for the files this
  // case does not focus on (node key, validator key, genesis).
  const Options options = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, "", p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    "BDK_ATOMIC_NODE_KEY", "BDK_ATOMIC_VALIDATOR_KEY"
  );

  const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";
  const std::string nodeKeyPath = options.getRootPath() + "/comet/config/node_key.json";
  const std::string privValidatorKeyPath = options.getRootPath() + "/comet/config/priv_validator_key.json";
  const std::string genesisPath = options.getRootPath() + "/comet/config/genesis.json";
  const std::string tempPath = configTomlPath + ".bdk-tmp";

  auto readFile = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
  };
  auto fileSha256 = [&](const std::string& path) {
    const std::string data = readFile(path);
    return Utils::sha256(Bytes(data.begin(), data.end())).hex(false, false).get();
  };
  auto fileSize = [](const std::string& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    REQUIRE(!ec);
    return size;
  };

  // Seed the disposable home with a complete, valid config.toml.
  {
    CometListener listener;
    Comet comet(&listener, "", options);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  }
  REQUIRE(std::filesystem::exists(configTomlPath));
  const std::string oldConfigContent = readFile(configTomlPath);
  REQUIRE(!oldConfigContent.empty());
  const std::string oldConfigHash = fileSha256(configTomlPath);
  const std::string oldNodeKeyHash = fileSha256(nodeKeyPath);
  const std::string oldPrivValidatorKeyHash = fileSha256(privValidatorKeyPath);
  const std::string oldGenesisHash = fileSha256(genesisPath);
  const std::filesystem::perms priorPermissions =
    std::filesystem::status(configTomlPath).permissions();

  // The bounded limit must be larger than every other file the configuration
  // phase rewrites (so only config.toml is the write that fails), leave some
  // headroom for incidental files, and stay smaller than the intended new
  // config.toml (the 4 MiB moniker below guarantees it).
  const auto maxOtherSize = std::max({
    fileSize(nodeKeyPath), fileSize(privValidatorKeyPath), fileSize(genesisPath)
  });
  const auto boundedLimit = maxOtherSize + (1u << 20);
  const std::size_t monikerBytes = 4u * 1024u * 1024u;
  REQUIRE(boundedLimit < monikerBytes);

  // Run the configuration phase in a disposable child. `ignoreSigxfsz` selects
  // between a surfaced stream error (write failure) and an abrupt SIGXFSZ
  // termination in the middle of the write. `injectCloseFailure` enables the
  // test-only close-failure seam instead of an RLIMIT bound.
  auto runBoundedChild = [&](bool ignoreSigxfsz, bool injectCloseFailure) {
    pid_t pid = fork();
    REQUIRE(pid != -1);
    if (pid == 0) {
      if (injectCloseFailure) {
        if (setenv("BDK_TEST_ONLY_COMET_CONFIG_CLOSE_FAILURE", "1", 1) != 0) _exit(8);
      } else {
        if (ignoreSigxfsz) signal(SIGXFSZ, SIG_IGN);
        struct rlimit limitSpec;
        limitSpec.rlim_cur = static_cast<rlim_t>(boundedLimit);
        limitSpec.rlim_max = static_cast<rlim_t>(boundedLimit);
        if (setrlimit(RLIMIT_FSIZE, &limitSpec) != 0) _exit(4);
      }
      try {
        json bigOverride = json::object();
        bigOverride["moniker"] = std::string(monikerBytes, 'x');
        CometListener listener;
        Comet comet(&listener, "", options, bigOverride);
        comet.setPauseState(CometState::CONFIGURED);
        if (!comet.start()) _exit(5);
        // Wait for the worker to either pause at CONFIGURED (the injected
        // failure unexpectedly did not happen) or report a failure. Without
        // this wait the child can call stop() before the worker enters the
        // configuration step, which leaves config.toml untouched on both the
        // fixed and the unfixed build and would let the regression pass on the
        // baseline.
        const std::string waitResult = comet.waitPauseState(20000);
        if (waitResult.empty()) _exit(3);
        // The injected failure must be the config.toml publication itself, not
        // an earlier deterministic validation error: an earlier error would
        // also leave the prior file untouched and would not distinguish the
        // truncating baseline from the staged replacement.
        if (waitResult.find("config.toml") == std::string::npos) _exit(6);
        // The close-failure phase must surface through the close-verification
        // branch, not through an earlier write/fsync error.
        if (injectCloseFailure && waitResult.find("close") == std::string::npos) _exit(9);
        comet.stop();
      } catch (const std::exception&) {
        // An exception escaping the public calls is not the bounded write
        // failure this oracle injects; report it as a setup failure instead of
        // allowing the parent to mistake an untouched file for a safe failure.
        _exit(7);
      }
      _exit(0);
    }
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    return status;
  };

  // Phase 1: a bounded write failure surfaces as an error and the prior
  // complete document survives untouched with no staging file left. This is the
  // oracle that fails on the truncating baseline, where config.toml is cut down
  // to the byte limit.
  const int writeFailureStatus = runBoundedChild(true, false);
  REQUIRE(WIFEXITED(writeFailureStatus));
  REQUIRE(WEXITSTATUS(writeFailureStatus) == 0);
  REQUIRE(readFile(configTomlPath) == oldConfigContent);
  REQUIRE(fileSha256(configTomlPath) == oldConfigHash);
  REQUIRE(!std::filesystem::exists(tempPath));
  REQUIRE(std::filesystem::status(configTomlPath).permissions() == priorPermissions);
  REQUIRE(fileSha256(nodeKeyPath) == oldNodeKeyHash);
  REQUIRE(fileSha256(privValidatorKeyPath) == oldPrivValidatorKeyHash);
  REQUIRE(fileSha256(genesisPath) == oldGenesisHash);

  // Phase 2: the close-verification branch. The staged write and fsync succeed,
  // then the close of the staging file is reported as failed. The fixed build
  // must remove the staging file and leave the prior config.toml byte-identical;
  // a close failure that was ignored would rename the staged file over the
  // destination or leak the staging file.
  const int closeFailureStatus = runBoundedChild(true, true);
  REQUIRE(WIFEXITED(closeFailureStatus));
  REQUIRE(WEXITSTATUS(closeFailureStatus) == 0);
  REQUIRE(readFile(configTomlPath) == oldConfigContent);
  REQUIRE(fileSha256(configTomlPath) == oldConfigHash);
  REQUIRE(!std::filesystem::exists(tempPath));
  REQUIRE(std::filesystem::status(configTomlPath).permissions() == priorPermissions);
  REQUIRE(fileSha256(nodeKeyPath) == oldNodeKeyHash);
  REQUIRE(fileSha256(privValidatorKeyPath) == oldPrivValidatorKeyHash);
  REQUIRE(fileSha256(genesisPath) == oldGenesisHash);

  // Phase 3: an abrupt SIGXFSZ termination in the middle of the write leaves
  // the prior complete document untouched. A killed process cannot clean up,
  // so the fixed build may leave a stale staging file behind, but never a
  // partial destination.
  const int interruptionStatus = runBoundedChild(false, false);
  REQUIRE(WIFSIGNALED(interruptionStatus));
  REQUIRE(WTERMSIG(interruptionStatus) == SIGXFSZ);
  REQUIRE(readFile(configTomlPath) == oldConfigContent);
  REQUIRE(fileSha256(configTomlPath) == oldConfigHash);
  REQUIRE(std::filesystem::exists(tempPath));
  REQUIRE(readFile(tempPath) != oldConfigContent);
  REQUIRE(fileSha256(nodeKeyPath) == oldNodeKeyHash);
  REQUIRE(fileSha256(privValidatorKeyPath) == oldPrivValidatorKeyHash);
  REQUIRE(fileSha256(genesisPath) == oldGenesisHash);

  // Phase 4: a later normal run removes the stale staging file left by the
  // interrupted process and publishes a complete new config.toml, parsed back
  // independently, while every other published file stays byte-identical.
  {
    CometListener listener;
    json successOverride = json::object();
    successOverride["moniker"] = std::string("atomic-replace-ok");
    Comet comet(&listener, "", options, successOverride);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  }
  REQUIRE(!std::filesystem::exists(tempPath));
  REQUIRE(fileSha256(configTomlPath) != oldConfigHash);
  const std::string newConfigContent = readFile(configTomlPath);
  REQUIRE(newConfigContent.find("atomic-replace-ok") != std::string::npos);
  toml::table reparsedConfig = toml::parse_file(configTomlPath);
  REQUIRE(reparsedConfig.contains("moniker"));
  REQUIRE(std::filesystem::status(configTomlPath).permissions() == priorPermissions);
  REQUIRE(fileSha256(nodeKeyPath) == oldNodeKeyHash);
  REQUIRE(fileSha256(privValidatorKeyPath) == oldPrivValidatorKeyHash);
  REQUIRE(fileSha256(genesisPath) == oldGenesisHash);
}

// ---------------------------------------------------------------------------
// The atomically replaced config.toml is accepted by the pinned CometBFT node,
// and a restart with the same configuration keeps it byte-identical.
//
// A CONFIGURED-only run publishes a config.toml carrying a timeout_commit
// override. A full pinned-node startup then consumes that already-published
// file, reaches a finalized block, and a second startup from the same home
// leaves the replaced bytes untouched. This closes the positive gap where an
// atomic replacement was only proven to reach CONFIGURED.
//
// This is a CometBFT/network case: it starts the pinned node, RPC and P2P
// listeners and must stay serialized.
// ---------------------------------------------------------------------------
TEST_CASE(
  "Comet atomically replaced config.toml starts and restarts pinned node",
  "[comet-config-atomic-replace-node]"
) {
  const std::string testDumpPath = SDKTestSuite::createTestDumpPath("CometConfigAtomicReplaceNode");
  const int p2pPort = SDKTestSuite::getTestPort();
  const int rpcPort = SDKTestSuite::getTestPort();

  // CometBFT requires a valid hex app_hash once the node actually starts.
  const std::string genesisAppHash =
    "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff";
  // Empty key sentinels select the real disposable keys so the pinned node
  // accepts the published key material.
  const Options options = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, genesisAppHash, p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    "", ""
  );

  const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";

  auto readFile = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
  };
  auto hashFile = [&](const std::string& path) {
    const std::string data = readFile(path);
    return Utils::sha256(Bytes(data.begin(), data.end())).hex(false, false).get();
  };

  const json timeoutOverride = json::parse(R"JSON({"consensus": {"timeout_commit": "2s"}})JSON");

  // Publish the replacement config.toml without starting CometBFT.
  {
    CometListener listener;
    Comet comet(&listener, "", options, timeoutOverride);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  }
  const std::string replacedConfigContent = readFile(configTomlPath);
  REQUIRE(!replacedConfigContent.empty());
  {
    toml::table published = toml::parse_file(configTomlPath);
    toml::table* consensus = published["consensus"].as_table();
    REQUIRE(consensus != nullptr);
    REQUIRE(consensus->at("timeout_commit").value<std::string>().value_or("") == "2s");
  }
  const std::string replacedConfigHash = hashFile(configTomlPath);

  struct AtomicRestartListener : public CometListener {
    std::atomic<bool> gotInitChain{false};
    std::atomic<uint64_t> finalizedHeight{0};
    Bytes expectedAppHash;
    void initChain(
      const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
      const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
    ) override
    {
      appHash = expectedAppHash;
      gotInitChain = true;
    }
    void getCurrentState(uint64_t& height, Bytes& appHash, std::string& appSemVer, uint64_t& appVersion) override
    {
      height = finalizedHeight;
      appHash = expectedAppHash;
      appSemVer = "1.0.0";
      appVersion = 0;
    }
    void incomingBlock(
      std::unique_ptr<CometBlock> block, Bytes& appHash,
      std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
    ) override
    {
      finalizedHeight = block->height;
      appHash = expectedAppHash;
      txResults.resize(block->txs.size());
    }
  };

  auto runFullStartup = [&]() {
    AtomicRestartListener listener;
    listener.expectedAppHash = Hex::toBytes(genesisAppHash);
    Comet comet(&listener, "", options, timeoutOverride);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_ABCI);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::TESTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (listener.finalizedHeight < 1 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(listener.gotInitChain);
    REQUIRE(listener.finalizedHeight >= 1);
    REQUIRE(comet.getStatus());
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  };

  // First full startup consumes the replaced config.toml and the publication
  // path leaves those exact bytes in place.
  runFullStartup();
  REQUIRE(hashFile(configTomlPath) == replacedConfigHash);
  REQUIRE(readFile(configTomlPath) == replacedConfigContent);
  {
    toml::table published = toml::parse_file(configTomlPath);
    toml::table* consensus = published["consensus"].as_table();
    REQUIRE(consensus != nullptr);
    REQUIRE(consensus->at("timeout_commit").value<std::string>().value_or("") == "2s");
  }

  // Restart from the same home: the pinned node accepts the replaced bytes
  // again and the publication path leaves them byte-identical.
  runFullStartup();
  REQUIRE(hashFile(configTomlPath) == replacedConfigHash);
  REQUIRE(readFile(configTomlPath) == replacedConfigContent);
  {
    toml::table published = toml::parse_file(configTomlPath);
    toml::table* consensus = published["consensus"].as_table();
    REQUIRE(consensus != nullptr);
    REQUIRE(consensus->at("timeout_commit").value<std::string>().value_or("") == "2s");
  }
}

// ---------------------------------------------------------------------------
// Isolated later config.toml parse failure must not replace preexisting files.
//
// The unpatched baseline writes the new node_key.json before it parses
// config.toml, so the preexisting node-key hash changes even though the start
// fails with a DATA error. The fixed build parses and validates first and
// leaves every preexisting file byte-identical.
//
// Socket-free: the run pauses at CONFIGURED and never starts CometBFT, RPC or
// P2P listeners. This is a unit test and may run in parallel.
// ---------------------------------------------------------------------------
TEST_CASE(
  "Comet later config.toml parse failure preserves preexisting files",
  "[comet-config-prevalidate-files-later-parse]"
) {
  const std::string testDumpPath = SDKTestSuite::createTestDumpPath("CometConfigPrevalidateFilesLaterParse");
  const int p2pPort = SDKTestSuite::getTestPort();
  const int rpcPort = SDKTestSuite::getTestPort();

  const std::string oldNodeSentinel = "BDK_LATER_PARSE_OLD_NODE_KEY";
  const std::string oldValidatorSentinel = "BDK_LATER_PARSE_OLD_VALIDATOR_KEY";
  const std::string newNodeSentinel = "BDK_LATER_PARSE_NEW_NODE_KEY";
  const std::string newValidatorSentinel = "BDK_LATER_PARSE_NEW_VALIDATOR_KEY";
  const std::string oldGenesisSentinel = "BDK_LATER_PARSE_OLD_APP_HASH";
  // A valid hex app_hash keeps this case independent of any genesis-hex check
  // that might run before the config.toml parse in a future implementation.
  const std::string newGenesisAppHash =
    "ccddeeff00112233445566778899aabbccddeeff00112233445566778899aabb";

  const Options oldOptions = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, oldGenesisSentinel, p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    oldNodeSentinel, oldValidatorSentinel
  );
  const Options newOptions = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, newGenesisAppHash, p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    newNodeSentinel, newValidatorSentinel
  );

  const std::string configTomlPath = oldOptions.getRootPath() + "/comet/config/config.toml";
  const std::string nodeKeyPath = oldOptions.getRootPath() + "/comet/config/node_key.json";
  const std::string privValidatorKeyPath = oldOptions.getRootPath() + "/comet/config/priv_validator_key.json";
  const std::string genesisPath = oldOptions.getRootPath() + "/comet/config/genesis.json";

  auto readFile = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
  };
  auto hashFile = [&](const std::string& path) {
    const std::string data = readFile(path);
    return Utils::sha256(Bytes(data.begin(), data.end())).hex(false, false).get();
  };

  // Seed the disposable home with the old sentinels and stop at CONFIGURED.
  {
    CometListener listener;
    Comet comet(&listener, "", oldOptions);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  }
  REQUIRE(readFile(nodeKeyPath).find(oldNodeSentinel) != std::string::npos);
  REQUIRE(readFile(privValidatorKeyPath).find(oldValidatorSentinel) != std::string::npos);
  REQUIRE(readFile(genesisPath).find(oldGenesisSentinel) != std::string::npos);

  const std::string oldNodeKeyHash = hashFile(nodeKeyPath);
  const std::string oldPrivValidatorKeyHash = hashFile(privValidatorKeyPath);
  const std::string oldGenesisHash = hashFile(genesisPath);

  // Make the *first* deterministic failure the config.toml parse itself. The
  // invalid bytes become the preexisting baseline that must survive the error.
  {
    std::ofstream out(configTomlPath, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    out << "[broken\n";
    out.close();
    REQUIRE(!out.fail());
  }
  const std::string brokenConfigHash = hashFile(configTomlPath);

  {
    CometListener listener;
    Comet comet(&listener, "", newOptions);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) != "");
    REQUIRE(comet.getState() != CometState::CONFIGURED);
    REQUIRE(comet.getErrorCode() == CometError::DATA);
    comet.stop();
  }
  REQUIRE(hashFile(configTomlPath) == brokenConfigHash);
  REQUIRE(hashFile(nodeKeyPath) == oldNodeKeyHash);
  REQUIRE(hashFile(privValidatorKeyPath) == oldPrivValidatorKeyHash);
  REQUIRE(hashFile(genesisPath) == oldGenesisHash);
}

// ---------------------------------------------------------------------------
// Full pinned-CometBFT start and restart after a seeded old home.
//
// The CONFIGURED phase seeds disposable old key/genesis sentinels. A real full
// startup then publishes the intended valid key/genesis/TOML set (the real
// disposable key at index 0, a distinct valid hex genesis app_hash and a
// timeout_commit override), reaches a finalized block, and a second start from
// the same home leaves all four published files byte-identical.
//
// This is a CometBFT/network case: it starts the pinned node, RPC and P2P
// listeners and must stay serialized.
// ---------------------------------------------------------------------------
TEST_CASE(
  "Comet config prevalidation publishes and restarts pinned node",
  "[comet-config-prevalidate-files-startup]"
) {
  const std::string testDumpPath = SDKTestSuite::createTestDumpPath("CometConfigPrevalidateFilesStartup");
  const int p2pPort = SDKTestSuite::getTestPort();
  const int rpcPort = SDKTestSuite::getTestPort();

  const std::string oldNodeSentinel = "BDK_STARTUP_OLD_NODE_KEY";
  const std::string oldValidatorSentinel = "BDK_STARTUP_OLD_VALIDATOR_KEY";
  const std::string oldGenesisSentinel = "BDK_STARTUP_OLD_APP_HASH";
  // CometBFT requires a valid hex app_hash once the node actually starts.
  const std::string newGenesisAppHash =
    "aabbccddeeff00112233445566778899aabbccddeeff00112233445566778899";

  const Options oldOptions = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, oldGenesisSentinel, p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    oldNodeSentinel, oldValidatorSentinel
  );
  // Empty key sentinels select the real disposable key at index 0 so the
  // pinned node accepts the published key material.
  const Options options = SDKTestSuite::getOptionsForTest(
    testDumpPath, false, newGenesisAppHash, p2pPort, rpcPort, 0, 1, {}, 0, 1000, "1s", "0s", -1, {},
    "", ""
  );

  const std::string configTomlPath = options.getRootPath() + "/comet/config/config.toml";
  const std::string nodeKeyPath = options.getRootPath() + "/comet/config/node_key.json";
  const std::string privValidatorKeyPath = options.getRootPath() + "/comet/config/priv_validator_key.json";
  const std::string genesisPath = options.getRootPath() + "/comet/config/genesis.json";

  auto readFile = [](const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
  };
  auto hashFile = [&](const std::string& path) {
    const std::string data = readFile(path);
    return Utils::sha256(Bytes(data.begin(), data.end())).hex(false, false).get();
  };

  // Seed the old sentinels at CONFIGURED, before CometBFT is ever started.
  {
    CometListener listener;
    Comet comet(&listener, "", oldOptions);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    REQUIRE(comet.getState() == CometState::CONFIGURED);
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  }
  REQUIRE(readFile(nodeKeyPath).find(oldNodeSentinel) != std::string::npos);
  REQUIRE(readFile(privValidatorKeyPath).find(oldValidatorSentinel) != std::string::npos);
  REQUIRE(readFile(genesisPath).find(oldGenesisSentinel) != std::string::npos);
  const std::string oldConfigHash = hashFile(configTomlPath);
  const std::string oldNodeKeyHash = hashFile(nodeKeyPath);
  const std::string oldPrivValidatorKeyHash = hashFile(privValidatorKeyPath);
  const std::string oldGenesisHash = hashFile(genesisPath);

  struct PrevalidateStartupListener : public CometListener {
    std::atomic<bool> gotInitChain{false};
    std::atomic<uint64_t> finalizedHeight{0};
    Bytes expectedAppHash;
    void initChain(
      const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
      const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
    ) override
    {
      appHash = expectedAppHash;
      gotInitChain = true;
    }
    void getCurrentState(uint64_t& height, Bytes& appHash, std::string& appSemVer, uint64_t& appVersion) override
    {
      height = finalizedHeight;
      appHash = expectedAppHash;
      appSemVer = "1.0.0";
      appVersion = 0;
    }
    void incomingBlock(
      std::unique_ptr<CometBlock> block, Bytes& appHash,
      std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
    ) override
    {
      finalizedHeight = block->height;
      appHash = expectedAppHash;
      txResults.resize(block->txs.size());
    }
  };

  const json timeoutOverride = json::parse(R"JSON({"consensus": {"timeout_commit": "2s"}})JSON");
  auto runFullStartup = [&]() {
    PrevalidateStartupListener listener;
    listener.expectedAppHash = Hex::toBytes(newGenesisAppHash);
    Comet comet(&listener, "", options, timeoutOverride);
    comet.setPauseState(CometState::CONFIGURED);
    REQUIRE(comet.start());
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_ABCI);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::STARTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    comet.setPauseState(CometState::TESTED_COMET);
    REQUIRE(comet.waitPauseState(20000) == "");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (listener.finalizedHeight < 1 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(listener.gotInitChain);
    REQUIRE(listener.finalizedHeight >= 1);
    REQUIRE(comet.getStatus());
    comet.stop();
    REQUIRE(comet.getState() == CometState::STOPPED);
  };

  runFullStartup();
  // The intended valid set replaced every old sentinel and is now published.
  REQUIRE(readFile(nodeKeyPath).find(oldNodeSentinel) == std::string::npos);
  REQUIRE(readFile(privValidatorKeyPath).find(oldValidatorSentinel) == std::string::npos);
  REQUIRE(readFile(genesisPath).find(oldGenesisSentinel) == std::string::npos);
  REQUIRE(readFile(genesisPath).find(newGenesisAppHash) != std::string::npos);
  {
    toml::table published = toml::parse_file(configTomlPath);
    toml::table* consensus = published["consensus"].as_table();
    REQUIRE(consensus != nullptr);
    REQUIRE(consensus->at("timeout_commit").value<std::string>().value_or("") == "2s");
  }
  const std::string publishedConfigHash = hashFile(configTomlPath);
  const std::string publishedNodeKeyHash = hashFile(nodeKeyPath);
  const std::string publishedPrivValidatorKeyHash = hashFile(privValidatorKeyPath);
  const std::string publishedGenesisHash = hashFile(genesisPath);
  REQUIRE(publishedConfigHash != oldConfigHash);
  REQUIRE(publishedNodeKeyHash != oldNodeKeyHash);
  REQUIRE(publishedPrivValidatorKeyHash != oldPrivValidatorKeyHash);
  REQUIRE(publishedGenesisHash != oldGenesisHash);

  // Restart from the same home with the identical configuration: the pinned
  // node accepts the published bytes again with no key/genesis rotation.
  runFullStartup();
  REQUIRE(hashFile(configTomlPath) == publishedConfigHash);
  REQUIRE(hashFile(nodeKeyPath) == publishedNodeKeyHash);
  REQUIRE(hashFile(privValidatorKeyPath) == publishedPrivValidatorKeyHash);
  REQUIRE(hashFile(genesisPath) == publishedGenesisHash);
}

// Regression oracle for the activation-bound block resource budget
// in InitChain. The real CometImpl InitChain ABCI
// handler is invoked directly (no network, no CometBFT process). The response
// must advertise the exact custom CometBFT consensus block parameters shared by
// BDK admission, proposal/finalize preflight, EVMC and RPC: gas 30000000 and a
// separate byte limit of 104857600. The values are literals so this same source
// compiles against the unpatched baseline, where InitChain leaves the block
// parameters at the proto defaults and this oracle fails behaviorally.
TEST_CASE("InitChain binds exact custom Comet block consensus parameters",
          "[block-resource-budget][consensus-params-budget]") {
  struct ConsensusParamsListener : CometListener {
    void initChain(
      const uint64_t, const std::string&, const Bytes&,
      const uint64_t, const std::vector<CometValidatorUpdate>&, Bytes& appHash
    ) override {
      appHash.clear();
    }
  };

  const std::string root = SDKTestSuite::createTestDumpPath(
    "BlockResourceBudgetConsensusParams");
  Options options = SDKTestSuite::getOptionsForTest(root);
  ConsensusParamsListener listener;
  Comet comet(&listener, "", options);
  ABCIHandler* handler = reinterpret_cast<ABCIHandler*>(comet.impl_.get());
  REQUIRE(handler != nullptr);

  tendermint::abci::RequestInitChain req;
  req.set_chain_id("block-resource-budget-consensus-params");
  req.set_initial_height(1);
  req.mutable_time()->set_seconds(1700000000LL);
  req.mutable_time()->set_nanos(0);
  tendermint::abci::ResponseInitChain res;
  handler->init_chain(req, &res);

  const auto& block = res.consensus_params().block();
  CHECK(block.max_gas() == 30000000);
  CHECK(block.max_bytes() == 104857600);
  // The byte limit and the gas budget stay independent, not aliased.
  CHECK(block.max_gas() != block.max_bytes());
}

// Genesis-supplied consensus parameters must never widen or narrow the
// activation-bound block budget. The default test genesis advertises an
// unlimited gas profile (max_gas=-1) and a separate byte limit; a finite
// custom profile must be handled the same way. The real CometImpl InitChain
// ABCI handler is invoked directly, so this is a behavioral oracle rather than
// a textual check.
TEST_CASE("InitChain overrides genesis-supplied unlimited and finite block params [block-resource-budget]",
          "[block-resource-budget][consensus-params-budget]") {
  struct GenesisParamsListener : CometListener {
    void initChain(
      const uint64_t, const std::string&, const Bytes&,
      const uint64_t, const std::vector<CometValidatorUpdate>&, Bytes& appHash
    ) override {
      appHash.clear();
    }
  };

  const auto initWith = [](const int64_t maxGas, const int64_t maxBytes) {
    const std::string root = SDKTestSuite::createTestDumpPath(
      "BlockResourceBudgetGenesisParams" + std::to_string(maxGas));
    Options options = SDKTestSuite::getOptionsForTest(root);
    GenesisParamsListener listener;
    Comet comet(&listener, "", options);
    ABCIHandler* handler = reinterpret_cast<ABCIHandler*>(comet.impl_.get());
    if (handler == nullptr) {
      throw std::runtime_error("ABCI handler unavailable");
    }
    tendermint::abci::RequestInitChain req;
    req.set_chain_id("block-resource-budget-genesis-params");
    req.set_initial_height(1);
    req.mutable_time()->set_seconds(1700000000LL);
    req.mutable_time()->set_nanos(0);
    req.mutable_consensus_params()->mutable_block()->set_max_gas(maxGas);
    req.mutable_consensus_params()->mutable_block()->set_max_bytes(maxBytes);
    tendermint::abci::ResponseInitChain res;
    handler->init_chain(req, &res);
    return res;
  };

  SECTION("unlimited genesis max_gas=-1 still binds the activation budget") {
    const auto res = initWith(-1, 22020096);
    CHECK(res.consensus_params().block().max_gas() == 30000000);
    CHECK(res.consensus_params().block().max_bytes() == 104857600);
  }

  SECTION("finite genesis custom params are replaced by the activation budget") {
    const auto res = initWith(12345678, 7654321);
    CHECK(res.consensus_params().block().max_gas() == 30000000);
    CHECK(res.consensus_params().block().max_bytes() == 104857600);
  }
}


