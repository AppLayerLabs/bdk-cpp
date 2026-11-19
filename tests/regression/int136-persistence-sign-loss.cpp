#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/templates/snailtraceroptimized.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "signed-scene-old-producer-fixture.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>

namespace TInt136Persistence {
Bytes word(uint64_t value) {
  Bytes result(32,0);
  for(unsigned i=0;i<8;++i) result[31-i]=uint8_t(value>>(8*i));
  return result;
}
Bytes dimensionWord(int64_t value) {
  if(value==-1) return Bytes(32,0xff); // Independent literal ABI -1.
  REQUIRE(value>=0);
  return word(uint64_t(value));
}
Bytes constructorInput(int64_t w,int64_t h) {
  Bytes input=Hex::toBytes("e18ad754"); // createNewSnailTracerOptimizedContract(int136,int136)
  Utils::appendBytes(input,dimensionWord(w));Utils::appendBytes(input,dimensionWord(h));
  return input;
}
Bytes traceInput() {
  const auto digest=Utils::sha3(StrConv::stringToBytes("TraceImage(int136)"));
  Bytes input(digest.begin(),digest.begin()+4);Utils::appendBytes(input,word(0));return input;
}
Bytes outputBytes(bool negativeDimension) {
  Bytes result=word(32);Utils::appendBytes(result,word(negativeDimension?0:3));
  if(!negativeDimension) Utils::appendBytes(result,Bytes(32,0));
  return result;
}
Bytes verifier(const Address& native,bool negativeDimension) {
  // CALL the enrolled native instance, hash the entire ABI return, and revert
  // on any byte mismatch. Inclusion success observes actual native behavior.
  Bytes code{0x36,0x5f,0x5f,0x37,0x5f,0x5f,0x36,0x5f,0x5f,0x73};
  Utils::appendBytes(code,native);
  Utils::appendBytes(code,Bytes{0x5a,0xf1,0x15,0x61});
  const size_t first=code.size();Utils::appendBytes(code,Bytes{0,0,0x57,0x3d,0x5f,0x5f,0x3e,0x3d,0x5f,0x20,0x7f});
  Utils::appendBytes(code,Utils::sha3(outputBytes(negativeDimension)));
  Utils::appendBytes(code,Bytes{0x14,0x15,0x61});
  const size_t second=code.size();Utils::appendBytes(code,Bytes{0,0,0x57,0x5f,0x5f,0xf3});
  const size_t failure=code.size();Utils::appendBytes(code,Bytes{0x5b,0x5f,0x5f,0xfd});
  for(size_t jump:{first,second}) {code[jump]=uint8_t(failure>>8);code[jump+1]=uint8_t(failure);}
  REQUIRE(code.size()<256);
  Bytes init{0x60,uint8_t(code.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(code.size()),0x5f,0xf3};
  Utils::appendBytes(init,code);return init;
}
struct Fixture {
  const std::string root;
  const Options options;
  const PrivKey key=Hash(Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000004"));
  const Address sender=Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator=Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
  Blockchain chain;
  uint64_t height;
  explicit Fixture(const std::string& name, uint64_t initialHeight = 0)
    :root(SDKTestSuite::createTestDumpPath(name)),options(SDKTestSuite::getOptionsForTest(root)),
     chain(options,root),height(initialHeight) {
    chain.state().initChain(initialHeight,1'700'000'000ULL,{{validator,10}});
    chain.state().setBalance(sender,uint256_t("1000000000000000000000"));
  }
  std::shared_ptr<FinalizedBlock> body(std::optional<Address> to,const Bytes& input) {
    const uint64_t number=++height,nonce=chain.state().getNativeNonce(sender);
    TxBlock tx(to,sender,input,options.getChainID(),nonce,0,0,2'500'000'000ULL,1'000'000,key,{});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(),options.getChainID())};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),Hash{},Hash{},
      1'700'000'000'000'000ULL+number,number,std::move(txs),Hash(uint256_t(number)),Hash{});
  }
  static bool apply(Blockchain& node,const FinalizedBlock& block) {
    std::vector<bool> ok;std::vector<uint64_t> gas;std::vector<CometValidatorUpdate> updates;
    node.state().processBlock(block,ok,gas,updates);
    REQUIRE(ok.size()==1);REQUIRE(gas.size()==1);
    const auto receipt=node.storage().getTxAdditionalData(block.getTxs().front()->hash());
    REQUIRE(receipt.has_value());CHECK(receipt->succeeded==ok.front());return ok.front();
  }
  Address nextAddress() {return generateContractAddress(chain.state().getNativeNonce(sender),sender);}
  bool enrolled(const Address& address) {
    const auto contracts=chain.state().getCppContracts();
    return std::find(contracts.begin(),contracts.end(),std::make_pair(std::string("SnailTracerOptimized"),address))!=contracts.end();
  }
};
Bytes prefix(const Address& address) {return Utils::makeBytes(bytes::join(DBPrefix::contracts,address));}
using Rows=std::vector<DBEntry>;
Rows contractRows(const std::string& snapshot,const Address& address) {
  DB db(snapshot);auto rows=db.getBatch(prefix(address));
  for(auto& row:rows) {Bytes full=prefix(address);Utils::appendBytes(full,row.key);row.key=std::move(full);}
  std::sort(rows.begin(),rows.end(),[](const auto& a,const auto& b){return a.key<b.key;});return rows;
}
bool same(const Rows& a,const Rows& b) {
  return a.size()==b.size() && std::equal(a.begin(),a.end(),b.begin(),
    [](const auto& x,const auto& y){return x.key==y.key && x.value==y.value;});
}
void capture(std::ostream& out,const std::string& name,const Rows& rows) {
  for(const auto& row:rows) out<<name<<' '<<Hex::fromBytes(row.key).get()<<' '<<Hex::fromBytes(row.value).get()<<'\n';
}
}

TEST_CASE("Raw int136 legacy records collide by sign while all positive high bits remain magnitude",
          "[regression][int136-persistence]") {
  const std::array<std::pair<const char*,const char*>,6> cases{{
    {"0","0000000000000000000000000000000000"},
    {"1","0000000000000000000000000000000001"},
    {"2","0000000000000000000000000000000002"},
    {"43556142965880123323311949751266331066368","8000000000000000000000000000000000"},
    {"87112285931760246646623899502532662132735","ffffffffffffffffffffffffffffffffff"},
    {"87112285131760246616623899502532662132135","ffffffd88e9495eec984f626c7e93ffda7"}
  }};
  std::ofstream records("int136-raw-legacy.hex");REQUIRE(records.good());
  for(const auto& [decimal,hex]:cases) {
    CAPTURE(decimal);
    const int136_t positive(decimal),negative=-positive;const Bytes literal=Hex::toBytes(hex);
    REQUIRE(literal.size()==17);
    const auto a=IntConv::int136ToBytes(positive),b=IntConv::int136ToBytes(negative);
    CHECK(Bytes(a.begin(),a.end())==literal);CHECK(Bytes(b.begin(),b.end())==literal);
    CHECK(IntConv::bytesToInt136(literal)==positive);
    records<<positive<<' '<<negative<<' '<<hex<<'\n';
  }
  CHECK(std::numeric_limits<int136_t>::max()==int136_t(cases[4].first));
  CHECK(std::numeric_limits<int136_t>::min()==-int136_t(cases[4].first));
  CHECK_THROWS(int136_t("87112285931760246646623899502532662132736"));
  CHECK_THROWS(IntConv::bytesToInt136(Bytes(16,0)));
  CHECK_THROWS(IntConv::bytesToInt136(Bytes(18,0)));
  records.flush();REQUIRE(records.good());
}

TEST_CASE("Registered optimized tracer negative dimensions lose public behavior on snapshot but replay retains it",
          "[regression][int136-persistence]") {
  using namespace TInt136Persistence;
  std::array<Rows,4> dumps;
  std::ofstream records("int136-factory-snapshots.hex");REQUIRE(records.good());
  const std::array<std::pair<int64_t,int64_t>,4> dimensions{{{1,1},{-1,1},{1,-1},{-1,-1}}};
  for(size_t index=0;index<dimensions.size();++index) {
    CAPTURE(index);
    {
      const auto [w,h]=dimensions[index];const bool negative=w<0 || h<0;
      Fixture env("int136Factory"+std::to_string(index));const Address native=env.nextAddress();
      const Bytes input=constructorInput(w,h);
      records<<"input"<<index<<' '<<Hex::fromBytes(input).get()<<'\n';
      const auto creation=env.body(ProtocolContractAddresses.at("ContractManager"),input);
      REQUIRE(Fixture::apply(env.chain,*creation));REQUIRE(env.enrolled(native));
      CHECK(env.chain.state().getNativeNonce(native)==1);
      const auto snapshot=env.root+"/snapshot";env.chain.state().saveSnapshot(snapshot);
      {
        DB db(snapshot);const auto pfx=prefix(native);
        CHECK(db.get(std::string("width_"),pfx)==Hex::toBytes("0000000000000000000000000000000001"));
        CHECK(db.get(std::string("height_"),pfx)==Hex::toBytes("0000000000000000000000000000000001"));
        CHECK(db.has(native,DBPrefix::nativeAccounts));
        SnailTracerOptimized restored(native,db);
        CHECK(restored.TraceImage(int136_t(0))==Bytes(3,0)); // Fresh first-call instance.
        const auto after=restored.dump();Rows loaded=after.getPuts();
        std::sort(loaded.begin(),loaded.end(),[](const auto& a,const auto& b){return a.key<b.key;});
        dumps[index]=std::move(loaded);
      }
      const auto originalRows=contractRows(snapshot,native);
      REQUIRE(originalRows.size()==11);CHECK(same(originalRows,dumps[index]));
      capture(records,"signs"+std::to_string(index),originalRows);
      Fixture loaded("int136Loaded"+std::to_string(index)),replayed("int136Replayed"+std::to_string(index));
      loaded.chain.state().loadSnapshot(snapshot,false);
      REQUIRE(loaded.enrolled(native));REQUIRE(Fixture::apply(replayed.chain,*creation));
      const Address wrapper=env.nextAddress();const auto deployment=env.body(std::nullopt,verifier(native,negative));
      REQUIRE(Fixture::apply(env.chain,*deployment));REQUIRE(Fixture::apply(loaded.chain,*deployment));
      REQUIRE(Fixture::apply(replayed.chain,*deployment));
      const auto render=env.body(wrapper,traceInput());
      CHECK(Fixture::apply(env.chain,*render)); // Original factory instance, first render.
      CHECK(Fixture::apply(replayed.chain,*render)); // Exact creation history restores signs.
      CHECK(Fixture::apply(loaded.chain,*render)==!negative); // Old dump has become +1,+1.
    }
  }
  // All four dumps came from successful normal-registry construction with
  // identical address, creator, chain and block height in isolated States.
  CHECK(same(dumps[0],dumps[3]));CHECK(same(dumps[1],dumps[2]));
  records.flush();REQUIRE(records.good());
}

TEST_CASE("Optimized tracer factory positive snapshot and degenerate failure controls are distinct",
          "[regression][int136-persistence]") {
  using namespace TInt136Persistence;
  const std::array<std::pair<int64_t,int64_t>,4> dimensions{{{1024,768},{1,0},{0,1},{1,513501}}};
  for(size_t index=0;index<dimensions.size();++index) {
    DYNAMIC_SECTION("control="<<index) {
      const auto [w,h]=dimensions[index];Fixture env("int136Control"+std::to_string(index));
      const Address native=env.nextAddress();const auto creation=env.body(ProtocolContractAddresses.at("ContractManager"),constructorInput(w,h));
      CHECK(Fixture::apply(env.chain,*creation)==(index==0));CHECK(env.enrolled(native)==(index==0));
      const auto snapshot=env.root+"/snapshot";env.chain.state().saveSnapshot(snapshot);
      if(index==0) {
        {
          DB db(snapshot);
          CHECK(db.get(std::string("width_"),prefix(native))==Hex::toBytes("0000000000000000000000000000000400"));
          CHECK(db.get(std::string("height_"),prefix(native))==Hex::toBytes("0000000000000000000000000000000300"));
          SnailTracerOptimized loaded(native,db);CHECK(loaded.dump().getPuts().size()==11);
        }
        Fixture restored("int136PositiveReload");CHECK_NOTHROW(restored.chain.state().loadSnapshot(snapshot,false));
        CHECK(restored.enrolled(native)); // No large render is needed.
      } else CHECK(contractRows(snapshot,native).empty());
    }
  }
}

TEST_CASE("Captured legacy optimized scene retains high-bit-positive dimension magnitude",
          "[regression][int136-persistence]") {
  const Address address(Hex::toBytes("0000000000000000000000000000000000000a01"));
  for(const std::string hex:{"0000000000000000000000000000000001","8000000000000000000000000000000000",
                            "ffffffffffffffffffffffffffffffffff","ffffffd88e9495eec984f626c7e93ffda7"}) {
    DYNAMIC_SECTION("legacy magnitude="<<hex) {
      DBBatch fixture;
      for(const auto& row:TOldScene::rows) {
        if(row.profile!="optimized") continue;
        Bytes key=Hex::toBytes(std::string(row.key)),value=Hex::toBytes(std::string(row.value));
        if(std::string(key.begin(),key.end()).ends_with("width_")) value=Hex::toBytes(hex);
        fixture.push_back(DBEntry{key,value});
      }
      const auto root=SDKTestSuite::createTestDumpPath("int136Legacy");DB db(root+"/db");REQUIRE(db.putBatch(fixture));
      SnailTracerOptimized loaded(address,db);const auto dumped=loaded.dump();
      for(const auto& row:dumped.getPuts()) if(std::string(row.key.begin(),row.key.end()).ends_with("width_"))
        CHECK(row.value==Hex::toBytes(hex));
      CHECK(IntConv::bytesToInt136(Hex::toBytes(hex))>0);
    }
  }
}

TEST_CASE("Optimized tracer requires positive dimensions beginning at height 11",
          "[regression][int136-persistence]") {
  using namespace TInt136Persistence;
  const auto height = GENERATE(uint64_t(10), uint64_t(11));
  const auto dimensions = GENERATE(
    std::make_pair(2, 1), std::make_pair(-1, 1),
    std::make_pair(1, -1), std::make_pair(-1, -1));
  const auto [width, imageHeight] = dimensions;
  DYNAMIC_SECTION("height=" << height << " dimensions=" << width << 'x' << imageHeight) {
    Fixture env("int136DimensionActivation", height - 1);
    const Address native = env.nextAddress();
    const auto creation = env.body(ProtocolContractAddresses.at("ContractManager"),
                                   constructorInput(width, imageHeight));
    const bool positive = width > 0 && imageHeight > 0;
    const bool accepted = positive || height == 10;
    CHECK(Fixture::apply(env.chain, *creation) == accepted);
    CHECK(env.enrolled(native) == accepted);
    CHECK(env.chain.state().getNativeNonce(native) == (accepted ? 1 : 0));

    const auto snapshot = env.root + "/snapshot";
    env.chain.state().saveSnapshot(snapshot);
    const auto rows = contractRows(snapshot, native);
    if (!accepted) {
      CHECK(rows.empty());
    } else if (positive) {
      REQUIRE(rows.size() == 11);
      {
        DB db(snapshot);
        CHECK(db.get(std::string("width_"), prefix(native)) == Hex::toBytes("0000000000000000000000000000000002"));
        CHECK(db.get(std::string("height_"), prefix(native)) == Hex::toBytes("0000000000000000000000000000000001"));
        SnailTracerOptimized restored(native, db);
        CHECK(restored.TraceImage(int136_t(0)) == Bytes(6, 0));
      }
      Fixture loaded("int136DimensionActivationReload");
      loaded.chain.state().loadSnapshot(snapshot, false);
      REQUIRE(loaded.enrolled(native));
      const auto reloaded = loaded.root + "/snapshot";
      loaded.chain.state().saveSnapshot(reloaded);
      CHECK(same(rows, contractRows(reloaded, native)));
    }
  }
}

TEST_CASE("Optimized tracer zero dimensions remain rejected across height 11",
          "[regression][int136-persistence]") {
  using namespace TInt136Persistence;
  const auto height = GENERATE(uint64_t(10), uint64_t(11));
  const auto dimensions = GENERATE(
    std::make_pair(0, 1), std::make_pair(1, 0), std::make_pair(0, 0));
  const auto [width, imageHeight] = dimensions;
  DYNAMIC_SECTION("height=" << height << " dimensions=" << width << 'x' << imageHeight) {
    Fixture env("int136ZeroDimension", height - 1);
    const Address native = env.nextAddress();
    const auto creation = env.body(ProtocolContractAddresses.at("ContractManager"),
                                   constructorInput(width, imageHeight));
    CHECK_FALSE(Fixture::apply(env.chain, *creation));
    CHECK_FALSE(env.enrolled(native));
    CHECK(env.chain.state().getNativeNonce(native) == 0);
    const auto snapshot = env.root + "/snapshot";
    env.chain.state().saveSnapshot(snapshot);
    CHECK(contractRows(snapshot, native).empty());
  }
}
