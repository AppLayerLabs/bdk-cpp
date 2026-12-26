#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/abi.h"
#include "contract/common.h"
#include "contract/event.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"
#include <cryptopp/keccak.h>
#include <algorithm>
#include <array>
#include <memory>
#include <optional>

namespace TSignedState {
Bytes word(uint64_t value) {
  Bytes out(32,0);
  for (unsigned i=0;i<8;++i) out[31-i]=uint8_t(value>>(8*i));
  return out;
}
void append(Bytes& into,const Bytes& from) { into.insert(into.end(),from.begin(),from.end()); }
bool equalRows(const std::string& a,const std::string& b) {
  const auto left=DB(a).getBatch(Bytes{}),right=DB(b).getBatch(Bytes{});
  return left.size()==right.size() && std::equal(left.begin(),left.end(),right.begin(),
    [](const auto& x,const auto& y){return x.key==y.key && x.value==y.value;});
}
bool sameContracts(State& a,State& b) {
  auto left=a.getCppContracts(),right=b.getCppContracts();
  std::sort(left.begin(),left.end());std::sort(right.begin(),right.end());
  return left==right;
}
struct Fixture {
  const std::string root=SDKTestSuite::createTestDumpPath("signedState");
  const Options options=SDKTestSuite::getOptionsForTest(root);
  const PrivKey key=Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address sender=Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator=Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  Blockchain chain{options,root};
  uint64_t height=10;
  Fixture() {
    chain.state().initChain(9,1'700'000'000ULL,{{validator,10}});
    chain.state().setBalance(sender,uint256_t("1000000000000000000000"));
  }
  std::shared_ptr<FinalizedBlock> body(std::optional<Address> target,const Bytes& input) {
    const uint64_t nonce=chain.state().getNativeNonce(sender),number=height++;
    const TxBlock tx(target,sender,input,options.getChainID(),nonce,0,0,2'500'000'000ULL,1'000'000,key,{});
    std::vector<std::shared_ptr<TxBlock>> txs{
      std::make_shared<TxBlock>(tx.rlpSerialize(),options.getChainID())};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash{},Hash{},1'700'000'000'000'000ULL+number,number,std::move(txs),Hash(uint256_t(number)),Hash{});
  }
  struct Outcome { bool success; uint64_t used; };
  static Outcome execute(Blockchain& node,const FinalizedBlock& block) {
    std::vector<bool> ok;std::vector<uint64_t> used;std::vector<CometValidatorUpdate> updates;
    node.state().processBlock(block,ok,used,updates);
    REQUIRE(ok.size()==1);REQUIRE(used.size()==1);
    const auto data=node.storage().getTxAdditionalData(block.getTxs().front()->hash());
    REQUIRE(data.has_value());CHECK(data->succeeded==ok.front());CHECK(data->gasUsed==used.front());
    return {bool(ok.front()),used.front()};
  }
  Address native(bool optimized) {
    const uint64_t nonce=chain.state().getNativeNonce(sender);
    Bytes input=Hex::toBytes(optimized?"e18ad754":"83f9f76f");
    append(input,word(2));append(input,word(2));
    const auto block=body(ProtocolContractAddresses.at("ContractManager"),input);
    REQUIRE(execute(chain,*block).success);
    const Address address=generateContractAddress(nonce,sender);
    const auto contracts=chain.state().getCppContracts();
    CHECK(std::find(contracts.begin(),contracts.end(),std::make_pair(
      std::string(optimized?"SnailTracerOptimized":"SnailTracer"),address))!=contracts.end());
    return address;
  }
  Address bridge(const Address& target) {
    // Increment slot3 before CALL, then retain the literal three-word output.
    // An ignored native CALL failure must poison and undo that earlier write.
    Bytes runtime{0x60,3,0x54,0x60,1,0x01,0x60,3,0x55,0x36,0x5f,0x5f,0x37,
      0x60,0x60,0x5f,0x36,0x5f,0x5f,0x73};
    runtime.insert(runtime.end(),target.begin(),target.end());
    const Bytes tail{0x5a,0xf1,0x50,0x5f,0x51,0x5f,0x55,
      0x60,0x20,0x51,0x60,1,0x55,0x60,0x40,0x51,0x60,2,0x55,0x60,0x60,0x5f,0xf3};
    append(runtime,tail);REQUIRE(runtime.size()<256);
    Bytes init{0x60,uint8_t(runtime.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(runtime.size()),0x5f,0xf3};
    append(init,runtime);
    const uint64_t nonce=chain.state().getNativeNonce(sender);
    const auto block=body(std::nullopt,init);REQUIRE(execute(chain,*block).success);
    return generateContractAddress(nonce,sender);
  }
};
Bytes subInput(bool optimized,bool overflow) {
  using V256=std::tuple<int256_t,int256_t,int256_t>;
  using V136=std::tuple<int136_t,int136_t,int136_t>;
  const auto selector=optimized?ABI::FunctorEncoder::encode<V136,V136>("sub"):
                                ABI::FunctorEncoder::encode<V256,V256>("sub");
  const auto bytes=UintConv::uint32ToBytes(selector.value);
  Bytes input(bytes.begin(),bytes.end());
  for (uint64_t v:{1,2,3,2,4,6}) append(input,word(v));
  if (overflow) {
    const size_t width=optimized?17:32;
    Bytes maximum(32,0),minimum(32,0xff);
    std::fill(maximum.end()-width,maximum.end(),0xff);maximum[32-width]=0x7f;
    std::fill(minimum.end()-width,minimum.end(),0);minimum[32-width]=0x80;
    std::copy(maximum.begin(),maximum.end(),input.begin()+4);
    std::copy(minimum.begin(),minimum.end(),input.begin()+100);
  }
  return input;
}
Bytes slot(const std::string& snapshot,const Address& address,uint64_t index) {
  return DB(snapshot).get(Utils::makeBytes(bytes::join(address,Hash(uint256_t(index)))),DBPrefix::vmStorage);
}
}

TEST_CASE("Signed registered State callers preserve bytes fees identities and full snapshot replay",
          "[regression][signed-callers-snapshots]") {
  using namespace TSignedState;
  for (const bool optimized:{false,true}) {
    DYNAMIC_SECTION("optimized="<<optimized) {
      Fixture env;
      const Address native=env.native(optimized),bridge=env.bridge(native);
      const std::string before=env.root+"/before";env.chain.state().saveSnapshot(before);
      const auto replayRoot=SDKTestSuite::createTestDumpPath("signedReplay");
      Blockchain replay(SDKTestSuite::getOptionsForTest(replayRoot),replayRoot);
      replay.state().loadSnapshot(before,false);
      CHECK(sameContracts(replay.state(),env.chain.state()));
      const auto randSelector=UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<>("rand").value);
      const Bytes randomInput(randSelector.begin(),randSelector.end());
      // Mutate native seed, direct and bridged signed paths, two poisoned
      // failures, then mutate native seed again on both uninterrupted/replay.
      uint64_t expectedBridgeCount=0;
      for (unsigned step=0;step<6;++step) {
        CAPTURE(step);
        const bool overflow=step==3 || step==4,throughBridge=step==2 || step==3;
        const Bytes input=(step==0 || step==5)?randomInput:subInput(optimized,overflow);
        const auto block=env.body(throughBridge?bridge:native,input);
        const auto balance=env.chain.state().getNativeBalance(env.sender);
        const auto nonce=env.chain.state().getNativeNonce(env.sender);
        const auto result=Fixture::execute(env.chain,*block),again=Fixture::execute(replay,*block);
        CHECK(result.success==!overflow);CHECK(again.success==result.success);CHECK(again.used==result.used);
        CHECK(env.chain.state().getNativeNonce(env.sender)==nonce+1);
        CHECK(env.chain.state().getNativeBalance(env.sender)==balance-uint256_t(result.used)*2'500'000'000ULL);
        const auto a=env.root+"/after",b=replayRoot+"/after";
        env.chain.state().saveSnapshot(a);replay.state().saveSnapshot(b);
        CHECK(equalRows(a,b));
        if (step>=2) {
          if (throughBridge && !overflow) ++expectedBridgeCount;
          Bytes negative(32,0xff);
          CHECK(slot(a,bridge,0)==negative);
          negative.back()=0xfe;CHECK(slot(a,bridge,1)==negative);
          negative.back()=0xfd;CHECK(slot(a,bridge,2)==negative);
          CHECK(slot(a,bridge,3)==word(expectedBridgeCount));
        }
      }
      CHECK(sameContracts(env.chain.state(),replay.state()));
    }
  }
}

TEST_CASE("Signed event consumers receive literal scalar and composite words",
          "[regression][signed-callers-snapshots]") {
  using namespace TSignedState;
  const int24_t scalar=-2;
  using Pair=std::tuple<int136_t,int24_t>;
  const Pair composite{int136_t(-(int256_t(1)<<135)),int24_t(-256)};
  const auto params=std::make_tuple(EventParam<int24_t,true>(scalar),
    EventParam<Pair,true>(composite),EventParam<Pair,false>(composite));
  const Event event("Signed",0,Hash{},0,Hash{},1,Address{},params);
  Bytes minimum(32,0xff);std::fill(minimum.begin()+15,minimum.end(),0);minimum[15]=0x80;
  Bytes minus256(32,0xff);minus256.back()=0;
  Bytes literal=minimum;append(literal,minus256);
  CHECK(event.getData()==literal);
  REQUIRE(event.getTopics().size()==3);
  Bytes minusTwo(32,0xff);minusTwo.back()=0xfe;
  CHECK(event.getTopics()[1].asBytes()==minusTwo);
  std::array<uint8_t,32> digest{};CryptoPP::Keccak_256 keccak;
  keccak.CalculateDigest(digest.data(),literal.data(),literal.size());
  CHECK(event.getTopics()[2].asBytes()==Bytes(digest.begin(),digest.end()));
  const auto decoded=std::get<0>(ABI::Decoder::decodeData<Pair>(event.getData()));
  CHECK(std::get<0>(decoded)==std::get<0>(composite));CHECK(std::get<1>(decoded)==int24_t(-256));
}
