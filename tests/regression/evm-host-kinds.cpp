#include "libs/catch2/catch_amalgamated.hpp"

#include "bytes/cast.h"
#include "bytes/hex.h"
#include "contract/common.h"
#include "contract/evmcontractexecutor.h"
#include "contract/executioncontext.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/evmcconv.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <type_traits>
#include <vector>

// Tests only, no source change.
//
// Selected EVM host environment profile v1
// (EvmContractExecutor::get_tx_context, executeEvmcMessage and every State
// ExecutionContext: block, eth_call, estimate). Every evmc_tx_context field
// and the revision are asserted per height by [evm-host-profile]; the
// opcode-visible fields also through signed, persisted and replayed frames.
//
//   evmc_tx_context field  opcode        value (heights <= 10 and >= 11)               decision
//   tx_gas_price           GASPRICE      FeeProfile v1 price, 2.5 gwei                  fixed burned price, no priority fee
//   tx_origin              ORIGIN        signed transaction sender                      -
//   block_coinbase         COINBASE      Ethereum address of the Comet proposer         -
//   block_number           NUMBER        block height                                   -
//   block_timestamp        TIMESTAMP     native block microseconds                      microseconds, where Ethereum has seconds
//   block_gas_limit        GASLIMIT      block budget 30,000,000                        2^24 per-tx cap at >= 11 is admission only
//   block_prev_randao      PREVRANDAO    0                                              fixed value
//   chain_id               CHAINID       node option chain id                           -
//   block_base_fee         BASEFEE       FeeProfile v1 price, 2.5 gwei                  fixed price
//   blob_base_fee          BLOBBASEFEE   0                                              exclusion: no blob fee market
//   blob_hashes/_count     BLOBHASH(i)   nullptr/0, BLOBHASH reads 0                    exclusion: type-2 only, no blobs
//   block_slot_number      (none)        0                                              exclusion: no Prague/Osaka opcode reads it
//   (get_block_hash)       BLOCKHASH     eligible ancestor hash, else 0                 -
//   revision               -             EVMC_PRAGUE at <= 10, EVMC_OSAKA at >= 11      -
//   (message state_gas)    -             nonzero rejected (no state-gas budget)         exclusion
//
// Unsupported EVMC call kinds. EVMC ABI 19 defines kinds 0..4 only. The
// pinned evmone v0.24 builds host messages only in instructions_calls.cpp
// through the consteval to_call_kind (CALL/STATICCALL -> 0, CALLCODE -> 2,
// DELEGATECALL -> 1, CREATE -> 3, CREATE2 -> 4); BDK builds them only in
// getEvmcKind (typed, 0..4) and TxBlock::txToMessage (CALL/CREATE). A signed
// type-2 transaction therefore cannot produce kinds 5, 6, 7 or any other value.
// The direct cases below feed those kinds to the host over state rebuilt from
// persisted snapshot images. Out-of-range values are written with memcpy so
// that the test itself performs no out-of-range enum conversion.

static_assert(EVMC_ABI_VERSION == 19);
static_assert(EVMC_CALL == 0 && EVMC_DELEGATECALL == 1 && EVMC_CALLCODE == 2 &&
              EVMC_CREATE == 3 && EVMC_CREATE2 == 4);

namespace TEvmHostKinds {

constexpr uint64_t budget = 30'000'000;
constexpr uint64_t price = 2'500'000'000ULL;
constexpr uint64_t transactionGas = 2'000'000;
constexpr uint64_t txValue = 100;
const PrivKey signingKey(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signingKey));
const PrivKey validatorKey(Hash(uint256_t(2)));
const Bytes validator = Secp256k1::toPub(validatorKey).asBytes();
const Address validatorEth = Secp256k1::toAddress(Secp256k1::toUPub(validatorKey));

