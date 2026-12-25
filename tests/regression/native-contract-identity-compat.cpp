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
#include "evmone/evmone.h"
#include <memory>
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "core/comet.h"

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

// A source rename must not become a storage/wire/ABI rename. The declaration
// deliberately works on both the old implementation and the metadata fix.
namespace TIdentityCompat {
class RenamedSimple final : public SimpleContract { public: using SimpleContract::SimpleContract; };
}
namespace NativeIdentity {
template<class T> struct Definition;
template<> struct Definition<TIdentityCompat::RenamedSimple> {
  static constexpr std::string_view name = "SimpleContract";
};
}
namespace TIdentityCompat {
using namespace TIdentityFreeze;
const Address identitySender=address(1),oldSimple=address(2),oldWrapper=address(3),unknownAddress=address(4),packedCreator=address(5);
template<class Tag, typename Tag::Member Pointer> struct Inspect {
  friend typename Tag::Member inspect(Tag) { return Pointer; }
};
struct Loader {
  using Member = bool (ContractManager::*)(const DBEntry&, const Address&, const DB&);
  friend Member inspect(Loader);
};
template struct Inspect<Loader, &ContractManager::loadFromDBT<RenamedSimple, DBEntry>>;
// Literal producer bytes copied from the output of the implementation before the rename.
// These are never regenerated from the current implementation.
const json oldRows = json::parse(R"OLD_ROWS([{"type":"SimpleContract","address":"0xba00000000000000000000000000000000000002","rows":[{"key":"0006ba00000000000000000000000000000000000002636f6e7472616374416464726573735f","value":"ba00000000000000000000000000000000000002"},{"key":"0006ba00000000000000000000000000000000000002636f6e7472616374436861696e49645f","value":"0000000000001f90"},{"key":"0006ba00000000000000000000000000000000000002636f6e747261637443726561746f725f","value":"ba00000000000000000000000000000000000001"},{"key":"0006ba00000000000000000000000000000000000002636f6e74726163744e616d655f","value":"53696d706c65436f6e7472616374"},{"key":"0006ba000000000000000000000000000000000000026e616d655f","value":"6f6c642d70726f6475636572"},{"key":"0006ba000000000000000000000000000000000000026e756d6265725f","value":"0000000000000000000000000000000000000000000000000000000000000025"},{"key":"0006ba000000000000000000000000000000000000027475706c655f6e616d65","value":"72657461696e6564"},{"key":"0006ba000000000000000000000000000000000000027475706c655f6e756d626572","value":"000000000000000000000000000000000000000000000000000000000000000b"}]},{"type":"NativeWrapper","address":"0xba00000000000000000000000000000000000003","rows":[{"key":"0006ba0000000000000000000000000000000000000362616c616e6365735fba00000000000000000000000000000000000001","value":""},{"key":"0006ba00000000000000000000000000000000000003636f6e7472616374416464726573735f","value":"ba00000000000000000000000000000000000003"},{"key":"0006ba00000000000000000000000000000000000003636f6e7472616374416464726573735f","value":"ba00000000000000000000000000000000000003"},{"key":"0006ba00000000000000000000000000000000000003636f6e7472616374436861696e49645f","value":"0000000000001f90"},{"key":"0006ba00000000000000000000000000000000000003636f6e7472616374436861696e49645f","value":"0000000000001f90"},{"key":"0006ba00000000000000000000000000000000000003636f6e747261637443726561746f725f","value":"ba00000000000000000000000000000000000001"},{"key":"0006ba00000000000000000000000000000000000003636f6e747261637443726561746f725f","value":"ba00000000000000000000000000000000000001"},{"key":"0006ba00000000000000000000000000000000000003636f6e74726163744e616d655f","value":"4e617469766557726170706572"},{"key":"0006ba00000000000000000000000000000000000003636f6e74726163744e616d655f","value":"4e617469766557726170706572"},{"key":"0006ba00000000000000000000000000000000000003646563696d616c735f","value":"12"},{"key":"0006ba0000000000000000000000000000000000000365726332305f6175785f4d","value":"42444b320200000000000000000000000000000000000000000000000000"},{"key":"0006ba000000000000000000000000000000000000036e616d655f","value":"4c65676163792057726170706564"},{"key":"0006ba0000000000000000000000000000000000000373796d626f6c5f","value":"4c57"},{"key":"0006ba00000000000000000000000000000000000003746f74616c537570706c795f","value":"0000000000000000000000000000000000000000000000000000000000000000"}]}])OLD_ROWS");
const Bytes oldCalldata = Hex::toBytes("90f6732b0000000000000000000000000000000000000000000000000000000000000060000000000000000000000000000000000000000000000000000000000000002500000000000000000000000000000000000000000000000000000000000000a0000000000000000000000000000000000000000000000000000000000000000c6f6c642d70726f647563657200000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000040000000000000000000000000000000000000000000000000000000000000000b000000000000000000000000000000000000000000000000000000000000000872657461696e6564000000000000000000000000000000000000000000000000");
const json golden = json::parse(R"GOLDEN([{"name":"ERC20","arguments":"string,string,uint8,uint256","signature":"createNewERC20Contract(string,string,uint8,uint256)","selector":"0xb74e5ed5","profiles":"PT","snapshot_type":"ERC20","abi_artifact":"ABI/ERC20.json"},{"name":"ERC20Wrapper","arguments":"","signature":"createNewERC20WrapperContract()","selector":"0x97aa51a3","profiles":"P","snapshot_type":"ERC20Wrapper","abi_artifact":"ABI/ERC20Wrapper.json"},{"name":"NativeWrapper","arguments":"string,string,uint8","signature":"createNewNativeWrapperContract(string,string,uint8)","selector":"0xb296fad4","profiles":"PT","snapshot_type":"NativeWrapper","abi_artifact":"ABI/NativeWrapper.json"},{"name":"SimpleContract","arguments":"string,uint256,(string,uint256)","signature":"createNewSimpleContractContract(string,uint256,(string,uint256))","selector":"0x90f6732b","profiles":"P","snapshot_type":"SimpleContract","abi_artifact":"ABI/SimpleContract.json"},{"name":"DEXV2Pair","arguments":"","signature":"createNewDEXV2PairContract()","selector":"0x7209b759","profiles":"PT","snapshot_type":"DEXV2Pair","abi_artifact":"ABI/DEXV2Pair.json"},{"name":"DEXV2Factory","arguments":"address","signature":"createNewDEXV2FactoryContract(address)","selector":"0xf02da5d2","profiles":"PT","snapshot_type":"DEXV2Factory","abi_artifact":"ABI/DEXV2Factory.json"},{"name":"DEXV2Router02","arguments":"address,address","signature":"createNewDEXV2Router02Contract(address,address)","selector":"0x5d0ba0d6","profiles":"PT","snapshot_type":"DEXV2Router02","abi_artifact":"ABI/DEXV2Router02.json"},{"name":"ERC721","arguments":"string,string","signature":"createNewERC721Contract(string,string)","selector":"0x8447dcea","profiles":"PT","snapshot_type":"ERC721","abi_artifact":"ABI/ERC721.json"},{"name":"ThrowTestA","arguments":"","signature":"createNewThrowTestAContract()","selector":"0x6a025712","profiles":"P","snapshot_type":"ThrowTestA","abi_artifact":"ABI/ThrowTestA.json"},{"name":"ThrowTestB","arguments":"","signature":"createNewThrowTestBContract()","selector":"0xd0f59623","profiles":"P","snapshot_type":"ThrowTestB","abi_artifact":"ABI/ThrowTestB.json"},{"name":"ThrowTestC","arguments":"","signature":"createNewThrowTestCContract()","selector":"0x022367af","profiles":"P","snapshot_type":"ThrowTestC","abi_artifact":"ABI/ThrowTestC.json"},{"name":"ERC721Test","arguments":"string,string,uint64","signature":"createNewERC721TestContract(string,string,uint64)","selector":"0x66ea4aa7","profiles":"P","snapshot_type":"ERC721Test","abi_artifact":"ABI/ERC721Test.json"},{"name":"TestThrowVars","arguments":"string,string,string","signature":"createNewTestThrowVarsContract(string,string,string)","selector":"0x6d805898","profiles":"P","snapshot_type":"TestThrowVars","abi_artifact":"ABI/TestThrowVars.json"},{"name":"RandomnessTest","arguments":"","signature":"createNewRandomnessTestContract()","selector":"0x7376a749","profiles":"P","snapshot_type":"RandomnessTest","abi_artifact":"ABI/RandomnessTest.json"},{"name":"SnailTracer","arguments":"int256,int256","signature":"createNewSnailTracerContract(int256,int256)","selector":"0x83f9f76f","profiles":"P","snapshot_type":"SnailTracer","abi_artifact":"ABI/SnailTracer.json"},{"name":"SnailTracerOptimized","arguments":"int136,int136","signature":"createNewSnailTracerOptimizedContract(int136,int136)","selector":"0xe18ad754","profiles":"P","snapshot_type":"SnailTracerOptimized","abi_artifact":"ABI/SnailTracerOptimized.json"},{"name":"OrderBook","arguments":"address,string,uint8,address,string,uint8","signature":"createNewOrderBookContract(address,string,uint8,address,string,uint8)","selector":"0x6c7ce254","profiles":"P","snapshot_type":"OrderBook","abi_artifact":"ABI/OrderBook.json"},{"name":"ERC20Mintable","arguments":"string,string,uint8","signature":"createNewERC20MintableContract(string,string,uint8)","selector":"0x4f861ed5","profiles":"PT","snapshot_type":"ERC20Mintable","abi_artifact":"ABI/ERC20Mintable.json"},{"name":"Ownable","arguments":"address","signature":"createNewOwnableContract(address)","selector":"0x89a3e487","profiles":"T","snapshot_type":"Ownable","abi_artifact":"ABI/Ownable.json"},{"name":"ERC721URIStorage","arguments":"string,string","signature":"createNewERC721URIStorageContract(string,string)","selector":"0x49af68d2","profiles":"T","snapshot_type":"ERC721URIStorage","abi_artifact":"ABI/ERC721URIStorage.json"}])GOLDEN");
// DEXV2Router02 changed because two argument names of swapTokensForExactNative were wrong.
const json artifactHashes = json::parse(R"HASHES({"ContractManager.json":"f615d615c27f093549af2eed1c564f6e91d3f7153c10f41f5d92863b54da1b3a","DEXV2Factory.json":"859f6d2488670196d71e66be771825587968061d558df287541e40f0f749de92","DEXV2Pair.json":"f209b25ce3bfffa43a79ae9e2a0ef5803c10203a4a29f9929b4ebe55bd099a7f","DEXV2Router02.json":"2f261824e9486c6775a3b565093409d05c38231f04a5563c503c7a6c09fe50d9","ERC20.json":"3efd94ba34eb57f0a2c545aa1279af28d05f041f396c318b785eda4b0e85190a","ERC20Mintable.json":"20900de1e9ddbdd5bce857ad8e914b77f7b7563f066cf84ffbc06c9d9513f7f4","ERC20Wrapper.json":"4ed760d2d9ea6a8701f8bf96d582f50f286a3ba22caf3c93dcafcbd72483c20c","ERC721.json":"fe6d3d5c62ee3e118b5033097e8a27b9bcb074d239f8664b02f2b4c29b70ba1e","ERC721Test.json":"ac87569c8c8a004d3b5c7ea37e7f6c8017128ff15aeeed79b3c8653cd3afb365","ERC721URIStorage.json":"fe6d3d5c62ee3e118b5033097e8a27b9bcb074d239f8664b02f2b4c29b70ba1e","NativeWrapper.json":"35a1b5df9fd5b4565031838d0782810318e1ad70a4adfc97f0b97f76703f159b","OrderBook.json":"aed2261c302f5bac1696bfad4ffbdc4763daaeb7c1d668c85e5d710291517d03","Ownable.json":"958b1645b7b4e27c28841e4a56f4cdf60f88fff533102f62e8260d4de1aa3baa","RandomnessTest.json":"9dd0aaba6000d689e9a5b8333bcc9296f21bfd10523a170574e15d975d2ece5b","SimpleContract.json":"3c5b3c0ceaa29e365a180bb5785b5447091338ffc765e541b40a3665e225e9c8","SnailTracer.json":"22132404e121410a4b205d0f1c22bbab7ec4c89222969725b3dc62339efce270","SnailTracerOptimized.json":"99f42d269b486ad314449e6cb1431b628fd60979458a0b7326710be7b5726a66","TestThrowVars.json":"c031cb552a2a18ebb22368986426c9c47d5abaa9fb44e8eaa5ba7d9704e58fd9","ThrowTestA.json":"02f4b80dc274bc2745d3fca4de119f8f47dce6fbac3d158e9b639f25056ce615","ThrowTestB.json":"a3fe9f097d380b27a96f6b5cbff6d64e41480c0e22a2a9770fe655b02eb6fd1e","ThrowTestC.json":"5283648ea9d3ba6369fc60536a967daa6ed5d9f3f8bf77cd2afc9c9dbd81afa2"})HASHES");
DBBatch oldBatch() {
  DBBatch batch;
  for (const auto& contract : oldRows)
    for (const auto& row : contract.at("rows"))
      batch.push_back(DBEntry(Hex::toBytes(row.at("key").get<std::string>()),
                             Hex::toBytes(row.at("value").get<std::string>())));
  return batch;
}
void logical(const SimpleContract& simple) {
  CHECK(simple.getContractName()=="SimpleContract");
  CHECK(simple.getName()=="old-producer");CHECK(simple.getNumber()==37);
  CHECK(simple.getTuple()==std::make_tuple(std::string("retained"),uint256_t(11)));
}
struct OfflineChain : Blockchain { using Blockchain::Blockchain; Storage& storage(){return storage_;} };
struct Fixture {
  const std::string root=SDKTestSuite::createTestDumpPath("stableIdentity");
  const Options options=SDKTestSuite::getOptionsForTest(root);
  OfflineChain chain{options,root};
  std::unique_ptr<evmc_vm,void(*)(evmc_vm*)> vm{evmc_create_evmone(),evmc_destroy};
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  CreateContractFuncsType funcs;
  ExecutionContext context=ExecutionContext::Builder().storage(slots).storageOccupancy(occupancy)
    .accounts(accounts).contracts(contracts).evmContracts(code).blockGasLimit(3'000'000)
    .blockNumber(1).blockTimestamp(1).txIndex(0).blockCoinbase(Address{}).txOrigin(identitySender)
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
  ContractManager* manager=nullptr;
  Fixture() {
    SimpleContract::registerContract();NativeWrapper::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<RenamedSimple>>(funcs);
    auto owned=std::make_unique<ContractManager>(contracts,funcs,options);manager=owned.get();
    context.addContract(ProtocolContractAddresses.at("ContractManager"),std::move(owned));
    context.createAccount(identitySender).setBalance(1'000'000);
    context.commit();
  }
};
template<class T> void manifest() {
  const auto name=Utils::getRealTypeName<T>();
  const auto found=std::find_if(golden.begin(),golden.end(),[&](const auto& entry){return entry.at("name")==name;});
  REQUIRE(found!=golden.end());CAPTURE(name);
  T::registerContract();
  const auto desc=ContractReflectionInterface::getConstructorDataStructure<T>();
  const auto signature=desc.name+"("+ContractReflectionInterface::getConstructorArgumentTypesString<T>()+")";
  CHECK(signature==found->at("signature").template get<std::string>());
  CreateContractFuncsType funcs;
  ContractFactory::addContractFuncs<T>([](const auto&,const auto&,auto&,const auto&,auto*){},funcs);
  REQUIRE(funcs.size()==1);
  CHECK(funcs.begin()->first==Functor(UintConv::bytesToUint32(Hex::toBytes(found->at("selector").template get<std::string>()))));
  JsonAbi::writeContractToJson<T>();
  const auto artifact=found->at("abi_artifact").template get<std::string>();
  std::ifstream file(artifact,std::ios::binary);REQUIRE(file.good());
  const std::string bytes((std::istreambuf_iterator<char>(file)),std::istreambuf_iterator<char>());
  CHECK(Utils::sha256(StrConv::stringToBytes(bytes)).hex().get()==artifactHashes.at(artifact.substr(4)).template get<std::string>());
}
template<class... Ts> void manifests(std::tuple<Ts...>*) { (manifest<Ts>(),...); }
}

