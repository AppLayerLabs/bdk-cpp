#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "evmone/evmone.h"
#include "bytes/hex.h"
#include "core/comet.h"
#include "../sdktestsuite.hpp"
#include <chrono>
#include <iostream>
#include <memory>
#include <sys/resource.h>

namespace TStorageResource {
using Clock=std::chrono::steady_clock;
const Address origin{Hex::toBytes("bb00000000000000000000000000000000000001")};
const Hash high{Hex::toBytes("ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff")};
const Hash word{Hex::toBytes("8000000000000000000000000000000000000000000000000000000000000001")};
constexpr uint64_t blockBudget=30'000'000,rootLimit=125'000;
Address unrelated(uint64_t i) {
  Bytes raw(20,0);raw[0]=0xbc;
  for(unsigned j=0;j<8;++j)raw[19-j]=uint8_t(i>>(8*j));
  return Address(raw);
}
int64_t cpuMicros(const rusage& r) {
  return int64_t(r.ru_utime.tv_sec+r.ru_stime.tv_sec)*1'000'000+r.ru_utime.tv_usec+r.ru_stime.tv_usec;
}
int64_t elapsed(Clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
}
class Probe final : public BaseContract {
public:
  using ConstructorArguments=std::tuple<>;
  inline static unsigned entries=0;
  Probe(const Address& at,const Address& creator,const uint64_t& chain)
    :BaseContract("StorageResourceProbe",at,creator,chain){++entries;}
  static void registerContract(){ContractReflectionInterface::registerContractMethods<Probe>({});}
};
struct OfflineChain : Blockchain {using Blockchain::Blockchain;Storage& storage(){return storage_;}};
struct Fixture {
  const std::string root=SDKTestSuite::createTestDumpPath("storageResource");
  const Options options=SDKTestSuite::getOptionsForTest(root);
  OfflineChain chain{options,root};
  std::unique_ptr<evmc_vm,void(*)(evmc_vm*)> vm{evmc_create_evmone(),evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  CreateContractFuncsType funcs;
  ExecutionContext context=ExecutionContext::Builder().storage(storage).storageOccupancy(occupancy)
    .accounts(accounts).contracts(contracts).evmContracts(code).blockGasLimit(blockBudget)
    .blockNumber(1).blockTimestamp(1).txIndex(0).blockCoinbase(Address{}).txOrigin(origin)
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
  const Bytes initcode{0x00}; // Real evmone STOP, no deposit/code-store gas.
  const Address manager=ProtocolContractAddresses.at("ContractManager");
  Bytes nativeInput;
  Fixture() {
    REQUIRE(vm);Probe::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<Probe>>(funcs);
    const auto selector=UintConv::uint32ToBytes(funcs.begin()->first.value);
    nativeInput.assign(selector.begin(),selector.end());
    context.createAccount(origin).setBalance(1);
    context.addContract(manager,std::make_unique<ContractManager>(contracts,funcs,options));
    context.commit();
  }
  Address destination(unsigned route,uint64_t i) const {
    if(route>=5) {const Hash salt{uint256_t(i)};return generateContractAddress(origin,salt,initcode);}
    return generateContractAddress(i,origin);
  }
  void populate(uint64_t rows,bool distributed) {
    storage.reserve(rows+2048);
    for(uint64_t i=0;i<rows;++i) {
      const Address at=unrelated(distributed?i:0);
      storage.emplace(StorageKeyView(at,Hash(uint256_t(i))),i%2?word:Hash{});
    }
  }
};
}

TEST_CASE("Real indexed creation paths fit one measured gross-gas block across storage populations",
          "[regression][create-storage-resource]") {
  using namespace TStorageResource;
  // This is a bounded host execution envelope, not proposal/scheduler throughput
  // or a production maximum. Timings are observations; row work and gas are the
  // deterministic assertions. EOA envelope nonce updates are applied by fixture.
  CHECK(COMETBFT_BLOCK_PARAM_MAX_GAS==blockBudget);
  CHECK(EVM_CONTRACT_CREATION_COST==100'000);CHECK(CPP_CONTRACT_CREATION_COST==50'000);
  for(uint64_t rows:{0ULL,4096ULL,65536ULL,262144ULL})
    for(bool distributed:{false,true})for(unsigned route=0;route<7;++route) {
      DYNAMIC_SECTION("rows="<<rows<<" distributed="<<distributed<<" route="<<route) {
        Fixture env;env.populate(rows,distributed);
        const bool native=route<3,collision=route==1||route==4||route==6,low=route==2;
        const uint64_t perAttempt=low?21'000:(native?71'000:(collision?rootLimit:121'000));
        const uint64_t attempts=blockBudget/perAttempt;
        for(uint64_t i=0;i<attempts;++i) {
          const Address at=env.destination(route,i);
          // Full-width high keys, appended after unrelated rows. Zero-valued
          // destination rows remain admissible and never enter the index.
          env.storage.emplace(StorageKeyView(at,high),collision?word:Hash{});
        }
        const auto rebuildStart=Clock::now();
        env.occupancy=ExecutionContext::buildStorageOccupancy(env.storage);
        const auto rebuildUs=elapsed(rebuildStart);
        const auto initialRows=env.storage.size(),initialAccounts=env.accounts.size();
        const unsigned constructorBefore=Probe::entries;
        rusage before{},after{};REQUIRE(getrusage(RUSAGE_SELF,&before)==0);
        const auto start=Clock::now();uint64_t gross=0,declared=0,successes=0,failures=0;
        for(uint64_t i=0;i<attempts;++i) {
          // State owns this EOA envelope nonce; native/internal-creator nonce
          // lifecycle is covered independently by the creation-journal cases.
          env.context.createAccount(origin).setNonce(i);env.context.commit();
          const Address expected=env.destination(route,i);
          CHECK(blockGasWithinBudget(blockBudget,declared,uint256_t(perAttempt)));
          Gas gas(perAttempt);bool succeeded=false;std::string error;
          {
            ContractHost host(env.vm.get(),env.chain.storage(),Hash{},env.context,
                              ContractHost::ExecutionMode::IncludedTransaction);
            try {
              if(native) {
                EncodedCallMessage msg(origin,env.manager,gas,uint256_t(low||collision?2:0),env.nativeInput);
                host.execute(msg);
              } else if(route<5) {
                EncodedCreateMessage msg(origin,gas,uint256_t(0),env.initcode);
                const Address actual=host.execute(msg);CHECK(actual==expected);
              } else {
                const Hash salt{uint256_t(i)};
                EncodedSaltCreateMessage msg(origin,gas,uint256_t(0),env.initcode,salt);
                const Address actual=host.execute(msg);CHECK(actual==expected);
              }
              succeeded=true;
            } catch(const std::exception& e){error=e.what();}
          }
          CHECK(succeeded==(!collision&&!low));
          if(succeeded) {
            ++successes;CHECK(env.context.getAccount(expected).getNonce()==1);
            CHECK(env.context.getAccount(expected).getBalance()==0);
          } else {
            ++failures;CHECK_FALSE(env.context.accountExists(expected));
            CHECK(error.find(collision?"creation destination collides":"insufficient funds")!=std::string::npos);
          }
          const auto used=perAttempt-uint64_t(gas);CHECK(used==perAttempt);gross+=used;
        }
        const auto wallUs=elapsed(start);REQUIRE(getrusage(RUSAGE_SELF,&after)==0);
        CHECK(gross<=blockBudget);CHECK(declared==gross);
        CHECK_FALSE(blockGasWithinBudget(blockBudget,declared,uint256_t(perAttempt)));
        CHECK(env.context.debugCreationStorageRowsExamined()==0);
        CHECK(env.storage.size()==initialRows);
        CHECK(env.context.getAccount(origin).getBalance()==1);
        CHECK(env.context.getAccount(env.manager).getBalance()==0);
        CHECK(env.accounts.size()==initialAccounts+successes);
        CHECK(Probe::entries-constructorBefore==(native?successes:0));
        CHECK(successes+failures==attempts);
        std::cout<<"CREATION_RESOURCE "<<json{{"unrelated_rows",rows},{"stored_rows",env.storage.size()},
          {"distributed",distributed},{"route",route},{"attempts",attempts},{"successes",successes},{"failures",failures},
          {"gross_gas",gross},{"declared_gas",declared},{"per_attempt_limit",perAttempt},{"block_budget",blockBudget},{"persistent_rows_examined",env.context.debugCreationStorageRowsExamined()},
          {"index_addresses",env.occupancy.nonzero.size()},{"index_rebuild_us",rebuildUs},{"wall_us",wallUs},
          {"cpu_us",cpuMicros(after)-cpuMicros(before)},{"peak_rss_kb",after.ru_maxrss},
          {"source_traced_index_lookups_per_attempt",native&&!collision&&!low?2:1}}.dump()<<'\n';
      }
    }
}

TEST_CASE("Explicit standalone occupancy fallback retains measured whole-map work",
          "[regression][create-storage-resource]") {
  using namespace TStorageResource;
  for(uint64_t rows:{0ULL,4096ULL,65536ULL}) {
    DYNAMIC_SECTION("rows="<<rows) {
      ExecutionContext::Storage storage;
      for(uint64_t i=0;i<rows;++i) {const Address at=unrelated(i);storage.emplace(StorageKeyView(at,high),word);}
      ExecutionContext::Accounts accounts;ExecutionContext::Contracts contracts;ExecutionContext::EVMContracts code;
      auto context=ExecutionContext::Builder().storage(storage).accounts(accounts).contracts(contracts).evmContracts(code)
        .blockGasLimit(blockBudget).blockNumber(0).blockTimestamp(0).txIndex(0).blockCoinbase(Address{}).txOrigin(origin)
        .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
      constexpr uint64_t attempts=32;const auto start=Clock::now();
      for(uint64_t i=0;i<attempts;++i)CHECK_FALSE(context.inspectCreationDestination(origin).collision());
      CHECK(context.debugCreationStorageRowsExamined()==rows*attempts);
      std::cout<<"STANDALONE_SCAN "<<json{{"stored_rows",rows},{"attempts",attempts},
        {"persistent_rows_examined",context.debugCreationStorageRowsExamined()},{"wall_us",elapsed(start)}}.dump()<<'\n';
    }
  }
}

TEST_CASE("Durable VM storage population rebuilds exact occupancy once on legacy and modern restore",
          "[regression][create-storage-resource]") {
  using namespace TStorageResource;
  const auto root=SDKTestSuite::createTestDumpPath("resourceSnapshot");
  Blockchain chain(SDKTestSuite::getOptionsForTest(root),root);
  const Bytes validator=Secp256k1::toPub(PrivKey(Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  chain.state().initChain(9,1'700'000'000ULL,{{validator,10}});
  const auto seed=root+"/seed";chain.state().saveSnapshot(seed);
  const auto legacy=root+"/legacy";
  constexpr uint64_t rowCount=65536;
  {
    DBBatch batch;
    for(const auto& row:DB(seed).getBatch(Bytes{}))batch.push_back(row);
    for(uint64_t i=0;i<rowCount;++i) {
      const Address at=unrelated(i%1024);const Hash slot{uint256_t(i)};
      const auto key=Utils::makeBytes(bytes::join(at,slot));
      batch.push_back(key,i%2?word:Hash{},DBPrefix::vmStorage);
    }
    DB db(legacy);REQUIRE(db.putBatch(batch));
  }
  rusage before{},after{};REQUIRE(getrusage(RUSAGE_SELF,&before)==0);
  const auto start=Clock::now();REQUIRE_NOTHROW(chain.state().loadOldSnapshot(legacy));
  const auto oldUs=elapsed(start);CHECK(chain.state().debugStorageOccupancyMatchesMap());
  for(uint64_t i=0;i<1024;++i)CHECK(chain.state().debugStorageOccupancyCount(unrelated(i))==(i%2?64:0));
  const auto image=root+"/modern";chain.state().saveSnapshot(image);
  CHECK(DB(image).getBatch(DBPrefix::vmStorage).size()==rowCount);
  const auto reRoot=SDKTestSuite::createTestDumpPath("resourceSnapshotReload");
  Blockchain restored(SDKTestSuite::getOptionsForTest(reRoot),reRoot);
  const auto reStart=Clock::now();REQUIRE_NOTHROW(restored.state().loadSnapshot(image,false));
  const auto reUs=elapsed(reStart);CHECK(restored.state().debugStorageOccupancyMatchesMap());
  for(uint64_t i=0;i<1024;++i)CHECK(restored.state().debugStorageOccupancyCount(unrelated(i))==(i%2?64:0));
  REQUIRE(getrusage(RUSAGE_SELF,&after)==0);
  std::cout<<"STORAGE_REBUILD "<<json{{"durable_rows",rowCount},{"nonzero_rows",rowCount/2},
    {"distinct_nonzero_accounts",512},{"legacy_load_us",oldUs},{"modern_load_us",reUs},
    {"total_cpu_us",cpuMicros(after)-cpuMicros(before)},{"peak_rss_kb",after.ru_maxrss}}.dump()<<'\n';
}