// Probe P (240 bytes). Calldata byte 0 is a tag k, byte 1 a mode m. P writes
// 15 environment words to memory: CHAINID, NUMBER, TIMESTAMP, GASLIMIT,
// ORIGIN, COINBASE, GASPRICE, BASEFEE, PREVRANDAO, BLOBBASEFEE, BLOBHASH(0),
// BLOCKHASH(NUMBER-1), ADDRESS, CALLER, CALLVALUE. If m == 0 it also stores
// word i at slot k*32+i of the executing storage context. It returns the 480
// bytes. As initcode (empty calldata) it stores at slots 0..14 of the new
// account and deploys the 480 bytes as runtime.
const Bytes probeRuntime = Hex::toBytes(
  "46610000524361002052426100405245610060523261008052416100a0523a6100c052486100e05244610100524a61012052"
  "5f49610140526001430340610160523061018052336101a052346101c05260013560f81c6100ea575f3560f81c60051b6100"
  "005181600001556100205181600101556100405181600201556100605181600301556100805181600401556100a051816005"
  "01556100c05181600601556100e05181600701556101005181600801556101205181600901556101405181600a0155610160"
  "5181600b01556101805181600c01556101a05181600d01556101c05181600e0155505b6101e05ff3");

// Driver D (349 bytes). Calldata byte 0 is an operation, bytes 1..20 P's
// address. 1: CALL P value 5, input (1,0). 2: CALLCODE P value 7, input
// (2,0). 3: DELEGATECALL P, input (3,0). 4: STATICCALL P, input (4,1), then D
// stores the 15 returned words at slots 0x80..0x8e. Operations 1..4 store
// the child success flag at slot 0xf0+op. 5: CREATE value 9 with P's code as
// initcode, created address at slot 0xa0. 6: CREATE2 value 9, salt NUMBER,
// P's code as initcode, created address at slot 0xc0.
const Bytes driverRuntime = Hex::toBytes(
  "5f3560f81c806001146100365780600214610057578060031461007857806004146100975780600514610128578060061461"
  "014257fe5b60015f5360006001536101e061010060025f600560013560601c5af1610121565b60025f5360006001536101e0"
  "61010060025f600760013560601c5af2610121565b60035f5360006001536101e061010060025f60013560601c5af4610121"
  "565b60045f5360016001536101e061010060025f60013560601c5afa8160f0015561010051608055610120516081556101"
  "40516082556101605160835561018051608455"
  "6101a0516085556101c0516086556101e051608755610200516088556102205160895561024051608a5561026051608b55"
  "61028051608c556102a051608d556102c051608e55005b8160f00155005b60013560601c3b805f5f60013560601c3c5f60"
  "09f060a055005b4360013560601c3b805f5f60013560601c3c5f6009f560c05500");

Bytes initFor(const Bytes& runtime) {
  const auto hi = uint8_t(runtime.size() >> 8), lo = uint8_t(runtime.size());
  Bytes init{0x61, hi, lo, 0x61, 0x00, 0x0d, 0x5f, 0x39, 0x61, hi, lo, 0x5f, 0xf3};
  Utils::appendBytes(init, runtime);
  return init;
}

const Address probe = generateContractAddress(uint64_t(0), sender);
const Address driver = generateContractAddress(uint64_t(1), sender);

Bytes word(const uint256_t& value) { return Utils::makeBytes(UintConv::uint256ToBytes(value)); }
Bytes addressWord(const Address& address) {
  Bytes result(12, 0);
  Utils::appendBytes(result, address.asBytes());
  return result;
}

struct Signed {
  std::optional<Address> to;
  Bytes data;
  uint64_t value;
};

struct Outcome {
  std::vector<bool> succeeded;
  std::vector<uint64_t> gas;
  bool operator==(const Outcome&) const = default;
};

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {}

  State& state() { return chain.state(); }

  std::shared_ptr<FinalizedBlock> block(const std::vector<Signed>& calls) {
    const uint64_t height = state().getHeight() + 1;
    uint64_t nonce = state().getNativeNonce(sender);
    std::vector<std::shared_ptr<TxBlock>> txs;
    for (const auto& item : calls) {
      const TxBlock tx(item.to, sender, item.data, options.getChainID(), nonce++,
                       item.value, 0, price, transactionGas, signingKey, {});
      txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    }
    return std::make_shared<FinalizedBlock>(
      Address(Comet::getCometAddressFromPubKey(validator)),
      Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height)), Hash{});
  }

  Outcome apply(const FinalizedBlock& block) {
    Outcome outcome;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(block, outcome.succeeded, outcome.gas, updates);
    REQUIRE(outcome.succeeded.size() == block.getTxs().size());
    REQUIRE(outcome.gas.size() == block.getTxs().size());
    for (size_t i = 0; i < outcome.gas.size(); ++i) {
      const auto receipt = chain.storage().getTxAdditionalData(block.getTxs().at(i)->hash());
      REQUIRE(receipt.has_value());
      CHECK(receipt->succeeded == outcome.succeeded[i]);
      CHECK(receipt->gasUsed == outcome.gas[i]);
    }
    return outcome;
  }

  std::string snapshot(const std::string& label) {
    auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }
};

