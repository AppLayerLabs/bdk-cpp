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
#include <memory>
#include <optional>
#include <vector>

namespace TBlockGas {
// Current integrated budget, not a new activation or numerical policy choice.
constexpr uint64_t budget=30'000'000;
const Address recipient=bytes::hex("0xa800000000000000000000000000000000000001");
struct Chain : Blockchain {
  using Blockchain::Blockchain;
  json render(const FinalizedBlock& block) { return getBlockJson(&block,false); }
};
// From height 11 gasUsed is the declared limit and the
// really used gas is a separate field.
template<class Row>
uint64_t executedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}
struct Fixture {
  const std::string root=SDKTestSuite::createTestDumpPath("blockGasCoherence");
  const Options options=SDKTestSuite::getOptionsForTest(root);
  const PrivKey key=Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address signer=Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator=Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  Chain chain{options,root};
  uint64_t height=10;
  Fixture() {
    chain.state().initChain(9,1'700'000'000ULL,{{validator,10}});
    chain.state().setBalance(signer,uint256_t("1000000000000000000000"));
  }
  TxBlock tx(std::optional<Address> to,uint64_t nonce,const Bytes& input={},uint64_t limit=100'000) const {
    const TxBlock transaction(to,signer,input,options.getChainID(),nonce,0,0,2'500'000'000ULL,limit,key,{});
    return TxBlock(transaction.rlpSerialize(),options.getChainID());
  }
  std::shared_ptr<FinalizedBlock> body(const std::vector<TxBlock>& txs) {
    std::vector<std::shared_ptr<TxBlock>> transactions;
    for (const auto& transaction:txs) transactions.push_back(std::make_shared<TxBlock>(transaction));
    const uint64_t number=height++;
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash{},Hash{},1'700'000'000'000'000ULL+number,number,std::move(transactions),Hash(uint256_t(number)),Hash{});
  }
  static std::vector<uint64_t> execute(Chain& node,const FinalizedBlock& block) {
    std::vector<bool> success;std::vector<uint64_t> used;std::vector<CometValidatorUpdate> updates;
    node.state().processBlock(block,success,used,updates);
    REQUIRE(used.size()==block.getTxs().size());
    return used;
  }
  Address deploy(const Bytes& runtime) {
    REQUIRE(runtime.size()<256);
    Bytes init{0x60,uint8_t(runtime.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(runtime.size()),0x5f,0xf3};
    init.insert(init.end(),runtime.begin(),runtime.end());
    const uint64_t nonce=chain.state().getNativeNonce(signer);
    const auto block=body({tx(std::nullopt,nonce,init,1'000'000)});
    execute(chain,*block);
    const auto receipt=chain.storage().getTxAdditionalData(block->getTxs().front()->hash());
    REQUIRE(receipt.has_value());REQUIRE(receipt->succeeded);
    return generateContractAddress(nonce,signer);
  }
};
uint64_t quantity(const json& value) { return std::stoull(value.get<std::string>(),nullptr,16); }
}

TEST_CASE("Block gas reporting rejects missing transaction accounting instead of publishing a partial sum",
          "[regression][block-gas-coherence]") {
  using namespace TBlockGas;
  Fixture env;
  const auto first=env.tx(recipient,0),second=env.tx(recipient,1);
  const auto block=env.body({first,second});
  env.chain.storage().putTxAdditionalData(TxAdditionalData{.hash=first.hash(),.gasUsed=21'000,.succeeded=true});
  CHECK_THROWS(env.chain.render(*block));
  env.chain.storage().putTxAdditionalData(TxAdditionalData{.hash=second.hash(),.gasUsed=27'001,.succeeded=false});
  const auto result=env.chain.render(*block);
  CHECK(quantity(result["gasLimit"])==budget);
  CHECK(quantity(result["gasUsed"])==48'001);
  CHECK(quantity(env.chain.render(*env.body({}))["gasUsed"])==0);
}

TEST_CASE("Block gas reporting rejects impossible individual and aggregate accounting without clamping",
          "[regression][block-gas-coherence]") {
  using namespace TBlockGas;
  for (const bool individual:{false,true}) {
    DYNAMIC_SECTION("individual record invalid="<<individual) {
      Fixture env;
      // Blocks up to the last legacy height had no gas limit, so use the next one.
      (void)env.body({});
      REQUIRE(env.height>static_cast<uint64_t>(ContractActivation::lastLegacyHeight));
      const auto first=env.tx(recipient,0,{},individual?100'000:20'000'000),
                 second=env.tx(recipient,1,{},individual?100'000:20'000'000);
      const auto block=env.body({first,second});
      env.chain.storage().putTxAdditionalData(TxAdditionalData{.hash=first.hash(),.gasUsed=uint64_t(individual?100'001:20'000'000)});
      env.chain.storage().putTxAdditionalData(TxAdditionalData{.hash=second.hash(),.gasUsed=uint64_t(individual?21'000:20'000'000)});
      CHECK_THROWS(env.chain.render(*block));
    }
  }
}

TEST_CASE("GASLIMIT block RPC and replay agree on the current budget and actual mixed outcomes",
          "[regression][block-gas-coherence]") {
  using namespace TBlockGas;
  Fixture env;
  // Empty calldata stores GASLIMIT in slot0. Nonempty calldata checks the
  // literal budget and returns it; estimateGas must fail if context disagrees.
  const Address query=env.deploy(Hex::toBytes(
    "36600857455f55005b45806301c9c380146017575f5ffd5b5f5260205ff3"));
  const Address reverter=env.deploy(Bytes{0x5f,0x5f,0xfd});
  for (unsigned round=0;round<3;++round) {
      CAPTURE(round);
      const std::string before=env.root+"/before";
      env.chain.state().saveSnapshot(before);
      const uint64_t nonce=env.chain.state().getNativeNonce(env.signer);
      const auto block=env.body({env.tx(recipient,nonce),env.tx(query,nonce+1),env.tx(reverter,nonce+2)});
      const auto used=Fixture::execute(env.chain,*block);
      REQUIRE(used.size()==3);
      // Every round runs above height 10: each sender pays its declared 100,000.
      REQUIRE(block->getNHeight()>10);
      CHECK(used==std::vector<uint64_t>{100'000,100'000,100'000});
      std::vector<uint64_t> executed;
      for (const auto& transaction:block->getTxs()) {
        const auto row=env.chain.storage().getTxAdditionalData(transaction->hash());
        REQUIRE(row.has_value());executed.push_back(executedGas(*row));
      }
      CHECK(executed[0]==21'000);
      // Empty selector branch: CALLDATASIZE2+PUSH3+JUMPI10+GASLIMIT2+
      // PUSH0(2)+SSTORE(20000 for add,100 for unchanged).
      // EIP-2929: SSTORE to a slot not yet accessed adds the 2,100 cold charge above height 10.
      CHECK(executed[1]==(round==0?41'019:21'119)+2'100);CHECK(executed[2]==21'004);
      const auto report=env.chain.render(*block);
      CHECK(quantity(report["gasLimit"])==budget);
      CHECK(quantity(report["gasUsed"])==300'000);
      const auto failed=env.chain.storage().getTxAdditionalData(block->getTxs()[2]->hash());
      REQUIRE(failed.has_value());CHECK_FALSE(failed->succeeded);
      const std::string committed=env.root+"/committed";
      env.chain.state().saveSnapshot(committed);
      {
        const DB image(committed);
        const Bytes key=Utils::makeBytes(bytes::join(query,Hash{}));
        CHECK(image.get(key,DBPrefix::vmStorage)==Hex::toBytes(
          "0000000000000000000000000000000000000000000000000000000001c9c380"));
      }
      const Bytes input{1};Gas callGas(100'000);
      EncodedStaticCallMessage message(env.signer,query,callGas,input);
      CHECK(env.chain.state().ethCall(message)==Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000001c9c380"));
      Gas estimateGas(100'000);
      CHECK(env.chain.state().estimateGas(EncodedCallMessage(env.signer,query,estimateGas,uint256_t(0),input))>0);
      const auto replayRoot=SDKTestSuite::createTestDumpPath("blockGasReplay");
      Chain replay(SDKTestSuite::getOptionsForTest(replayRoot),replayRoot);
      replay.state().loadSnapshot(before,false);
      CHECK(Fixture::execute(replay,*block)==used);
      CHECK(replay.render(*block)["gasUsed"]==report["gasUsed"]);
      CHECK(replay.render(*block)["gasLimit"]==report["gasLimit"]);
      const auto replayImage=replayRoot+"/after";
      replay.state().saveSnapshot(replayImage);
      const auto a=DB(committed).getBatch(Bytes{}),b=DB(replayImage).getBatch(Bytes{});
      REQUIRE(a.size()==b.size());
      CHECK(std::equal(a.begin(),a.end(),b.begin(),b.end(),[](const auto& x,const auto& y) {
        return x.key==y.key && x.value==y.value;
      }));
  }
}

TEST_CASE("Signed included VM environment persists and replays at heights ten and eleven",
          "[regression][vm-signed-env]") {
  using namespace TBlockGas;
  Fixture env;
  Bytes runtime;
  const auto store = [&](uint8_t opcode, uint8_t slot) {
    runtime.push_back(opcode);
    runtime.push_back(0x60); runtime.push_back(slot); runtime.push_back(0x55);
  };
  store(0x46, 0);  // CHAINID
  store(0x43, 1);  // NUMBER
  store(0x42, 2);  // TIMESTAMP
  store(0x45, 3);  // GASLIMIT
  store(0x32, 4);  // ORIGIN
  store(0x41, 5);  // COINBASE
  store(0x3a, 6);  // GASPRICE
  store(0x48, 7);  // BASEFEE
  store(0x44, 8);  // PREVRANDAO
  store(0x4a, 9);  // BLOBBASEFEE (no blob transactions are supported)
  runtime.push_back(0x5f); store(0x49, 10); // BLOBHASH(0)
  runtime.push_back(0x60); runtime.push_back(1); runtime.push_back(0x43);
  runtime.push_back(0x03); store(0x40, 11); // BLOCKHASH(NUMBER - 1)
  runtime.push_back(0x00); // STOP
  REQUIRE(runtime.size() < 256);

  Bytes init{0x60, uint8_t(runtime.size()), 0x60, 0x0a, 0x5f, 0x39,
             0x60, uint8_t(runtime.size()), 0x5f, 0xf3};
  init.insert(init.end(), runtime.begin(), runtime.end());
  const Address target = generateContractAddress(uint64_t(0), env.signer);
  const auto creation = env.tx(std::nullopt, 0, init, 1'000'000);
  const auto atTenCall = env.tx(target, 1, {}, 1'000'000);
  const auto blockTen = env.body({creation, atTenCall});
  const auto tenGas = Fixture::execute(env.chain, *blockTen);
  REQUIRE(tenGas.size() == 2);
  for (const auto& tx : blockTen->getTxs()) {
    const auto receipt = env.chain.storage().getTxAdditionalData(tx->hash());
    REQUIRE(receipt.has_value());
    REQUIRE(receipt->succeeded);
  }

  const auto word = [](uint64_t value) {
    return Utils::makeBytes(UintConv::uint256ToBytes(uint256_t(value)));
  };
  const auto addressWord = [](const Address& address) {
    Bytes result(12, 0);
    Utils::appendBytes(result, address.asBytes());
    return result;
  };
  const auto slot = [&](const std::string& imagePath, uint64_t index) {
    const DB image(imagePath, DB::OpenMode::ReadOnly);
    const Bytes key = Utils::makeBytes(bytes::join(target, Hash(uint256_t(index))));
    Bytes value = image.get(key, DBPrefix::vmStorage);
    if (value.empty()) value.resize(32, 0);
    return value;
  };
  const auto checkEnvironment = [&](const std::string& imagePath, uint64_t height) {
    CAPTURE(height);
    const Address validatorEth = Secp256k1::toAddress(Secp256k1::toUPub(PrivKey(bytes::hex(
      "0x0000000000000000000000000000000000000000000000000000000000000002"))));
    CHECK(slot(imagePath, 0) == word(env.options.getChainID()));
    CHECK(slot(imagePath, 1) == word(height));
    CHECK(slot(imagePath, 2) == word(1'700'000'000'000'000ULL + height));
    CHECK(slot(imagePath, 3) == word(budget));
    CHECK(slot(imagePath, 4) == addressWord(env.signer));
    CHECK(slot(imagePath, 5) == addressWord(validatorEth));
    CHECK(slot(imagePath, 6) == word(2'500'000'000ULL));
    CHECK(slot(imagePath, 7) == word(2'500'000'000ULL));
    CHECK(slot(imagePath, 8) == word(0));
    CHECK(slot(imagePath, 9) == word(0));
    CHECK(slot(imagePath, 10) == word(0));
    CHECK(slot(imagePath, 11) == (height == 10 ? word(0) : Utils::makeBytes(blockTen->getHash())));
  };
  const std::string atTen = env.root + "/vm-ten";
  env.chain.state().saveSnapshot(atTen);
  checkEnvironment(atTen, 10);

  const auto atElevenCall = env.tx(target, 2, {}, 1'000'000);
  const auto blockEleven = env.body({atElevenCall});
  const auto elevenGas = Fixture::execute(env.chain, *blockEleven);
  REQUIRE(elevenGas.size() == 1);
  const auto originalReceipt = env.chain.storage().getTxAdditionalData(atElevenCall.hash());
  REQUIRE(originalReceipt.has_value());
  REQUIRE(originalReceipt->succeeded);
  const std::string atEleven = env.root + "/vm-eleven";
  env.chain.state().saveSnapshot(atEleven);
  checkEnvironment(atEleven, 11);

  const std::string replayRoot = SDKTestSuite::createTestDumpPath("VMEnvironmentReplay");
  Chain replay(SDKTestSuite::getOptionsForTest(replayRoot), replayRoot);
  replay.state().loadSnapshot(atTen, false);
  REQUIRE(replay.state().getHeight() == 10);
  CHECK(Fixture::execute(replay, *blockEleven) == elevenGas);
  const auto replayReceipt = replay.storage().getTxAdditionalData(atElevenCall.hash());
  REQUIRE(replayReceipt.has_value());
  CHECK(replayReceipt->succeeded == originalReceipt->succeeded);
  CHECK(replayReceipt->gasUsed == originalReceipt->gasUsed);
  const std::string replayImage = replayRoot + "/vm-eleven-replayed";
  replay.state().saveSnapshot(replayImage);
  checkEnvironment(replayImage, 11);
  const auto originalRows = DB(atEleven, DB::OpenMode::ReadOnly).getBatch(Bytes{});
  const auto replayRows = DB(replayImage, DB::OpenMode::ReadOnly).getBatch(Bytes{});
  REQUIRE(originalRows.size() == replayRows.size());
  CHECK(std::equal(originalRows.begin(), originalRows.end(), replayRows.begin(),
                   [](const DBEntry& a, const DBEntry& b) {
                     return a.key == b.key && a.value == b.value;
                   }));
}
