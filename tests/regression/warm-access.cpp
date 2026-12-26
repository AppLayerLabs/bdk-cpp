// Warm and cold access sets, and native code that runs out of gas.
//
// From the first height above ContractActivation::lastLegacyHeight:
//   - EIP-2929/2930/3651: the first access to an address costs 2600 and to a
//     storage slot 2100, later ones 100, with sets that follow frame reverts;
//     origin, transaction target, coinbase, precompiles, the access list and
//     created addresses start warm, a created address also when its creation fails;
//   - native code that runs out of gas below an EVM caller is out of gas for that
//     caller and in the trace, not a revert with an error string.
// Heights up to the constant keep the always-warm price and the old error.
// Expected gas is written from the EIP tables.
#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/common.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "net/http/jsonrpc/call.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

class WarmAccessProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;

  WarmAccessProbe(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("WarmAccessProbe", self, creator, chain) { initialize(); }
  WarmAccessProbe(const Address& self, const DB& db) : DynamicContract(self, db) {
    ticks_ = UintConv::bytesToUint256(db.get(std::string_view("ticks"), getDBPrefix()));
    initialize();
  }
  DBBatch dump() const override {
    auto batch = BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("ticks"), UintConv::uint256ToBytes(ticks_.get()), getDBPrefix());
    return batch;
  }

  void tick() { ticks_ += 1; }
  // Every round enters one native frame (1,000 gas).
  void spin(const uint256_t& rounds) {
    for (uint256_t i = 0; i < rounds; ++i) callContractFunction(getContractAddress(), &WarmAccessProbe::tick);
  }
  // A no-argument method that itself runs out of gas.
  void drain() { spin(uint256_t(100'000)); }
  void nestedDrain() { callContractFunction(getContractAddress(), &WarmAccessProbe::drain); }
  void poke(const Address& target) { payTo(target, uint256_t(0)); }
  void refuse() { throw DynamicException("probe refusal"); }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<WarmAccessProbe>(
        std::vector<std::string>{},
        std::make_tuple("tick", &WarmAccessProbe::tick, FunctionTypes::NonPayable, std::vector<std::string>{}),
        std::make_tuple("spin", &WarmAccessProbe::spin, FunctionTypes::NonPayable, std::vector<std::string>{"rounds"}),
        std::make_tuple("drain", &WarmAccessProbe::drain, FunctionTypes::NonPayable, std::vector<std::string>{}),
        std::make_tuple("nestedDrain", &WarmAccessProbe::nestedDrain, FunctionTypes::NonPayable, std::vector<std::string>{}),
        std::make_tuple("poke", &WarmAccessProbe::poke, FunctionTypes::NonPayable, std::vector<std::string>{"target"}),
        std::make_tuple("refuse", &WarmAccessProbe::refuse, FunctionTypes::NonPayable, std::vector<std::string>{}));
    });
  }

protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("tick", &WarmAccessProbe::tick, FunctionTypes::NonPayable, this),
      std::make_tuple("spin", &WarmAccessProbe::spin, FunctionTypes::NonPayable, this),
      std::make_tuple("drain", &WarmAccessProbe::drain, FunctionTypes::NonPayable, this),
      std::make_tuple("nestedDrain", &WarmAccessProbe::nestedDrain, FunctionTypes::NonPayable, this),
      std::make_tuple("poke", &WarmAccessProbe::poke, FunctionTypes::NonPayable, this),
      std::make_tuple("refuse", &WarmAccessProbe::refuse, FunctionTypes::NonPayable, this));
  }

private:
  void initialize() {
    ticks_.commit();
    ticks_.enableRegister();
    registerContractFunctions();
  }
  SafeUint256_t ticks_{this};
};