TEST_CASE("Renamed native type retains historical constructor selector reflection and ABI filename",
          "[regression][native-identity-compat]") {
  using namespace TIdentityCompat;
  SimpleContract::registerContract();
  CHECK(Utils::getRealTypeName<RenamedSimple>()=="SimpleContract");
  CHECK(ContractReflectionInterface::isContractFunctionsRegistered<RenamedSimple>());
  CHECK_NOTHROW(ContractReflectionInterface::getConstructorDataStructure<RenamedSimple>());
  CreateContractFuncsType funcs;
  int selected=0;
  const CreateContractFuncsType::mapped_type cb=[&](const auto&,const auto&,auto&,const auto&,auto*){++selected;};
  ContractFactory::addContractFuncs<RenamedSimple>(cb,funcs);
  CHECK(funcs.contains(Functor(0x90f6732b)));
  if (funcs.contains(Functor(0x90f6732b))) {
    ExecutionContext::Contracts dummy;
    funcs.at(Functor(0x90f6732b))(evmc_message{},Address{},dummy,8080,nullptr);CHECK(selected==1);
  }
  // The alias is the same identity, so adding both types must reject ambiguity.
  CHECK_THROWS_AS(ContractFactory::addContractFuncs<SimpleContract>(cb,funcs),DynamicException);
  CHECK(funcs.size()==1);
  CHECK_FALSE(funcs.contains(Functor(0xffffffff)));
  std::filesystem::remove("ABI/SimpleContract.json");
  CHECK_NOTHROW(JsonAbi::writeContractToJson<RenamedSimple>());
  CHECK(std::filesystem::exists("ABI/SimpleContract.json"));
  if (std::filesystem::exists("ABI/SimpleContract.json")) {
    std::ifstream file("ABI/SimpleContract.json",std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(file)),std::istreambuf_iterator<char>());
    CHECK(Utils::sha256(StrConv::stringToBytes(bytes)).hex().get()=="3c5b3c0ceaa29e365a180bb5785b5447091338ffc765e541b40a3665e225e9c8");
  }
}

