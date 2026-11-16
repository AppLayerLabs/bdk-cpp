#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/finalizedblock.h"
#include "utils/ecdsa.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"
#include <limits>
#include <memory>
#include <optional>
#include <utility>

// Additional test, separate from the byte-identical primary
// regression values: a child credit must leave room for unused reserved gas.
TEST_CASE("Fixed-price inbound credits retain room for unused fee reservation",
          "[regression][fixed-price-fee-credit]") {
  const uint256_t price=2'500'000'000ULL, reservation=price*100'000;
  for (const bool nearLimit:{false,true}) {
    DYNAMIC_SECTION("credit would overflow balance including locked fee="<<nearLimit) {
      const auto root=SDKTestSuite::createTestDumpPath("fixedFeeCredit");
      const auto options=SDKTestSuite::getOptionsForTest(root);
      Blockchain chain(options,root);
      const PrivKey key=Hash(bytes::hex(
        "0x0000000000000000000000000000000000000000000000000000000000000004"));
      const Address sender=Secp256k1::toAddress(Secp256k1::toUPub(key));
      const auto validator=Secp256k1::toPub(PrivKey(bytes::hex(
        "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
      chain.state().initChain(9,1'700'000'000ULL,{{validator,10}});
      chain.state().setBalance(sender,uint256_t("1000000000000000000000"));
      uint64_t height=10;
      const auto apply=[&](std::optional<Address> to,const Bytes& data,uint64_t nonce,uint64_t limit) {
        const TxBlock tx(to,sender,data,options.getChainID(),nonce,0,0,price*2,limit,key,{});
        std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx)};
        const uint64_t number=height++;
        const FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)),Hash{},Hash{},
          1'700'000'000'000'000ULL+number,number,std::move(txs),Hash(uint256_t(number)),Hash{});
        std::vector<bool> success;std::vector<uint64_t> used;std::vector<CometValidatorUpdate> updates;
        chain.state().processBlock(block,success,used,updates);
        REQUIRE(success.size()==1);REQUIRE(used.size()==1);
        return std::pair{bool(success.front()),used.front()};
      };
      // Send SELFBALANCE to ORIGIN using a real EVM CALL; POP its status.
      const Bytes init=Hex::toBytes("600a600a5f39600a5ff35f5f5f5f47325af15000");
      REQUIRE(apply(std::nullopt,init,0,1'000'000).first);
      const Address payer=generateContractAddress(uint64_t(0),sender);
      const uint256_t before=std::numeric_limits<uint256_t>::max()-1-(nearLimit?uint256_t(0):reservation);
      chain.state().setBalance(sender,before);
      chain.state().setBalance(payer,reservation);
      std::pair<bool,uint64_t> result{};
      REQUIRE_NOTHROW(result=apply(payer,Bytes{},1,100'000));
      CHECK(result.second>21'000);CHECK(result.second<=100'000);
      const uint256_t credit=nearLimit?uint256_t(0):reservation;
      CHECK(chain.state().getNativeBalance(sender)==before+credit-price*result.second);
      CHECK(chain.state().getNativeBalance(payer)==reservation-credit);
      CHECK(chain.state().getNativeNonce(sender)==2);
      CHECK(result.first); // Pure-EVM child rejection must remain catchable.
      const TxBlock call(payer,sender,Bytes{},options.getChainID(),1,0,0,price*2,100'000,key,{});
      const auto stored=chain.storage().getCallTrace(call.hash());
      REQUIRE(stored.has_value());
      CHECK(stored->status==trace::CallStatus::SUCCEEDED);
      REQUIRE(stored->calls.size()==1);
      CHECK(stored->calls.front().status==(nearLimit?
        trace::CallStatus::EXECUTION_REVERTED:trace::CallStatus::SUCCEEDED));
    }
  }
}