namespace WarmAccessCases {

constexpr uint64_t legacy = static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
constexpr uint64_t price = 2'500'000'000ULL;
constexpr uint64_t epochSeconds = 1'700'000'000;
constexpr uint64_t coldAccount = 2'600;
constexpr uint64_t coldSlot = 2'100;
constexpr uint64_t warm = 100;
constexpr uint64_t nativeCall = 1'000;

const PrivKey signerKey(Hash(uint256_t(22)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address stranger(Hex::toBytes("0xa0000000000000000000000000000000000000f2"));
const Address manager = ProtocolContractAddresses.at("ContractManager");

// OpenZeppelin-style ERC20 also used by the EVM integration tests.
const Bytes erc20 = Hex::toBytes(
  "608060405234801561000f575f5ffd5b50604051610a83380380610a8383398101604081905261002e91610204565b604051"
  "806040016040528060098152602001682a32b9ba2a37b5b2b760b91b81525060405180604001604052806003815260200162"
  "1514d560ea1b815250816003908161007b91906102b3565b50600461008882826102b3565b50505061009b33826100a16020"
  "1b60201c565b50610392565b6001600160a01b0382166100cf5760405163ec442f0560e01b81525f60048201526024015b60"
  "405180910390fd5b6100da5f83836100de565b5050565b6001600160a01b038316610108578060025f8282546100fd919061"
  "036d565b909155506101789050565b6001600160a01b0383165f908152602081905260409020548181101561015a57604051"
  "63391434e360e21b81526001600160a01b038516600482015260248101829052604481018390526064016100c6565b600160"
  "0160a01b0384165f9081526020819052604090209082900390555b6001600160a01b03821661019457600280548290039055"
  "6101b2565b6001600160a01b0382165f9081526020819052604090208054820190555b816001600160a01b03168360016001"
  "60a01b03167fddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef836040516101f79181526020"
  "0190565b60405180910390a3505050565b5f60208284031215610214575f5ffd5b5051919050565b634e487b7160e01b5f52"
  "604160045260245ffd5b600181811c9082168061024357607f821691505b60208210810361026157634e487b7160e01b5f52"
  "602260045260245ffd5b50919050565b601f8211156102ae57805f5260205f20601f840160051c8101602085101561028c57"
  "50805b601f840160051c820191505b818110156102ab575f8155600101610298565b50505b505050565b8151600160016040"
  "1b038111156102cc576102cc61021b565b6102e0816102da845461022f565b84610267565b6020601f821160018114610312"
  "575f83156102fb5750848201515b5f19600385901b1c1916600184901b1784556102ab565b5f84815260208120601f198516"
  "915b828110156103415787850151825560209485019460019092019101610321565b508482101561035e57868401515f1960"
  "0387901b60f8161c191681555b50505050600190811b01905550565b8082018082111561038c57634e487b7160e01b5f5260"
  "1160045260245ffd5b92915050565b6106e48061039f5f395ff3fe608060405234801561000f575f5ffd5b50600436106100"
  "90575f3560e01c8063313ce56711610063578063313ce567146100fa57806370a082311461010957806395d89b4114610131"
  "578063a9059cbb14610139578063dd62ed3e1461014c575f5ffd5b806306fdde0314610094578063095ea7b3146100b25780"
  "6318160ddd146100d557806323b872dd146100e7575b5f5ffd5b61009c610184565b6040516100a99190610554565b604051"
  "80910390f35b6100c56100c03660046105a4565b610214565b60405190151581526020016100a9565b6002545b6040519081"
  "526020016100a9565b6100c56100f53660046105cc565b61022d565b604051601281526020016100a9565b6100d961011736"
  "6004610606565b6001600160a01b03165f9081526020819052604090205490565b61009c610250565b6100c5610147366004"
  "6105a4565b61025f565b6100d961015a366004610626565b6001600160a01b039182165f9081526001602090815260408083"
  "2093909416825291909152205490565b60606003805461019390610657565b80601f01602080910402602001604051908101"
  "604052809291908181526020018280546101bf90610657565b801561020a5780601f106101e1576101008083540402835291"
  "6020019161020a565b820191905f5260205f20905b8154815290600101906020018083116101ed57829003601f168201915b"
  "5050505050905090565b5f3361022181858561026c565b60019150505b92915050565b5f3361023a85828561027e565b6102"
  "458585856102ff565b506001949350505050565b60606004805461019390610657565b5f336102218185856102ff565b6102"
  "79838383600161035c565b505050565b6001600160a01b038381165f90815260016020908152604080832093861683529290"
  "5220545f198110156102f957818110156102eb57604051637dc7a0d960e11b81526001600160a01b03841660048201526024"
  "8101829052604481018390526064015b60405180910390fd5b6102f984848484035f61035c565b50505050565b6001600160"
  "a01b03831661032857604051634b637e8f60e11b81525f60048201526024016102e2565b6001600160a01b03821661035157"
  "60405163ec442f0560e01b81525f60048201526024016102e2565b61027983838361042e565b6001600160a01b0384166103"
  "855760405163e602df0560e01b81525f60048201526024016102e2565b6001600160a01b0383166103ae57604051634a1406"
  "b160e11b81525f60048201526024016102e2565b6001600160a01b038085165f908152600160209081526040808320938716"
  "83529290522082905580156102f957826001600160a01b0316846001600160a01b03167f8c5be1e5ebec7d5bd14f71427d1e"
  "84f3dd0314c0f7b2291e5b200ac8c7c3b9258460405161042091815260200190565b60405180910390a350505050565b6001"
  "600160a01b038316610458578060025f82825461044d919061068f565b909155506104c89050565b6001600160a01b038316"
  "5f90815260208190526040902054818110156104aa5760405163391434e360e21b81526001600160a01b0385166004820152"
  "60248101829052604481018390526064016102e2565b6001600160a01b0384165f9081526020819052604090209082900390"
  "555b6001600160a01b0382166104e457600280548290039055610502565b6001600160a01b0382165f908152602081905260"
  "4090208054820190555b816001600160a01b0316836001600160a01b03167fddf252ad1be2c89b69c2b068fc378daa952ba7"
  "f163c4a11628f55a4df523b3ef8360405161054791815260200190565b60405180910390a3505050565b602081525f825180"
  "60208401528060208501604085015e5f604082850101526040601f19601f83011684010191505092915050565b8035600160"
  "0160a01b038116811461059f575f5ffd5b919050565b5f5f604083850312156105b5575f5ffd5b6105be83610589565b9460"
  "20939093013593505050565b5f5f5f606084860312156105de575f5ffd5b6105e784610589565b92506105f5602085016105"
  "89565b929592945050506040919091013590565b5f60208284031215610616575f5ffd5b61061f82610589565b9392505050"
  "565b5f5f60408385031215610637575f5ffd5b61064083610589565b915061064e60208401610589565b9050925092905056"
  "5b600181811c9082168061066b57607f821691505b60208210810361068957634e487b7160e01b5f52602260045260245ffd"
  "5b50919050565b8082018082111561022757634e487b7160e01b5f52601160045260245ffdfea2646970667358221220bb38"
  "ab6ed96fe17d4ed0a99dfd8e243ce4bbdf7ea8720be32ba90fcd2ab15d6264736f6c634300081e0033000000000000000000"
  "00000000000000000000000000021e19e0c9bab2400000");

template<class Row> uint64_t executedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}

uint64_t intrinsicExtra(const Bytes& data, const std::vector<AccessListEntry>& list = {}) {
  uint64_t gas = 0;
  for (const auto byte : data) gas += byte == 0 ? 4 : 16;
  for (const auto& entry : list) gas += 2'400 + 1'900 * entry.storageKeys.size();
  return gas;
}

Bytes joined(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const auto& part : parts) Utils::appendBytes(out, part);
  return out;
}
Bytes push(const Address& address) { return joined({Bytes{0x73}, address.asBytes()}); }
// BALANCE of a pushed address, result dropped: 3 + access + 2.
Bytes balanceOf(const Address& address) { return joined({push(address), Bytes{0x31, 0x50}}); }
// CALL with all gas, no value and no data, status dropped: 5 * 2 + 3 + 2 + access + 2.
Bytes callTo(const Address& address) {
  return joined({Bytes{0x5f, 0x5f, 0x5f, 0x5f, 0x5f}, push(address), Bytes{0x5a, 0xf1, 0x50}});
}
constexpr uint64_t callOverhead = 17;

Bytes calldata(const std::string& signature, const Bytes& args = {}) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(digest.begin(), digest.begin() + 4);
  Utils::appendBytes(data, args);
  return data;
}