TEST_CASE("Old producer rows load through renamed native identity and reject unknown names",
          "[regression][native-identity-compat]") {
  using namespace TIdentityCompat;
  Fixture env;
  DB db(env.root+"/old-producer");REQUIRE(db.putBatch(oldBatch()));
  // Original classes and renamed loader consume the same fixed producer bytes.
  SimpleContract original(oldSimple,db);logical(original);
  NativeWrapper wrapper(oldWrapper,db);
  CHECK(wrapper.getContractName()=="NativeWrapper");CHECK(wrapper.name()=="Legacy Wrapped");
  CHECK(wrapper.symbol()=="LW");CHECK(wrapper.decimals()==18);CHECK(wrapper.totalSupply()==0);
  const DBEntry known(Bytes(oldSimple.asBytes()),StrConv::stringToBytes("SimpleContract"));
  const DBEntry unknown(Bytes(unknownAddress.asBytes()),StrConv::stringToBytes("UnknownNative"));
  const auto size=env.contracts.size();
  CHECK_FALSE((env.manager->*inspect(Loader{}))(unknown,unknownAddress,db));
  CHECK(env.contracts.size()==size);
  const bool loaded=(env.manager->*inspect(Loader{}))(known,oldSimple,db);
  REQUIRE(loaded);REQUIRE(env.contracts.size()==size+1);
  const auto* renamed=dynamic_cast<const RenamedSimple*>(env.contracts.at(oldSimple).get());
  REQUIRE(renamed);logical(*renamed);CHECK(rows(renamed->dump())==rows(original.dump()));
  CHECK(renamed->getContractCreator()==identitySender);CHECK(renamed->getContractChainId()==8080);
}

