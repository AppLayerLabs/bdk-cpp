#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "contract/encodedmessages.h"
#include "contract/variables/safeunorderedmap.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "../sdktestsuite.hpp"
#include "safemap-variant.h"
#include <atomic>
#include <map>
#include <memory>
#include <utility>

// Conditional safety assertions intentionally remain red on both variants.
// Every reused alias refers to one existing scalar bucket, with no intervening
// insertion, erasure, rehash, owner destruction, or nested-object replacement.
namespace PromotionRootUndo {
using Map = AliasVariant::SafeUnorderedMap<uint64_t,uint64_t>;
using Raw = boost::unordered_flat_map<uint64_t,uint64_t,SafeHash>;
uint64_t value(const Map& map) { return map.at(1); }
const uint64_t* address(const Map& map) { return &map.at(1); }
uint64_t& acquire(Map& map,int mode) {
  if(mode==0) return map.at(1);
  if(mode==1) {uint64_t key=1;return map[key];}
  return map[uint64_t(1)];
}

class CountedMap final : public Map {
  using Base = PromotionRootUndo::Map;
public:
  using Base::Base;
  size_t commits=0,reverts=0;
  void revert() override {++reverts;Base::revert();}
  void resetCounts() {commits=0;reverts=0;}

private:
  void applyCommit() noexcept override {
    ++commits;
    Base::applyCommit();
  }
};

class AliasProbe final : public DynamicContract {
public:
  CountedMap values;
  uint64_t* cached=nullptr; // Deliberately transient test cache; never serialized.
  bool entered=false;
  AliasProbe(const Address& self,const Address& creator,uint64_t chain,uint64_t initial=7)
    : DynamicContract("PromotionRootUndoProbe",self,creator,chain),values(this,Raw{{1,initial}}) { initialize(); }
  AliasProbe(const Address& self,const DB& db)
    : DynamicContract(self,db),values(this,Raw{{1,UintConv::bytesToUint64(
        db.get(std::string("scalar"),getNewPrefix("alias_")))}}) { initialize(); }
  uint64_t current() const {return std::as_const(values).at(1);}
  const uint64_t* currentAddress() const {return &std::as_const(values).at(1);}
  DBBatch dump() const override {
    DBBatch batch=BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("scalar"),UintConv::uint64ToBytes(current()),getNewPrefix("alias_"));
    return batch;
  }
  uint64_t dumpedScalar() const {
    Bytes key=getNewPrefix("alias_");Utils::appendBytes(key,StrConv::stringToBytes("scalar"));
    const auto batch=dump();
    for(const auto& row:batch.getPuts()) if(row.key==key) return UintConv::bytesToUint64(row.value);
    throw DynamicException("Alias diagnostic dump missing scalar");
  }
  void act(const uint64_t& operation) {
    entered=true;
    if(operation==0) {cached=&values.at(1);return;}
    if (operation == 20) {
      try {
        callContractFunction(getContractAddress(), &AliasProbe::act, uint64_t(21));
      } catch (const std::exception&) {
        // The host rejects the root, but the surviving alias may still be used.
      }
      if (cached == nullptr || cached != currentAddress() || current() != 7)
        throw DynamicException("Promotion root-undo child did not restore its value");
      *cached = 11;
      return;
    }
    if (operation == 21) {
      cached = &values.at(1);
      *cached = 9;
      throw DynamicException("Promotion root-undo controlled child failure");
    }
    if(operation==4 || operation==5 || operation==7 || operation==9) {
      uint64_t& fresh=values.at(1);
      if(operation==5) cached=&fresh;
      fresh=operation==5?8:operation==7?13:operation==9?17:9;
      if(operation==4 || operation==5) throw DynamicException("Alias diagnostic controlled failure");
      return;
    }
    // This const read neither enrolls the map nor creates an undo entry.
    if(cached==nullptr || cached!=currentAddress()) throw DynamicException("Alias diagnostic invalid cache precondition");
    if(operation==3 || operation==8) (void)values.end();
    *cached=operation==6?11:9;
    if(operation==1 || operation==3 || operation==6) throw DynamicException("Alias diagnostic controlled failure");
  }
private:
  void initialize() {
    values.commit();values.enableRegister();values.resetCounts();registerContractFunctions();
  }
  void registerContractFunctions() override {
    registerMemberFunctions(std::make_tuple("act",&AliasProbe::act,FunctionTypes::NonPayable,this));
  }
};

struct Harness {
  static inline std::atomic<size_t> sequence=0;
  const std::string root=SDKTestSuite::createTestDumpPath("promotionRootUndoHost"+std::to_string(sequence++));
  const Options options=SDKTestSuite::getOptionsForTest(root,false,"",26656,26657,0,1,{},0,1000,"1s","0s",8545);
  Blockchain chain{options,"persistent-alias-diagnostic"}; // Never started.
  std::unique_ptr<evmc_vm,decltype(&evmc_destroy)> vm{evmc_create_evmone(),evmc_destroy};
  const Address sender{bytes::hex("0x1000000000000000000000000000000000000001")};
  const Address target{bytes::hex("0x2000000000000000000000000000000000000002")};
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  AliasProbe* probe=nullptr;
  Harness() {
    REQUIRE(vm!=nullptr);
    accounts.emplace(sender,NonNullUniquePtr<Account>(uint256_t("1000000000000000000"),uint64_t(0)));
    auto account=NonNullUniquePtr<Account>(uint256_t(0),uint64_t(1));account->contractType=ContractType::CPP;
    accounts.emplace(target,std::move(account));
    auto owner=std::make_unique<AliasProbe>(target,sender,options.getChainID());probe=owner.get();
    contracts.emplace(target,std::move(owner));
  }
  bool invoke(uint64_t operation,bool simulation=false) {
    probe->entered=false;
    auto context=ExecutionContext::Builder().storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0).blockCoinbase(Address{})
      .txOrigin(sender).blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
    Bytes data=Utils::makeBytes(Utils::sha3(StrConv::stringToBytes("act(uint64)")));data.resize(4);
    Utils::appendBytes(data,ABI::Encoder::encodeData(operation));
    bool threw=false;
    {
      ContractHost host(vm.get(),chain.storage(),Hash{},context);
      Gas gas(1'000'000);EncodedCallMessage message(sender,target,gas,uint256_t(0),data);
      try {if(simulation) (void)host.simulate(message);else (void)host.execute(message);}
      catch(const std::exception&) {threw=true;}
    } // Actual host destruction/finalization before any observation below.
    REQUIRE(probe->entered);
    REQUIRE(probe->getHost()==nullptr);
    return threw;
  }
  void requireValidCache() const {
    REQUIRE(probe->cached!=nullptr);REQUIRE(probe->cached==probe->currentAddress());
  }
};
}

TEST_CASE("A first native map alias in a failed child remains undoable at root abort",
          "[regression][promotion-root-undo]") {
  using namespace PromotionRootUndo;
  Harness failed;
  REQUIRE(failed.probe->current() == 7);
  REQUIRE(failed.invoke(20));
  REQUIRE(failed.probe->cached == failed.probe->currentAddress());
  CHECK(failed.probe->current() == 7);
  CHECK(failed.probe->dumpedScalar() == 7);
}