CometBlock blockAt(uint64_t height, std::vector<Bytes> transactions) {
  transactions.emplace_back(32, 0);
  return CometBlock{
    .height = height,
    .timeNanos = epochSeconds * 1'000'000'000 + height * 1'000,
    .proposerAddr = Comet::getCometAddressFromPubKey(validator),
    .txs = std::move(transactions),
    .hash = Hash(uint256_t(height)).asBytes(),
    .prevHash = Hash(uint256_t(height - 1)).asBytes(),
  };
}

std::map<Bytes, Bytes> rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> result;
  for (const auto& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
  return result;
}

void install() {
  WarmAccessProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "WarmAccessProbe",
    &WarmAccessProbe::registerContract,
    [](CreateContractFuncsType& functions) {
      ContractFactory::addAllContractFuncs<std::tuple<WarmAccessProbe>>(functions);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<WarmAccessProbe>(address, db);
    }
  });
}

struct Used { bool ok; uint64_t gas; Hash hash; };

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;
  std::vector<CometBlock> bodies;

  explicit Node(const std::string& label)
    : root((install(), SDKTestSuite::createTestDumpPath(label))), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {}
  State& state() { return chain.state(); }
  uint64_t height() { return state().getHeight(); }
  void init() {
    state().initChain(0, epochSeconds, {{validator, 10}});
    state().setBalance(sender, uint256_t("1000000000000000000000"));
  }
  std::string snapshot(const std::string& label) {
    const auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }
  std::vector<CometExecTxResult> finalize(const CometBlock& block) {
    std::vector<CometExecTxResult> results;
    Bytes appHash;
    std::vector<CometValidatorUpdate> updates;
    chain.incomingBlock(std::make_unique<CometBlock>(block), appHash, results, updates);
    bodies.push_back(block);
    return results;
  }
  // One transaction in the next block; returns the really used gas.
  Used run(const std::optional<Address>& to, const Bytes& data = {}, uint64_t gas = 5'000'000,
           const std::vector<AccessListEntry>& list = {}) {
    const auto raw = TxBlock(to, sender, data, options.getChainID(), state().getNativeNonce(sender), 0, 0, price,
                             gas, signerKey, list).rlpSerialize();
    const auto results = finalize(blockAt(height() + 1, {raw}));
    const auto row = chain.storage().getTxAdditionalData(Utils::sha3(raw));
    REQUIRE(row.has_value());
    return {results.front().code == 0, executedGas(*row), Utils::sha3(raw)};
  }
  Address deploy(const Bytes& runtime) {
    const auto size = static_cast<uint8_t>(runtime.size());
    REQUIRE(runtime.size() < 256);
    const auto address = generateContractAddress(state().getNativeNonce(sender), sender);
    REQUIRE(run(std::nullopt, joined({Bytes{0x60, size, 0x60, 0x0a, 0x5f, 0x39, 0x60, size, 0x5f, 0xf3}, runtime})).ok);
    REQUIRE(state().getContractCode(address) == runtime);
    return address;
  }
  Address deployProbe() {
    const auto address = generateContractAddress(state().getNativeNonce(sender), sender);
    REQUIRE(run(manager, calldata("createNewWarmAccessProbeContract()")).ok);
    REQUIRE_FALSE(state().getContractCode(address).empty());
    return address;
  }
  void advanceTo(uint64_t next) {
    REQUIRE(height() < next);
    while (height() + 1 < next) (void)finalize(blockAt(height() + 1, {}));
  }
};

} // namespace WarmAccessCases