std::map<Bytes, Bytes> rows(const std::string& path, const Bytes& prefix = Bytes{}) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> result;
  for (const auto& row : db.getBatch(prefix)) result.emplace(row.key, row.value);
  return result;
}

void sameRows(const std::string& replayPath, const std::string& originalPath) {
  const auto replayRows = rows(replayPath);
  const auto originalRows = rows(originalPath);
  INFO("replay snapshot: " << replayPath);
  REQUIRE(replayRows.size() == originalRows.size());
  CHECK(static_cast<bool>(replayRows == originalRows));
}

Bytes slot(const std::string& path, const Address& account, uint64_t index) {
  const DB image(path, DB::OpenMode::ReadOnly);
  Bytes value = image.get(Utils::makeBytes(bytes::join(account, Hash(uint256_t(index)))), DBPrefix::vmStorage);
  if (value.empty()) value.resize(32, 0);
  return value;
}

Bytes operation(uint8_t op) {
  Bytes data{op};
  Utils::appendBytes(data, probe.asBytes());
  return data;
}

std::vector<Signed> operations() {
  std::vector<Signed> calls;
  for (uint8_t op = 1; op <= 6; ++op) calls.push_back({driver, operation(op), txValue});
  return calls;
}

// The 15 words of the selected profile for one frame, independent of any
// production helper.
std::vector<Bytes> expectedWords(const Options& options, uint64_t height, const Bytes& previousHash,
                                 const Address& self, const Address& caller, uint64_t value) {
  return {
    word(options.getChainID()), word(height), word(1'700'000'000'000'000ULL + height), word(budget),
    addressWord(sender), addressWord(validatorEth), word(price), word(price),
    word(0), word(0), word(0), previousHash,
    addressWord(self), addressWord(caller), word(value)
  };
}

struct Frame {
  const char* kind;
  Address storageAccount;
  uint64_t base;
  Address self;
  Address caller;
  uint64_t value;
};

// Every supported kind reached from a signed transaction at one height.
// CREATE uses the driver nonce, CREATE2 the height as salt.
void checkKinds(const std::string& image, const Options& options, uint64_t height,
                const Bytes& previousHash, uint64_t createNonce) {
  CAPTURE(image, height);
  const Address created = generateContractAddress(createNonce, driver);
  const Address created2 = generateContractAddress(driver, Hash(uint256_t(height)), probeRuntime);
  CHECK(slot(image, driver, 0xa0) == addressWord(created));
  CHECK(slot(image, driver, 0xc0) == addressWord(created2));
  for (uint64_t op = 1; op <= 4; ++op) CHECK(slot(image, driver, 0xf0 + op) == word(1));
  const std::array<Frame, 6> frames{{
    {"CALL", probe, 0x20, probe, driver, 5},
    {"CALLCODE", driver, 0x40, driver, driver, 7},
    {"DELEGATECALL", driver, 0x60, driver, sender, txValue},
    {"STATICCALL", driver, 0x80, probe, driver, 0},
    {"CREATE", created, 0x00, created, driver, 9},
    {"CREATE2", created2, 0x00, created2, driver, 9},
  }};
  for (const auto& frame : frames) {
    CAPTURE(frame.kind);
    const auto expected = expectedWords(options, height, previousHash, frame.self, frame.caller, frame.value);
    for (uint64_t i = 0; i < expected.size(); ++i) {
      CAPTURE(i);
      CHECK(slot(image, frame.storageAccount, frame.base + i) == expected[i]);
    }
  }
}

struct History {
  Node original{"hostOriginal"};
  std::shared_ptr<FinalizedBlock> deployment, ten, eleven;
  Outcome deploymentOutcome, tenOutcome, elevenOutcome;
  std::string nine, tenImage, elevenImage;

  History() {
    original.state().initChain(8, 1'700'000'000ULL, {{validator, 10}});
    original.state().setBalance(sender, uint256_t("1000000000000000000000"));
    deployment = original.block({{std::nullopt, initFor(probeRuntime), 0}, {std::nullopt, initFor(driverRuntime), 0}});
    REQUIRE(deployment->getNHeight() == 9);
    deploymentOutcome = original.apply(*deployment);
    REQUIRE((deploymentOutcome.succeeded == std::vector<bool>{true, true}));
    REQUIRE(original.state().getContractCode(probe) == probeRuntime);
    REQUIRE(original.state().getContractCode(driver) == driverRuntime);
    nine = original.snapshot("height-nine");

    ten = original.block(operations());
    REQUIRE(ten->getNHeight() == 10);
    tenOutcome = original.apply(*ten);
    CHECK(tenOutcome.succeeded == std::vector<bool>(6, true));
    tenImage = original.snapshot("height-ten");

    eleven = original.block(operations());
    REQUIRE(eleven->getNHeight() == 11);
    elevenOutcome = original.apply(*eleven);
    CHECK(elevenOutcome.succeeded == std::vector<bool>(6, true));
    elevenImage = original.snapshot("height-eleven");
  }
};

// State rebuilt from a persisted snapshot image, following State's loader
// (accounts, EVM code linked by hash, storage rows, occupancy).
struct Containers {
  ExecutionContext::Storage storage;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;

  void install(const Address& at, const Bytes& runtime) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::EVM;
    account->code = std::make_shared<Bytes>(runtime);
    account->codeHash = Utils::sha3(runtime);
    code.emplace(account->codeHash, account->code);
    accounts.emplace(at, std::move(account));
  }
};

struct Reloaded : Containers {
  explicit Reloaded(const std::string& path) {
    const DB image(path, DB::OpenMode::ReadOnly);
    for (const auto& entry : image.getBatch(DBPrefix::evmContracts)) {
      REQUIRE(entry.key.size() == 32);
      code[Hash(entry.key)] = std::make_shared<Bytes>(entry.value);
    }
    for (const auto& entry : image.getBatch(DBPrefix::nativeAccounts)) {
      REQUIRE(entry.key.size() == 20);
      accounts.emplace(Address(entry.key), entry.value);
    }
    for (auto& [address, account] : accounts) {
      if (account->contractType == ContractType::EVM) {
        const auto it = code.find(account->codeHash);
        REQUIRE(it != code.end());
        account->code = it->second;
      }
    }
    for (const auto& entry : image.getBatch(DBPrefix::vmStorage)) {
      REQUIRE(entry.key.size() == 52);
      Address address(entry.key | std::views::take(20));
      Hash key(entry.key | std::views::drop(20));
      storage.emplace(StorageKeyView(address, key), entry.value);
    }
    occupancy = ExecutionContext::buildStorageOccupancy(storage);
  }

  std::map<Bytes, Bytes> accountRows() const {
    std::map<Bytes, Bytes> result;
    for (const auto& [address, account] : accounts) result.emplace(address.asBytes(), account->serialize());
    return result;
  }
  std::map<Bytes, Bytes> storageRows() const {
    std::map<Bytes, Bytes> result;
    for (const auto& [key, value] : storage) {
      result.emplace(Utils::makeBytes(bytes::join(key.first, key.second)), Utils::makeBytes(value));
    }
    return result;
  }
};

struct HostHarnessW4 {
  Containers& state;
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  std::shared_ptr<ExecutionContext::BlockHashHistory> history;
  ExecutionContext context;
  EvmContractExecutor executor;
  unsigned dispatched = 0;

  static std::shared_ptr<ExecutionContext::BlockHashHistory> historyFor(uint64_t height) {
    auto result = std::make_shared<ExecutionContext::BlockHashHistory>();
    result->baseHeight = height > 9 ? 8 : height - 1;
    for (uint64_t number = result->baseHeight + 1; number < height; ++number) result->blocks.emplace_back(number, Hash(uint256_t(0x900 + number)));
    return result;
  }

  HostHarnessW4(Containers& reloaded, uint64_t height)
    : state(reloaded), history(historyFor(height)),
      context(ExecutionContext::Builder().storage(state.storage).storageOccupancy(state.occupancy)
        .accounts(state.accounts).contracts(state.contracts).evmContracts(state.code)
        .blockGasLimit(int64_t(budget)).blockNumber(int64_t(height)).blockTimestamp(1'700'000'000'000'000LL + int64_t(height))
        .txIndex(0).blockCoinbase(validatorEth).txOrigin(sender).blockHash(Hash(uint256_t(height)))
        .blockHashHistory(history).txHash(Hash{}).chainId(uint256_t(8080)).txGasPrice(uint256_t(price)).build()),
      executor(AnyEncodedMessageHandler::from(*this), context, vm.get(), IndexingMode::RPC_TRACE) {
    REQUIRE(vm);
  }

  template<concepts::CallMessage M> Bytes onMessage(M& msg) { ++dispatched; return executor.execute(msg); }
  template<concepts::CreateMessage M> Address onMessage(M& msg) { ++dispatched; return executor.execute(msg); }
};

// Records the revision the host selects for each frame.
struct RevisionVM : evmc_vm {
  std::vector<evmc_revision> seen;
  RevisionVM() : evmc_vm{} {
    execute = [](evmc_vm* raw, const evmc_host_interface*, evmc_host_context*, evmc_revision revision,
                 const evmc_message* message, const uint8_t*, size_t) noexcept {
      static_cast<RevisionVM*>(raw)->seen.push_back(revision);
      evmc_result result{};
      result.status_code = EVMC_SUCCESS;
      result.gas_left = message->gas;
      return result;
    };
  }
};

evmc_message rawKindMessage(uint32_t rawKind, bool staticFlag, const Bytes& input) {
  evmc_message message{};
  static_assert(sizeof(message.kind) == sizeof(rawKind));
  static_assert(std::is_trivially_copyable_v<evmc_message>);
  std::memcpy(&message.kind, &rawKind, sizeof(rawKind));
  message.flags = staticFlag ? EVMC_STATIC : 0;
  message.depth = 3;
  message.gas = 1'000'000;
  message.sender = bytes::cast<evmc_address>(sender);
  message.recipient = bytes::cast<evmc_address>(driver);
  message.code_address = bytes::cast<evmc_address>(probe);
  message.value.bytes[31] = 9;
  message.input_data = input.data();
  message.input_size = input.size();
  return message;
}

} // namespace TEvmHostKinds

TEST_CASE("Signed CALL, CALLCODE, DELEGATECALL, STATICCALL, CREATE and CREATE2 frames read the selected environment at heights 10, 11 and 12 and replay from persisted images",
          "[regression][evm-host-signed-kinds]") {
  using namespace TEvmHostKinds;
  History history;
  auto& original = history.original;
  const auto& options = original.options;

  // Height 10 (Prague): BLOCKHASH(9) is the processed deployment block.
  checkKinds(history.tenImage, options, 10, Utils::makeBytes(history.deployment->getHash()), 1);
  // Height 11 (Osaka): the same kinds, now reading BLOCKHASH(10).
  checkKinds(history.elevenImage, options, 11, Utils::makeBytes(history.ten->getHash()), 3);
  // Gas differs only by storage transitions; both heights succeed on every kind.
  CHECK(history.tenOutcome.gas.size() == history.elevenOutcome.gas.size());

  // A node restored from the height-9 image replays heights 10 and 11 with
  // identical receipts and identical persisted rows.
  {
    Node replay("hostFromNine");
    replay.state().loadSnapshot(history.nine, false);
    REQUIRE(replay.state().getHeight() == 9);
    CHECK(replay.apply(*history.ten) == history.tenOutcome);
    sameRows(replay.snapshot("height-ten"), history.tenImage);
    CHECK(replay.apply(*history.eleven) == history.elevenOutcome);
    sameRows(replay.snapshot("height-eleven"), history.elevenImage);
  }
  // A node restored from the height-10 image replays height 11.
  {
    Node replay("hostFromTen");
    replay.state().loadSnapshot(history.tenImage, false);
    REQUIRE(replay.state().getHeight() == 10);
    CHECK(replay.apply(*history.eleven) == history.elevenOutcome);
    sameRows(replay.snapshot("height-eleven"), history.elevenImage);
  }
  // Height-11 persisted continuation: a node restored from the height-11
  // image and the original node execute height 12 identically.
  const auto twelve = original.block(operations());
  REQUIRE(twelve->getNHeight() == 12);
  const auto twelveOutcome = original.apply(*twelve);
  CHECK(twelveOutcome.succeeded == std::vector<bool>(6, true));
  const auto twelveImage = original.snapshot("height-twelve");
  checkKinds(twelveImage, options, 12, Utils::makeBytes(history.eleven->getHash()), 5);
  {
    Node continuation("hostFromEleven");
    continuation.state().loadSnapshot(history.elevenImage, false);
    REQUIRE(continuation.state().getHeight() == 11);
    CHECK(continuation.apply(*twelve) == twelveOutcome);
    const auto image = continuation.snapshot("height-twelve");
    sameRows(image, twelveImage);
    checkKinds(image, continuation.options, 12, Utils::makeBytes(history.eleven->getHash()), 5);
  }
}

TEST_CASE("Unsupported and out-of-range EVMC kinds fail deterministically over state reloaded from persisted images at heights 10 and 11",
          "[regression][evm-host-unsupported-reload]") {
  using namespace TEvmHostKinds;
  History history;
  const Bytes input{0x03, 0x01};
  // 5, 6 and 7 lie inside the enum's value range; the others do not and are
  // written byte-wise. None is a defined EVMC ABI 19 kind.
  const std::array<uint32_t, 7> kinds{5, 6, 7, 8, 0xff, 0x7fffffff, 0xffffffff};
  const std::array<std::pair<const char*, std::string>, 2> images{{
    {"height-ten", history.tenImage}, {"height-eleven", history.elevenImage}}};
  for (const auto& [label, image] : images) {
    for (const uint64_t height : {10u, 11u}) {
      DYNAMIC_SECTION("image=" << label << " height=" << height) {
        Reloaded reloaded(image);
        REQUIRE(reloaded.accounts.contains(probe));
        REQUIRE(reloaded.accounts.contains(driver));
        const auto accountsBefore = reloaded.accountRows();
        const auto storageBefore = reloaded.storageRows();
        HostHarnessW4 host(reloaded, height);
        for (const uint32_t kind : kinds) for (const bool staticFlag : {false, true}) for (const bool inherited : {false, true}) {
          CAPTURE(kind, staticFlag, inherited);
          const auto message = rawKindMessage(kind, staticFlag, input);
          for (int repeat = 0; repeat < 3; ++repeat) {
            {
              ExecutionContext::ReadOnlyFrame outer(host.context, inherited);
              const auto result = host.executor.call(message);
              CHECK(result.status_code == EVMC_FAILURE);
              CHECK(result.gas_left == 0);
              CHECK(result.gas_refund == 0);
              CHECK(result.output_size == 0);
              CHECK(result.output_data == nullptr);
              CHECK(host.context.isReadOnly() == inherited);
            }
            CHECK_FALSE(host.context.isReadOnly());
            CHECK(host.dispatched == 0);
            CHECK(host.context.getEvents().empty());
          }
        }
        CHECK(static_cast<bool>(reloaded.accountRows() == accountsBefore));
        CHECK(static_cast<bool>(reloaded.storageRows() == storageBefore));
        CHECK(reloaded.contracts.empty());

        // The same reloaded host still executes the persisted probe code
        // through supported DELEGATECALL and CALLCODE (return-only mode).
        for (const auto kind : {EVMC_DELEGATECALL, EVMC_CALLCODE}) {
          CAPTURE(int(kind));
          auto message = rawKindMessage(static_cast<uint32_t>(kind), false, input);
          const auto result = host.executor.call(message);
          REQUIRE(result.status_code == EVMC_SUCCESS);
          REQUIRE(result.output_size == 480);
          const Bytes output(result.output_data, result.output_data + result.output_size);
          const auto field = [&](size_t i) { return Bytes(output.begin() + 32 * i, output.begin() + 32 * (i + 1)); };
          CHECK(field(0) == word(8080));
          CHECK(field(1) == word(height));
          CHECK(field(2) == word(1'700'000'000'000'000ULL + height));
          CHECK(field(3) == word(budget));
          CHECK(field(4) == addressWord(sender));
          CHECK(field(5) == addressWord(validatorEth));
          CHECK(field(6) == word(price));
          CHECK(field(7) == word(price));
          CHECK(field(8) == word(0));
          CHECK(field(9) == word(0));
          CHECK(field(10) == word(0));
          CHECK(field(11) == word(0x900 + height - 1));
          CHECK(field(12) == addressWord(driver));
          CHECK(field(13) == addressWord(sender));
          CHECK(field(14) == word(9));
          CHECK(host.dispatched > 0);
        }
        CHECK(static_cast<bool>(reloaded.accountRows() == accountsBefore));
        CHECK(static_cast<bool>(reloaded.storageRows() == storageBefore));
        CHECK(host.context.getEvents().empty());
      }
    }
  }
}

TEST_CASE("Every get_tx_context field and the EVM revision follow the selected profile at each height",
          "[regression][evm-host-profile]") {
  using namespace TEvmHostKinds;
  const auto big = [](const uint256_t& value) { return EVMCConv::uint256ToEvmcUint256(value); };
  const auto same = [](const auto& a, const auto& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; };
  // CLZ(1) is Osaka-only (EIP-7939): undefined under Prague.
  const Bytes clz{0x60, 0x01, 0x1e, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3};
  for (const uint64_t height : {1u, 9u, 10u, 11u, 12u}) {
    DYNAMIC_SECTION("height=" << height) {
      Containers state;
      state.install(probe, clz);
      HostHarnessW4 host(state, height);
      const evmc_tx_context tx = host.executor.get_tx_context();
      CHECK(same(tx.tx_gas_price, big(price)));
      CHECK(Address(tx.tx_origin) == sender);
      CHECK(Address(tx.block_coinbase) == validatorEth);
      CHECK(tx.block_number == int64_t(height));
      CHECK(tx.block_timestamp == 1'700'000'000'000'000LL + int64_t(height));
      CHECK(tx.block_gas_limit == int64_t(budget));
      CHECK(same(tx.block_prev_randao, evmc_bytes32{}));
      CHECK(same(tx.chain_id, big(8080)));
      CHECK(same(tx.block_base_fee, big(price)));
      CHECK(same(tx.blob_base_fee, evmc_uint256be{}));
      CHECK(tx.blob_hashes == nullptr);
      CHECK(tx.blob_hashes_count == 0);
      CHECK(tx.block_slot_number == 0);
      // The base fee is the profile constant, not the context's gas price.
      {
        Containers other;
        auto context = ExecutionContext::Builder().storage(other.storage).storageOccupancy(other.occupancy)
          .accounts(other.accounts).contracts(other.contracts).evmContracts(other.code)
          .blockGasLimit(1).blockNumber(int64_t(height)).blockTimestamp(1'999'999).txIndex(0)
          .blockCoinbase(Address{}).txOrigin(Address{}).blockHash(Hash{}).txHash(Hash{})
          .chainId(uint256_t(1)).txGasPrice(uint256_t(7)).build();
        EvmContractExecutor executor(context, host.vm.get(), IndexingMode::RPC_TRACE);
        const evmc_tx_context varied = executor.get_tx_context();
        CHECK(same(varied.tx_gas_price, big(7)));
        CHECK(same(varied.block_base_fee, big(price)));
        CHECK(varied.block_timestamp == 1'999'999);
        CHECK(varied.block_gas_limit == 1);
        CHECK(same(varied.chain_id, big(1)));
      }

      // Revision selected for the frame.
      RevisionVM revisionVm;
      {
        EvmContractExecutor executor(host.context, &revisionVm, IndexingMode::RPC_TRACE);
        Gas gas(100'000);
        EncodedCallMessage message(sender, probe, gas, uint256_t(0), Bytes{});
        REQUIRE_NOTHROW(executor.execute(message));
      }
      REQUIRE(revisionVm.seen.size() == 1);
      CHECK(revisionVm.seen.front() == (height <= 10 ? EVMC_PRAGUE : EVMC_OSAKA));

      // The same selection observed through the pinned evmone engine.
      Gas gas(100'000);
      EncodedCallMessage message(sender, probe, gas, uint256_t(0), Bytes{});
      if (height <= 10) {
        CHECK_THROWS(host.executor.execute(message));
      } else {
        CHECK(host.executor.execute(message) == word(255));
      }
    }
  }
}