TEST_CASE("Historical calldata and packed renamed creation dispatch to the intended class",
          "[regression][native-identity-compat]") {
  using namespace TIdentityCompat;
  SECTION("old literal encoded call") {
    Fixture env;Gas gas(1'000'000);
    EncodedCallMessage msg(identitySender,ProtocolContractAddresses.at("ContractManager"),gas,uint256_t(0),oldCalldata);
    ContractHost host(env.vm.get(),env.chain.storage(),Hash{},env.context,ContractHost::ExecutionMode::IncludedTransaction);
    REQUIRE_NOTHROW(host.execute(msg));
    const Address deployed=generateContractAddress(uint64_t(0),identitySender);
    const auto* renamed=dynamic_cast<const RenamedSimple*>(&env.context.getContract(deployed));
    REQUIRE(renamed);logical(*renamed);
    CHECK(env.context.getAccount(deployed).getNonce()==1);
    CHECK(env.context.getAccount(identitySender).getBalance()==1'000'000);
    Gas rejectedGas(1'000'000);const Bytes unknown{0xff,0xff,0xff,0xff};
    EncodedCallMessage rejected(identitySender,ProtocolContractAddresses.at("ContractManager"),rejectedGas,uint256_t(0),unknown);
    CHECK_THROWS(host.execute(rejected));CHECK(env.contracts.size()==2);
    logical(dynamic_cast<const SimpleContract&>(env.context.getContract(deployed)));
  }
  SECTION("packed renamed type routed to historical selector") {
    Fixture env;
    auto creator=std::make_unique<SimpleContract>("creator",uint256_t(0),std::make_tuple(std::string{},uint256_t(0)),packedCreator,identitySender,8080);
    auto* caller=creator.get();env.context.addContract(packedCreator,std::move(creator));env.context.commit();
    Gas gas(1'000'000);
    const std::string name="old-producer";const uint256_t number=37;
    const auto tuple=std::make_tuple(std::string("retained"),uint256_t(11));
    PackedCreateMessage<RenamedSimple,const std::string&,const uint256_t&,const decltype(tuple)&>
      msg(packedCreator,gas,uint256_t(0),*caller,name,number,tuple);
    ContractHost host(env.vm.get(),env.chain.storage(),Hash{},env.context,ContractHost::ExecutionMode::IncludedTransaction);
    Address deployed;
    REQUIRE_NOTHROW(deployed=host.execute(msg));
    CHECK(deployed==generateContractAddress(uint64_t(1),packedCreator));
    logical(dynamic_cast<const RenamedSimple&>(env.context.getContract(deployed)));
    CHECK(env.context.getAccount(packedCreator).getNonce()==2);
  }
}

