#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <limits>
#include <memory>

namespace TFixedFee {
// Literal consensus price from genesis. Do not obtain
// expected fees from the profile being tested or from RPC advertisements.
const uint256_t P = 2'500'000'000ULL;
const Address recipient = bytes::hex("0xa700000000000000000000000000000000000001");
struct Chain : Blockchain {
  using Blockchain::Blockchain;
  void cache(const std::shared_ptr<const FinalizedBlock>& block) {
    fbCache_.insert(block);
    blockHeightToHashCache_.put(block->getNHeight(), block->getHash());
    for (size_t i=0;i<block->getTxs().size();++i)
      txCache_.put(block->getTxs()[i]->hash(), TxCacheValueType{block->getNHeight(),i});
  }
};
struct Fixture {
  const std::string root = SDKTestSuite::createTestDumpPath("fixedFee");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const PrivKey key = Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address signer = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator = Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  Chain chain{options,root};
  uint64_t height = 10;
  Fixture() {
    chain.state().initChain(9,1'700'000'000ULL,{{validator,10}});
    chain.state().setBalance(signer,uint256_t("1000000000000000000000"));
  }
  TxBlock tx(std::optional<Address> to, const uint256_t& cap=P,
             const uint256_t& value=0, const Bytes& data={}, uint64_t limit=100'000,
             uint64_t nonce=0, const uint256_t& priority=0) const {
    TxBlock signedTx(to,signer,data,options.getChainID(),nonce,value,priority,cap,limit,key,{});
    return TxBlock(signedTx.rlpSerialize(),options.getChainID());
  }
  std::shared_ptr<FinalizedBlock> block(const TxBlock& transaction) {
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(transaction)};
    const uint64_t number=height++;
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash{},Hash{},1'700'000'000'000'000ULL+number,number,std::move(txs),Hash(uint256_t(number)),Hash{});
  }
  struct Result { bool success; uint64_t used; };
  static Result execute(Chain& node,const std::shared_ptr<FinalizedBlock>& body) {
    std::vector<bool> success;
    std::vector<uint64_t> used;
    std::vector<CometValidatorUpdate> updates;
    node.state().processBlock(*body,success,used,updates);
    REQUIRE(success.size()==1); REQUIRE(used.size()==1);
    node.cache(body);
    return {bool(success.front()),used.front()};
  }
  Result apply(const TxBlock& transaction) { return execute(chain,block(transaction)); }
  Address deploy(const Bytes& runtime) {
    REQUIRE(runtime.size()<256);
    Bytes init{0x60,uint8_t(runtime.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(runtime.size()),0x5f,0xf3};
    init.insert(init.end(),runtime.begin(),runtime.end());
    REQUIRE(apply(tx(std::nullopt,P,0,init,1'000'000)).success);
    return generateContractAddress(uint64_t(0),signer);
  }
  uint256_t slot(const Address& address,uint64_t index) {
    const std::string path=root+"/slot-snapshot";
    chain.state().saveSnapshot(path);
    const DB image(path);
    const Bytes key=Utils::makeBytes(bytes::join(address,Hash(uint256_t(index))));
    const auto data=image.get(key,DBPrefix::vmStorage);
    return data.empty()?uint256_t(0):uint256_t(Hash(data));
  }
};
json request(const Hash& hash) { return json{{"params",json::array({hash.hex(true).get()})}}; }
bool equalSnapshots(const std::string& left,const std::string& right) {
  const auto a=DB(left).getBatch(Bytes{}),b=DB(right).getBatch(Bytes{});
  return a.size()==b.size() && std::equal(a.begin(),a.end(),b.begin(),b.end(),[](const auto& x,const auto& y) {
    return x.key==y.key && x.value==y.value;
  });
}
}

TEST_CASE("Fixed-price admission rejects low caps and uses price rather than cap for affordability",
          "[regression][fixed-price-fee]") {
  using namespace TFixedFee;
  for (const uint256_t cap:std::vector<uint256_t>{0,P-1,P,P*2,std::numeric_limits<uint256_t>::max()}) {
    DYNAMIC_SECTION("cap="<<cap) {
      Fixture env;
      const uint256_t balance=P*100'000+7;
      env.chain.state().setBalance(env.signer,balance);
      const auto transaction=env.tx(recipient,cap,7);
      MempoolModel pool;
      bool admitted=false;
      CHECK_NOTHROW(admitted=env.chain.state().validateTransaction(transaction,false,&pool));
      CHECK(admitted==(cap>=P));
      ProposalModel proposal;
      bool proposed=false;
      CHECK_NOTHROW(proposed=env.chain.state().validateProposalTransaction(transaction,proposal));
      CHECK(proposed==(cap>=P));
      if (cap<P) { CHECK(pool.empty()); CHECK(proposal.senders.empty()); }
      else if (proposed) CHECK(proposal.senders.at(env.signer).reservedCost==balance);
      CHECK(env.chain.state().getNativeBalance(env.signer)==balance);
      CHECK(env.chain.state().getNativeNonce(env.signer)==0);
      int64_t wanted=-1; bool checked=false;
      env.chain.checkTx(transaction.rlpSerialize(),false,wanted,checked);
      CHECK(checked==(cap>=P));
    }
  }
  SECTION("unaffordable value addition rejects without throwing or altering models") {
    Fixture env;
    env.chain.state().setBalance(env.signer,std::numeric_limits<uint256_t>::max());
    const auto bad=env.tx(recipient,P,std::numeric_limits<uint256_t>::max());
    MempoolModel pool; ProposalModel proposal;
    bool accepted=true;
    CHECK_NOTHROW(accepted=env.chain.state().validateTransaction(bad,false,&pool));
    CHECK_FALSE(accepted);
    CHECK_NOTHROW(accepted=env.chain.state().validateProposalTransaction(bad,proposal));
    CHECK_FALSE(accepted); CHECK(pool.empty()); CHECK(proposal.senders.empty());
  }
}

TEST_CASE("Fixed-price nonce sequences reserve the sum of fixed-price maximum costs",
          "[regression][fixed-price-fee]") {
  using namespace TFixedFee;
  Fixture env;
  const uint256_t cost=P*100'000+7;
  env.chain.state().setBalance(env.signer,cost*2);
  MempoolModel pool; ProposalModel proposal;
  for (uint64_t nonce=0;nonce<3;++nonce) {
    const auto transaction=env.tx(recipient,P*4,7,{},100'000,nonce,P);
    CHECK(env.chain.state().validateTransaction(transaction,false,&pool)==(nonce<2));
    CHECK(env.chain.state().validateProposalTransaction(transaction,proposal)==(nonce<2));
  }
  REQUIRE(proposal.senders.contains(env.signer));
  CHECK(proposal.senders.at(env.signer).nextNonce==2);
  CHECK(proposal.senders.at(env.signer).reservedCost==cost*2);
  CHECK(env.chain.state().getNativeNonce(env.signer)==0);
}

TEST_CASE("Fixed-price finalization rejects fee-invalid bodies before changing state",
          "[regression][fixed-price-fee]") {
  using namespace TFixedFee;
  Fixture env;
  const std::string before=env.root+"/before",after=env.root+"/after";
  env.chain.state().saveSnapshot(before);
  const auto invalid=env.tx(recipient,P-1,7);
  CHECK_THROWS(Fixture::execute(env.chain,env.block(invalid)));
  env.chain.state().saveSnapshot(after);
  CHECK(equalSnapshots(before,after));
  CHECK_FALSE(env.chain.storage().getTxAdditionalData(invalid.hash()).has_value());
}

TEST_CASE("Fixed-price transfers burn gross fees once and report cap separately from payment",
          "[regression][fixed-price-fee]") {
  using namespace TFixedFee;
  for (const uint256_t cap:std::vector<uint256_t>{P,P*3,std::numeric_limits<uint256_t>::max()}) {
    DYNAMIC_SECTION("cap="<<cap) {
      Fixture env;
      const uint256_t before=P*100'000+7;
      env.chain.state().setBalance(env.signer,before);
      const auto proposer=Secp256k1::toAddress(Secp256k1::toUPub(PrivKey(bytes::hex(
        "0x0000000000000000000000000000000000000000000000000000000000000002"))));
      const auto proposerBalance=env.chain.state().getNativeBalance(proposer);
      const auto transaction=env.tx(recipient,cap,7);
      Fixture::Result result{};
      REQUIRE_NOTHROW(result=env.apply(transaction));
      CHECK(result.success); CHECK(result.used==21'000);
      CHECK(env.chain.state().getNativeNonce(env.signer)==1);
      CHECK(env.chain.state().getNativeBalance(env.signer)==before-7-P*21'000);
      CHECK(env.chain.state().getNativeBalance(recipient)==7);
      CHECK(env.chain.state().getNativeBalance(proposer)==proposerBalance);
      const auto receipt=env.chain.eth_getTransactionReceipt(request(transaction.hash()));
      CHECK(receipt["effectiveGasPrice"]=="0x9502f900");
      CHECK(receipt["gasUsed"]=="0x5208");
      const auto reported=env.chain.eth_getTransactionByHash(request(transaction.hash()));
      CHECK(reported["gasPrice"]=="0x9502f900");
      CHECK(reported["maxFeePerGas"]==Hex::fromBytes(Utils::uintToBytes(cap),true).forRPC());
      CHECK(env.chain.eth_gasPrice(json{{"params",json::array()}})=="0x9502f900");
      CHECK(env.chain.eth_maxPriorityFeePerGas(json{{"params",json::array()}})=="0x0");
    }
  }
}

TEST_CASE("Fixed-price body sees unreserved balance and canonical GASPRICE BASEFEE",
          "[regression][fixed-price-fee]") {
  using namespace TFixedFee;
  for (const unsigned ending:{0u,1u,2u}) {
    DYNAMIC_SECTION("success revert invalid="<<ending) {
      Fixture env;
      // ORIGIN BALANCE -> slot0; GASPRICE -> slot1; BASEFEE -> slot2.
      Bytes runtime{0x32,0x31,0x5f,0x55,0x3a,0x60,0x01,0x55,0x48,0x60,0x02,0x55};
      if (ending==1) runtime.insert(runtime.end(),{0x5f,0x5f,0xfd});
      else runtime.push_back(ending==2?0xfe:0x00);
      const Address contract=env.deploy(runtime);
      const uint256_t before=P*100'000+7;
      env.chain.state().setBalance(env.signer,before);
      const auto transaction=env.tx(contract,P*2,0,{},100'000,1,P);
      Fixture::Result result{};
      REQUIRE_NOTHROW(result=env.apply(transaction));
      CHECK(result.success==(ending==0));
      if (ending==2) CHECK(result.used==100'000);
      CHECK(env.chain.state().getNativeBalance(env.signer)==before-P*result.used);
      CHECK(env.chain.state().getNativeNonce(env.signer)==2);
      CHECK(env.slot(contract,0)==(ending==0?uint256_t(7):uint256_t(0)));
      CHECK(env.slot(contract,1)==(ending==0?P:uint256_t(0)));
      CHECK(env.slot(contract,2)==(ending==0?P:uint256_t(0)));
      CHECK(env.chain.eth_getTransactionReceipt(request(transaction.hash()))["effectiveGasPrice"]=="0x9502f900");
    }
  }
}

TEST_CASE("Fixed-price simulation reports price and snapshot replay preserves full logical state",
          "[regression][fixed-price-fee]") {
  using namespace TFixedFee;
  Fixture env;
  // Return GASPRICE and BASEFEE. No caller-supplied price override.
  const Address query=env.deploy(Bytes{0x3a,0x5f,0x52,0x48,0x60,0x20,0x52,0x60,0x40,0x5f,0xf3});
  const std::string before=env.root+"/before",afterSimulation=env.root+"/after-simulation";
  env.chain.state().saveSnapshot(before);
  Gas gas(100'000); const Bytes input;
  EncodedStaticCallMessage message(env.signer,query,gas,input);
  const auto output=env.chain.state().ethCall(message);
  REQUIRE(output.size()==64);
  CHECK(Bytes(output.begin(),output.begin()+32)==Hex::toBytes(
    "000000000000000000000000000000000000000000000000000000009502f900"));
  CHECK(Bytes(output.begin()+32,output.end())==Hex::toBytes(
    "000000000000000000000000000000000000000000000000000000009502f900"));
  Gas estimate(100'000);
  CHECK(env.chain.state().estimateGas(EncodedCallMessage(env.signer,query,estimate,uint256_t(0),input))>0);
  env.chain.state().saveSnapshot(afterSimulation);
  CHECK(equalSnapshots(before,afterSimulation));
  const auto transaction=env.tx(recipient,P*7,7,{},100'000,1);
  const auto body=env.block(transaction);
  const auto direct=Fixture::execute(env.chain,body);
  const std::string otherRoot=SDKTestSuite::createTestDumpPath("fixedFeeReplay");
  Chain replay(SDKTestSuite::getOptionsForTest(otherRoot),otherRoot);
  replay.state().loadSnapshot(before,false);
  const auto repeated=Fixture::execute(replay,body);
  CHECK(repeated.success==direct.success); CHECK(repeated.used==direct.used);
  CHECK(replay.eth_getTransactionReceipt(request(transaction.hash()))==
        env.chain.eth_getTransactionReceipt(request(transaction.hash())));
  const std::string left=env.root+"/after",right=otherRoot+"/after";
  env.chain.state().saveSnapshot(left); replay.state().saveSnapshot(right);
  CHECK(equalSnapshots(left,right));
}
