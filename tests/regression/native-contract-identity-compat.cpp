#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contractfactory.h"
#include "utils/jsonabi.h"
#include "bytes/hex.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <vector>
#include <fstream>
#include <iostream>
#include <set>

namespace TIdentityFreeze {
Address address(uint8_t last) { Bytes raw(20,0);raw[0]=0xba;raw.back()=last;return Address(raw); }
using Normal=std::tuple<ERC20,ERC20Wrapper,NativeWrapper,SimpleContract,DEXV2Pair,DEXV2Factory,
 DEXV2Router02,ERC721,ThrowTestA,ThrowTestB,ThrowTestC,ERC721Test,TestThrowVars,
 RandomnessTest,SnailTracer,SnailTracerOptimized,OrderBook,ERC20Mintable>;
using Testnet=std::tuple<ERC20,NativeWrapper,DEXV2Pair,DEXV2Factory,DEXV2Router02,ERC721,
 ERC721URIStorage,Ownable,ERC20Mintable>;
// The deprecated Pebble entry is excluded here; no constructor/body/ABI
// result is inferred for it. Actual BUILD_TESTNET compilation is separate.
std::vector<std::pair<Bytes,Bytes>> rows(const DBBatch& batch) {
  std::vector<std::pair<Bytes,Bytes>> result;
  for(const auto& entry:batch.getPuts())result.emplace_back(entry.key,entry.value);
  std::sort(result.begin(),result.end());return result;
}
template<class Contract> void freeze(Contract& producer,const char* literalName) {
  CHECK(producer.getContractName()==literalName);
  const auto before=producer.dump();const auto expected=rows(before);
  const auto root=SDKTestSuite::createTestDumpPath(std::string("identityOldProducer-")+literalName);
  DB db(root);REQUIRE(db.putBatch(before));
  Contract restored(producer.getContractAddress(),db);
  CHECK(restored.getContractName()==literalName);CHECK(rows(restored.dump())==expected);
  json output{{"type",literalName},{"address",producer.getContractAddress().hex(true).get()},{"rows",json::array()}};
  for(const auto& [key,value]:expected)
    output["rows"].push_back({{"key",Hex::fromBytes(key).get()},{"value",Hex::fromBytes(value).get()}});
  std::cout<<"NATIVE_OLD_PRODUCER "<<output.dump()<<'\n';
}
template<class Registry> void manager(const char* profile,const std::set<std::string>& golden) {
  JsonAbi::writeManagerABI<Registry>();
  std::ifstream file("ABI/ContractManager.json");REQUIRE(file.good());json abi;file>>abi;
  std::set<std::string> names;
  for(const auto& entry:abi)names.insert(entry.at("name").get<std::string>());
  CHECK(names==golden);
  std::cout<<"NATIVE_MANAGER_NAMES "<<json{{"profile",profile},{"artifact","ABI/ContractManager.json"},{"names",names}}.dump()<<'\n';
}
}

TEST_CASE("Current native snapshot rows and profile manager names are frozen",
          "[regression][native-identity-freeze]") {
  using namespace TIdentityFreeze;
  SimpleContract::registerContract();NativeWrapper::registerContract();
  const Address creator=address(1);
  const std::string name="old-producer";const uint256_t number=37;
  const auto tuple=std::make_tuple(std::string("retained"),uint256_t(11));
  SimpleContract simple(name,number,tuple,address(2),creator,8080);
  NativeWrapper wrapper("Legacy Wrapped","LW",uint8_t(18),address(3),creator,8080);
  freeze(simple,"SimpleContract");freeze(wrapper,"NativeWrapper");
  CHECK(simple.getName()==name);CHECK(simple.getNumber()==number);CHECK(simple.getTuple()==tuple);
  CHECK(wrapper.name()=="Legacy Wrapped");CHECK(wrapper.symbol()=="LW");CHECK(wrapper.decimals()==18);
  Bytes calldata{0x90,0xf6,0x73,0x2b};Utils::appendBytes(calldata,ABI::Encoder::encodeData(name,number,tuple));
  std::cout<<"NATIVE_OLD_CALLDATA "<<json{{"signature","createNewSimpleContractContract(string,uint256,(string,uint256))"},{"bytes",Hex::fromBytes(calldata).get()}}.dump()<<'\n';
  manager<Normal>("normal-supported",{"createNewERC20Contract","createNewERC20WrapperContract","createNewNativeWrapperContract",
    "createNewSimpleContractContract","createNewDEXV2PairContract","createNewDEXV2FactoryContract","createNewDEXV2Router02Contract",
    "createNewERC721Contract","createNewThrowTestAContract","createNewThrowTestBContract","createNewThrowTestCContract",
    "createNewERC721TestContract","createNewTestThrowVarsContract","createNewRandomnessTestContract","createNewSnailTracerContract",
    "createNewSnailTracerOptimizedContract","createNewOrderBookContract","createNewERC20MintableContract",
    "getDeployedContracts","getDeployedContractsForCreator"});
  manager<Testnet>("testnet-listed-supported",{"createNewERC20Contract","createNewNativeWrapperContract","createNewDEXV2PairContract",
    "createNewDEXV2FactoryContract","createNewDEXV2Router02Contract","createNewERC721Contract","createNewERC721URIStorageContract",
    "createNewOwnableContract","createNewERC20MintableContract","getDeployedContracts","getDeployedContractsForCreator"});
}