TEST_CASE("First account and slot accesses are cold after activation and the prewarmed set is warm",
          "[regression][warm-access]") {
  using namespace WarmAccessCases;
  Node node("warmBasics");
  node.init();
  const auto child = node.deploy(Bytes{0x00});
  const auto coinbase = Secp256k1::toAddress(PubKey(validator));
  // Slot 0 is read twice and written once, then slot 1 is written first.
  const auto slots = node.deploy(Bytes{0x5f, 0x54, 0x50, 0x5f, 0x54, 0x50, 0x5f, 0x5f, 0x55,
                                       0x5f, 0x60, 0x01, 0x55, 0x00});
  const auto prewarmed = node.deploy(joined({
    Bytes{0x32, 0x31, 0x50, 0x30, 0x31, 0x50, 0x41, 0x31, 0x50}, // ORIGIN, ADDRESS, COINBASE
    balanceOf(coinbase),
    Bytes{0x60, 0x01, 0x31, 0x50, 0x60, 0x11, 0x31, 0x50, 0x61, 0x01, 0x00, 0x31, 0x50},
    Bytes{0x00}}));
  const auto accounts = node.deploy(joined({
    balanceOf(child), balanceOf(child),
    push(child), Bytes{0x3b, 0x50}, push(child), Bytes{0x3f, 0x50},  // EXTCODESIZE, EXTCODEHASH
    push(stranger), Bytes{0x3b, 0x50}, callTo(stranger), callTo(child), Bytes{0x00}}));
  const auto creator = node.deploy(Bytes{0x5f, 0x5f, 0x5f, 0xf0, 0x31, 0x50, 0x00}); // BALANCE(CREATE(empty))
  const auto replayBase = node.snapshot("base");
  const size_t firstReplayed = node.bodies.size();

  struct Case { std::string label; Address to; std::vector<AccessListEntry> list; uint64_t body; uint64_t cold; };
  const auto slot = [](uint64_t index) { return Hash(uint256_t(index)).asBytes(); };
  const std::vector<Case> cases{
    // Reads 2 + sload + 2, writes of an unchanged value 2 + 2 + 100 and 2 + 3 + 100 (+ 2100 when cold).
    {"slots", slots, {}, 2 * (4 + warm) + 4 + warm + 5 + warm, (coldSlot - warm) + coldSlot},
    {"slots with one listed", slots, {{slots, {slot(1)}}}, 2 * (4 + warm) + 4 + warm + 5 + warm, coldSlot - warm},
    {"slots all listed", slots, {{slots, {slot(0), slot(1)}}}, 2 * (4 + warm) + 4 + warm + 5 + warm, 0},
    {"prewarmed", prewarmed, {}, 3 * (4 + warm) + (5 + warm) + 3 * (5 + warm), 0},
    {"accounts", accounts, {}, 5 * (5 + warm) + 2 * (callOverhead + warm), 2 * (coldAccount - warm)},
    {"accounts listed", accounts, {{child, {}}, {stranger, {}}}, 5 * (5 + warm) + 2 * (callOverhead + warm), 0},
    {"created address", creator, {}, 6 + 32'000 + 100'000 + warm + 2, 0},
  };
  // The scratch nodes run the same transaction as the first one of either height.
  for (const auto& c : cases) {
    INFO(c.label);
    for (const uint64_t height : {legacy, legacy + 1}) {
      INFO("height " << height);
      Node scratch("warmCase");
      scratch.state().loadSnapshot(replayBase, false);
      REQUIRE(scratch.height() < legacy);
      scratch.advanceTo(height);
      const auto used = scratch.run(c.to, {}, 5'000'000, c.list);
      CHECK(used.ok);
      CHECK(used.gas == 21'000 + c.body + (height > legacy ? c.cold + intrinsicExtra({}, c.list) : 0));
    }
  }

  // Sets do not survive a transaction, and replay from the snapshot is identical.
  node.advanceTo(legacy + 1);
  const auto first = node.run(slots);
  const auto second = node.run(slots);
  CHECK(first.gas == second.gas);
  const auto after = node.snapshot("after");
  Node replay("warmReplay");
  replay.state().loadSnapshot(replayBase, false);
  for (size_t i = firstReplayed; i < node.bodies.size(); ++i) (void)replay.finalize(node.bodies[i]);
  for (const auto& used : {first, second}) {
    CHECK(executedGas(*replay.chain.storage().getTxAdditionalData(used.hash)) == used.gas);
  }
  CHECK(static_cast<bool>(rows(replay.snapshot("after")) == rows(after)));
}

TEST_CASE("A reverted frame makes its first accesses cold again and keeps its caller's",
          "[regression][warm-access]") {
  using namespace WarmAccessCases;
  Node node("warmRevert");
  node.init();
  // Both touch their slot 0 and `stranger`; one stops, the other reverts, the third runs INVALID.
  const Bytes touch = joined({Bytes{0x5f, 0x54, 0x50}, balanceOf(stranger)});
  const auto keeper = node.deploy(joined({touch, Bytes{0x00}}));
  const auto reverter = node.deploy(joined({touch, Bytes{0x5f, 0x5f, 0xfd}}));
  const auto twice = [&](const Address& target) { return node.deploy(joined({callTo(target), callTo(target), Bytes{0x00}})); };
  const auto keepsTwice = twice(keeper);
  const auto revertsTwice = twice(reverter);
  // The middle frame warms `keeper` and everything below it, then reverts. The
  // outer frame then finds `middle` warm, `keeper` and `stranger` cold again.
  const auto middle = node.deploy(joined({callTo(keeper), Bytes{0x5f, 0x5f, 0xfd}}));
  const auto outer = node.deploy(joined({callTo(middle), callTo(middle), callTo(keeper), balanceOf(stranger), Bytes{0x00}}));
  const auto base = node.snapshot("base");

  constexpr uint64_t touchWarm = 4 + warm + 5 + warm;
  constexpr uint64_t touchCold = (coldSlot - warm) + (coldAccount - warm);
  constexpr uint64_t accountCold = coldAccount - warm;
  struct Case { std::string label; Address to; uint64_t body; uint64_t cold; };
  const std::vector<Case> cases{
    {"committed child", keepsTwice, 2 * (callOverhead + warm + touchWarm), accountCold + touchCold},
    {"reverted child", revertsTwice, 2 * (callOverhead + warm + touchWarm + 4), accountCold + 2 * touchCold},
    {"reverted parent", outer,
     2 * (callOverhead + warm + callOverhead + warm + touchWarm + 4) + callOverhead + warm + touchWarm + 5 + warm,
     accountCold + 3 * (accountCold + touchCold)},
  };
  for (const auto& c : cases) {
    INFO(c.label);
    for (const uint64_t height : {legacy, legacy + 1}) {
      INFO("height " << height);
      Node scratch("warmRevertCase");
      scratch.state().loadSnapshot(base, false);
      scratch.advanceTo(height);
      const auto used = scratch.run(c.to);
      CHECK(used.ok);
      CHECK(used.gas == 21'000 + c.body + (height > legacy ? c.cold : 0));
    }
  }
}

TEST_CASE("An address whose creation failed stays warm for its creator",
          "[regression][warm-access]") {
  using namespace WarmAccessCases;
  // As in geth, the created address joins the warm set before the child frame
  // starts, so a reverted, out-of-gas or colliding initcode leaves it warm; only
  // a failure of the creating frame itself would make it cold again. Each
  // creator runs CREATE or CREATE2 (salt 0) and then BALANCE of the address in
  // its calldata. The same transaction with an unrelated cold address as the
  // argument must cost exactly one cold surcharge more. The unrelated address
  // has its zero bytes where the predicted one has them, so both calldatas cost
  // the same: a CREATE that burns its 63/64 share would otherwise turn a
  // calldata difference into a rounded 1/64 of it.
  Node node("warmFailedCreate");
  node.init();
  const auto creatorCode = [](uint8_t opcode, const Bytes& initcode) {
    const auto size = static_cast<uint8_t>(initcode.size());
    const Bytes salt = opcode == 0xf5 ? Bytes{0x5f} : Bytes{};
    return joined({Bytes{static_cast<uint8_t>(0x5f + size)}, initcode, Bytes{0x5f, 0x52}, // MSTORE(0, initcode)
                   salt, Bytes{0x60, size, 0x60, static_cast<uint8_t>(32 - size), 0x5f, opcode, 0x50},
                   Bytes{0x5f, 0x35, 0x31, 0x50, 0x00}}); // BALANCE(CALLDATALOAD(0)), STOP
  };
  struct Case { std::string label; uint8_t opcode; Bytes initcode; bool collide; };
  const std::vector<Case> cases{
    {"CREATE, reverting initcode", 0xf0, Bytes{0x5f, 0x5f, 0xfd}, false},
    {"CREATE2, reverting initcode", 0xf5, Bytes{0x5f, 0x5f, 0xfd}, false},
    {"CREATE2, initcode out of gas", 0xf5, Bytes{0xfe}, false},
    {"CREATE2, collision", 0xf5, Bytes{0x00}, true},
  };
  struct Prepared { const Case* c; Address creator; Address predicted; Address control; };
  std::vector<Prepared> prepared;
  for (const auto& c : cases) {
    const auto creator = node.deploy(creatorCode(c.opcode, c.initcode));
    REQUIRE(node.state().getNativeNonce(creator) == 1);
    const auto predicted = c.opcode == 0xf5
      ? generateContractAddress(creator, Hash(), c.initcode) : generateContractAddress(1, creator);
    // The collision case first creates its empty destination (nonce 1).
    if (c.collide) {
      REQUIRE(node.run(creator, ABI::Encoder::encodeData(stranger)).ok);
      REQUIRE(node.state().getNativeNonce(predicted) == 1);
    }
    Bytes control = predicted.asBytes();
    for (auto& byte : control) if (byte != 0) byte = byte == 0xff ? 0xfe : byte + 1;
    prepared.push_back({&c, creator, predicted, Address(control)});
  }
  const auto base = node.snapshot("base");
  REQUIRE(node.height() < legacy);
  for (const auto& p : prepared) {
    INFO(p.c->label);
    for (const uint64_t height : {legacy, legacy + 1}) {
      INFO("height " << height);
      std::vector<Used> used;
      std::vector<Bytes> data;
      for (const auto& target : {p.predicted, p.control}) {
        Node scratch("warmFailedCreateCase");
        scratch.state().loadSnapshot(base, false);
        scratch.advanceTo(height);
        data.push_back(ABI::Encoder::encodeData(target));
        used.push_back(scratch.run(p.creator, data.back()));
        CHECK(used.back().ok);
        // The creation failed: no code, and no account unless it collided.
        CHECK(scratch.state().getContractCode(p.predicted).empty());
        CHECK(scratch.state().getNativeNonce(p.predicted) == (p.c->collide ? 1 : 0));
      }
      REQUIRE(intrinsicExtra(data[0]) == intrinsicExtra(data[1]));
      CHECK(used[1].gas - used[0].gas == (height > legacy ? coldAccount - warm : 0));
    }
  }
}

TEST_CASE("Calls between native and EVM code share one warm set",
          "[regression][warm-access]") {
  using namespace WarmAccessCases;
  Node node("warmNative");
  node.init();
  const auto probe = node.deployProbe();
  // Receives the native payout call: SLOAD(0) and BALANCE(caller).
  const auto receiver = node.deploy(Bytes{0x5f, 0x54, 0x50, 0x33, 0x31, 0x50, 0x00});
  // EVM code calls the native tick() twice, then reads its balance.
  const auto tick = calldata("tick()");
  Bytes toNative{0x63};
  Utils::appendBytes(toNative, tick);
  toNative.insert(toNative.end(), {0x60, 0xe0, 0x1b, 0x5f, 0x52}); // MSTORE(0, tick() << 224)
  const Bytes nativeCallCode = joined({Bytes{0x5f, 0x5f, 0x60, 0x04, 0x5f, 0x5f}, push(probe), Bytes{0x5a, 0xf1, 0x50}});
  const auto caller = node.deploy(joined({toNative, nativeCallCode, nativeCallCode, balanceOf(probe), Bytes{0x00}}));
  const auto base = node.snapshot("base");
  const auto poke = calldata("poke(address)", ABI::Encoder::encodeData(receiver));
  for (const uint64_t height : {legacy, legacy + 1}) {
    INFO("height " << height);
    Node scratch("warmNativeCase");
    scratch.state().loadSnapshot(base, false);
    scratch.advanceTo(height);
    const bool activated = height > legacy;
    // PUSH4 PUSH1 SHL PUSH0 MSTORE + memory = 3 + 3 + 3 + 2 + 3 + 3; a call site costs one more than callOverhead.
    const auto evm = scratch.run(caller);
    CHECK(evm.ok);
    CHECK(evm.gas == 21'000 + 17 + 2 * (callOverhead + 1 + warm + nativeCall) + 5 + warm +
          (activated ? coldAccount - warm : 0));
    // Native code pays its own entry price; the EVM callee pays for its cold
    // slot, and its native caller is already warm (it is the transaction target).
    // A fresh node, because each transaction enters the next block.
    Node second("warmNativeSecond");
    second.state().loadSnapshot(base, false);
    second.advanceTo(height);
    const auto native = second.run(probe, poke);
    CHECK(native.ok);
    CHECK(native.gas == 21'000 + nativeCall + 2 * (4 + warm) +
          (activated ? coldSlot - warm + intrinsicExtra(poke) : 0));
  }
}

TEST_CASE("Native out of gas below an EVM caller is out of gas, not a revert",
          "[regression][native-out-of-gas]") {
  using namespace WarmAccessCases;
  Node node("nativeOutOfGas");
  node.init();
  const auto probe = node.deployProbe();
  // Forwards its calldata to the probe with 50,000 gas and returns or reverts
  // with exactly the bytes the probe call left in returndata.
  const auto proxy = node.deploy(joined({
    Bytes{0x36, 0x5f, 0x5f, 0x37, 0x5f, 0x5f, 0x36, 0x5f, 0x5f}, push(probe),
    Bytes{0x62, 0x00, 0xc3, 0x50, 0xf1, 0x3d, 0x5f, 0x5f, 0x3e, 0x60, 0x2d, 0x57,
          0x3d, 0x5f, 0xfd, 0x5b, 0x3d, 0x5f, 0xf3}}));
  const auto spin = calldata("spin(uint256)", ABI::Encoder::encodeData(uint256_t(1'000)));
  const auto observed = [&](const Bytes& data) {
    Gas gas(1'000'000);
    try {
      (void)node.state().ethCall(EncodedCallMessage(sender, proxy, gas, uint256_t(0), data));
    } catch (const VMExecutionError& error) {
      return Bytes(error.data());
    }
    FAIL("the native child must fail");
    return Bytes{};
  };
  node.advanceTo(legacy);
  for (const uint64_t height : {legacy, legacy + 1}) {
    INFO("height " << height);
    const bool activated = height > legacy;
    const auto expected = activated ? trace::CallStatus::OUT_OF_GAS : trace::CallStatus::EXECUTION_REVERTED;
    const auto nested = node.run(proxy, spin, 1'000'000);
    CHECK_FALSE(nested.ok);
    const auto nestedTrace = node.chain.storage().getCallTrace(nested.hash);
    REQUIRE(nestedTrace.has_value());
    REQUIRE_FALSE(nestedTrace->calls.empty());
    CHECK(nestedTrace->calls.front().status == expected);
    CHECK(nestedTrace->calls.front().gasUsed == 50'000);
    REQUIRE(node.height() == height);
    // What the EVM caller sees: no returndata for out of gas, as in the EVM.
    CHECK(observed(spin) == (activated ? Bytes{} : ABI::Encoder::encodeError("Out of gas")));
    // An ordinary native failure is still a revert with its reason.
    CHECK(observed(calldata("refuse()")) == ABI::Encoder::encodeError("probe refusal"));
  }
  // The entry charge itself, a direct call and the no-argument method wrapper.
  const auto direct = node.run(probe, spin, 60'000);
  CHECK_FALSE(direct.ok);
  CHECK(direct.gas == 60'000);
  CHECK(node.chain.storage().getCallTrace(direct.hash)->status == trace::CallStatus::OUT_OF_GAS);
  CHECK(observed(calldata("nestedDrain()")).empty());
}

TEST_CASE("Access costs of an EVM token transfer and a storage-heavy call",
          "[regression][warm-access]") {
  using namespace WarmAccessCases;
  Node node("warmCosts");
  node.init();
  const auto token = generateContractAddress(node.state().getNativeNonce(sender), sender);
  REQUIRE(node.run(std::nullopt, erc20, 10'000'000).ok);
  // for (i = 50; i > 0; --i) ++storage[i];
  const auto heavy = node.deploy(Bytes{0x60, 0x32, 0x5b, 0x80, 0x54, 0x60, 0x01, 0x01, 0x81, 0x55, 0x60, 0x01,
                                       0x90, 0x03, 0x80, 0x60, 0x02, 0x57, 0x00});
  REQUIRE(node.run(heavy).ok);
  const auto transfer = calldata("transfer(address,uint256)", ABI::Encoder::encodeData(stranger, uint256_t(5)));
  REQUIRE(node.run(token, transfer).ok);
  const auto base = node.snapshot("base");
  std::vector<AccessListEntry> list{AccessListEntry{heavy, {}}};
  for (uint64_t i = 1; i <= 50; ++i) list.front().storageKeys.push_back(Hash(uint256_t(i)).asBytes());
  std::map<uint64_t, std::vector<uint64_t>> used;
  for (const uint64_t height : {legacy, legacy + 1}) {
    INFO("height " << height);
    for (const int what : {0, 1, 2}) {
      Node scratch("warmCostsCase");
      scratch.state().loadSnapshot(base, false);
      scratch.advanceTo(height);
      const auto result = what == 0 ? scratch.run(token, transfer)
                                    : scratch.run(heavy, {}, 5'000'000, what == 1 ? std::vector<AccessListEntry>{} : list);
      CHECK(result.ok);
      used[height].push_back(result.gas);
    }
  }
  const auto& before = used[legacy];
  const auto& after = used[legacy + 1];
  // Kept in the test log as the numbers given to the owner.
  WARN("token transfer " << before[0] << " -> " << after[0] << "; 50 slots " << before[1] << " -> " << after[1]
       << "; 50 slots with access list " << before[2] << " -> " << after[2]);
  // Each of the two balance slots is read before it is written: one cold read.
  CHECK(after[0] == before[0] + intrinsicExtra(transfer) + 2 * (coldSlot - warm));
  CHECK(after[1] == before[1] + 50 * (coldSlot - warm));
  CHECK(after[2] == before[2] + intrinsicExtra({}, list));
}

TEST_CASE("eth_call warms the access list it is given and only that",
          "[regression][eth-call-list]") {
  using namespace WarmAccessCases;
  // Returns GAS before minus GAS after `ops`, which is their cost + POP + GAS.
  const auto measure = [](const Bytes& ops) {
    return joined({Bytes{0x5a}, ops, Bytes{0x50, 0x5a, 0x90, 0x03, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3}});
  };
  const Bytes readAccount = measure(joined({push(stranger), Bytes{0x31}}));
  Node node("callList");
  node.init();
  const auto slot = node.deploy(measure(Bytes{0x5f, 0x54})); // SLOAD(0)
  const auto account = node.deploy(readAccount);             // BALANCE(stranger)

  const auto rpc = [&](const std::optional<Address>& to, const json& list, const Bytes& data = {}) {
    json transaction{{"from", sender.hex(true).get()}, {"data", Hex::fromBytes(data, true).get()}};
    if (to) transaction["to"] = to->hex(true).get();
    if (!list.is_discarded()) transaction["accessList"] = list;
    return jsonrpc::call(json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "eth_call"},
      {"params", json::array({transaction, "latest"})}}, node.chain);
  };
  const auto cost = [&](const std::optional<Address>& to, const json& list, const Bytes& data = {}) {
    const json answer = rpc(to, list, data);
    INFO(answer.dump());
    REQUIRE(answer.contains("result"));
    return static_cast<uint64_t>(UintConv::bytesToUint256(Hex::toBytes(answer.at("result").get<std::string>())));
  };
  const auto entry = [](const Address& address, const std::vector<uint64_t>& keys) {
    json out{{"address", address.hex(true).get()}, {"storageKeys", json::array()}};
    for (const auto key : keys) out["storageKeys"].push_back(Hash(uint256_t(key)).hex(true).get());
    return out;
  };
  const json absent = json(json::value_t::discarded);
  constexpr uint64_t slotOverhead = 6;
  constexpr uint64_t accountOverhead = 7;

  for (const uint64_t height : {legacy, legacy + 1}) {
    node.advanceTo(height);
    (void)node.finalize(blockAt(height, {}));
    INFO("height " << height);
    const uint64_t slotFirst = height > legacy ? coldSlot : warm;
    const uint64_t accountFirst = height > legacy ? coldAccount : warm;
    for (const json& list : {absent, json(nullptr), json::array(), json::array({entry(slot, {1})}),
                             json::array({entry(account, {0})})}) {
      CHECK(cost(slot, list) == slotOverhead + slotFirst);
    }
    CHECK(cost(slot, json::array({entry(slot, {0})})) == slotOverhead + warm);
    CHECK(cost(slot, json::array({entry(stranger, {}), entry(slot, {1, 0})})) == slotOverhead + warm);
    CHECK(cost(account, absent) == accountOverhead + accountFirst);
    CHECK(cost(account, json::array({entry(stranger, {})})) == accountOverhead + warm);
    // The call without a target runs initcode; its result is the returned code.
    CHECK(cost(std::nullopt, absent, readAccount) == accountOverhead + accountFirst);
    CHECK(cost(std::nullopt, json::array({entry(stranger, {})}), readAccount) == accountOverhead + warm);
    // Nothing stays warm for the next call.
    CHECK(cost(slot, absent) == slotOverhead + slotFirst);
    CHECK(cost(account, absent) == accountOverhead + accountFirst);
  }
  for (const json& wrong : {json("0x"), json(1), json::object(), json::array({1}), json::array({json::object()}),
                            json::array({json{{"address", "0x12"}}}),
                            json::array({json{{"address", slot.hex(true).get()}, {"storageKeys", "0x00"}}}),
                            json::array({json{{"address", slot.hex(true).get()}, {"storageKeys", {"0x00"}}}})}) {
    const json answer = rpc(slot, wrong);
    INFO(wrong.dump() << " -> " << answer.dump());
    REQUIRE(answer.contains("error"));
    CHECK(answer.at("error").at("code") == -32602);
  }
}