TEST_CASE("Native profile signatures selectors and ABI artifacts equal the original literal goldens",
          "[regression][native-identity-compat]") {
  using namespace TIdentityCompat;
  manifests(static_cast<Normal*>(nullptr));
  manifest<Ownable>();manifest<ERC721URIStorage>();
}

TEST_CASE("Old producer native records and historical transactions retain state fees and reload parity",
          "[regression][native-identity-compat]") {
  using namespace TIdentityCompat;
  const auto root=SDKTestSuite::createTestDumpPath("identityState");
  const auto options=SDKTestSuite::getOptionsForTest(root);
  Blockchain original(options,root);
  const PrivKey key=Hash(Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000004"));
  const Address signer=Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator=Secp256k1::toPub(PrivKey(Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  original.state().initChain(9,1'700'000'000ULL,{{validator,10}});
  const uint256_t initialBalance("1000000000000000000000");
  original.state().setBalance(signer,initialBalance);
  const auto seed=root+"/seed";original.state().saveSnapshot(seed);
  // Retain the protocol state from a genuine snapshot and import the exact
  // original native rows through the explicit legacy (uncertified) loader.
  const auto legacy=root+"/legacy";
  {
    DBBatch batch=oldBatch();
    const auto fixed=batch;
    batch=DBBatch{};
    for(const auto& row:DB(seed).getBatch(Bytes{}))batch.push_back(row);
    for(const auto& row:fixed.getPuts())batch.push_back(row);
    for(const auto& [at,name,balance]:std::vector<std::tuple<Address,std::string,uint256_t>>{
      {oldSimple,"SimpleContract",7},{oldWrapper,"NativeWrapper",13}}) {
      Account account;account.nonce=1;account.balance=balance;account.contractType=ContractType::CPP;
      batch.push_back(at,account.serialize(),DBPrefix::nativeAccounts);
      batch.push_back(at,StrConv::stringToBytes(name),DBPrefix::contractManager);
    }
    DB db(legacy);REQUIRE(db.putBatch(batch));
  }
  REQUIRE_NOTHROW(original.state().loadOldSnapshot(legacy));
  const auto checkpoint=root+"/checkpoint";original.state().saveSnapshot(checkpoint);
  const auto reloadRoot=SDKTestSuite::createTestDumpPath("identityReload");
  Blockchain restored(SDKTestSuite::getOptionsForTest(reloadRoot),reloadRoot);
  REQUIRE_NOTHROW(restored.state().loadSnapshot(checkpoint,false));
  CHECK(restored.state().getCppContracts()==original.state().getCppContracts());
  for(auto* state:{&original.state(),&restored.state()}) {
    CHECK(state->getNativeBalance(oldSimple)==7);CHECK(state->getNativeBalance(oldWrapper)==13);
    CHECK(state->getNativeNonce(oldSimple)==1);CHECK(state->getNativeNonce(oldWrapper)==1);
  }
  std::vector<uint64_t> totalUsed(2,0);
  for(uint64_t nonce=0;nonce<2;++nonce) {
    const Bytes input=nonce==0?oldCalldata:Bytes{0xff,0xff,0xff,0xff};
    TxBlock signedTx(ProtocolContractAddresses.at("ContractManager"),signer,input,options.getChainID(),
      nonce,uint256_t(0),uint256_t(0),uint256_t(5'000'000'000ULL),uint256_t(1'000'000),key,{});
    auto tx=std::make_shared<TxBlock>(signedTx.rlpSerialize(),options.getChainID());
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)),Hash{},Hash{},
      1'700'000'000'000'010ULL+nonce,10+nonce,{tx},Hash(uint256_t(10+nonce)),Hash{});
    size_t index=0;
    for(auto* state:{&original.state(),&restored.state()}) {
      std::vector<bool> success;std::vector<uint64_t> used;std::vector<CometValidatorUpdate> updates;
      state->processBlock(block,success,used,updates);
      REQUIRE(success.size()==1);REQUIRE(used.size()==1);CHECK(bool(success.front())==(nonce==0));
      REQUIRE(used.front()>0);totalUsed[index++]+=used.front();
      CHECK(state->getNativeNonce(signer)==nonce+1);
      CHECK(state->getNativeBalance(signer)==initialBalance-uint256_t(totalUsed[index-1])*2'500'000'000ULL);
    }
    CHECK(totalUsed[0]==totalUsed[1]);
    CHECK(original.state().getCppContracts()==restored.state().getCppContracts());
  }
  const auto deployed=generateContractAddress(uint64_t(0),signer);
  const auto membership=original.state().getCppContracts();
  CHECK(std::count(membership.begin(),membership.end(),std::make_pair(std::string("SimpleContract"),deployed))==1);
  for(const auto& at:{oldSimple,deployed}) {
    Gas gas(1'000'000);const auto input=UintConv::uint32ToBytes(Utils::makeFunctor("getName()").value);
    EncodedStaticCallMessage msg(signer,at,gas,input);
    CHECK(std::get<0>(ABI::Decoder::decodeData<std::string>(original.state().ethCall(msg)))=="old-producer");
  }
  const auto a=root+"/uninterrupted",b=reloadRoot+"/reloaded";
  original.state().saveSnapshot(a);restored.state().saveSnapshot(b);
  const auto left=DB(a).getBatch(Bytes{}),right=DB(b).getBatch(Bytes{});
  REQUIRE(left.size()==right.size());
  CHECK(std::equal(left.begin(),left.end(),right.begin(),right.end(),[](const auto& x,const auto& y){return x.key==y.key&&x.value==y.value;}));
}
