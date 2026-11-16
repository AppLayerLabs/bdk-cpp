#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/event.h"
#include <cryptopp/keccak.h>
#include <array>
#include <tuple>

namespace TEventHead {
Bytes word(uint64_t value) {
  Bytes out(32,0); for (unsigned i=0;i<8;++i) out[31-i] = uint8_t(value>>(8*i)); return out;
}
Bytes concat(std::initializer_list<Bytes> pieces) {
  Bytes out; for (const auto& piece : pieces) out.insert(out.end(),piece.begin(),piece.end()); return out;
}
}

TEST_CASE("Indexed event permutations preserve recursive static and dynamic survivors",
          "[event-head-edge]") {
  using namespace TEventHead;
  using Nested = std::tuple<std::tuple<uint256_t,uint256_t>,int24_t>;
  const Nested nested{std::make_tuple(uint256_t(11),uint256_t(7)),int24_t(-2)};
  const Bytes fixed = word(11);
  Bytes negative(32,0xff); negative.back()=0xfe;
  Bytes a(32,0); a.front()='A';
  Bytes bc(32,0); bc[0]='B'; bc[1]='C';
  // Three inline static words + two dynamic heads =160. Tail A is64,
  // therefore the second tail starts224, independently of skipped fields.
  const Bytes expected = concat({fixed,word(7),negative,word(160),word(224),word(1),a,word(2),bc});
  REQUIRE(expected.size() == 288);
  const std::string text = "A";
  const Bytes content{'B','C'};
  const auto n = EventParam<Nested,false>(nested);
  const auto s = EventParam<std::string,false>(text);
  const auto b = EventParam<Bytes,false>(content);
  CHECK(ABI::EventEncoder::encodeEventData(std::make_tuple(n,s,b)) == expected);
  for (const size_t size : {size_t(0),size_t(1),size_t(31),size_t(32),size_t(33),size_t(257),size_t(4096)}) {
    CAPTURE(size);
    const std::string skipped(size,'I');
    const Bytes skippedBytes(size,0xab);
    const auto index = EventParam<std::string,true>(skipped);
    const auto other = EventParam<Bytes,true>(skippedBytes);
    CHECK(ABI::EventEncoder::encodeEventData(std::make_tuple(index,n,s,b)) == expected);
    const auto check = [&](const auto& params) {
      CHECK(ABI::EventEncoder::encodeEventData(params) == expected);
      for (const bool anonymous : {false,true}) {
        Event event("EventHead",0,Hash{},0,Hash{},1,Address{},params,anonymous);
        CHECK(event.getData() == expected);
        CHECK(event.isAnonymous() == anonymous);
        CHECK(event.getTopics().size() == (anonymous ? 2 : 3));
      }
    };
    check(std::make_tuple(index,n,s,other,b));
    check(std::make_tuple(n,index,s,other,b));
    check(std::make_tuple(n,s,b,index,other));
  }
  CHECK(ABI::EventEncoder::encodeEventData(std::make_tuple(n)) == concat({fixed,word(7),negative}));
  CHECK(ABI::EventEncoder::encodeEventData(std::tuple{}) == Bytes{});
  CHECK(ABI::EventEncoder::encodeEventData(std::make_tuple(
    EventParam<std::string,true>("A"),EventParam<bool,true>(true))) == Bytes{});
}

TEST_CASE("Composite event topic uses a fixed independently checked Keccak digest",
          "[event-head-edge]") {
  using namespace TEventHead;
  using Pair = std::tuple<uint256_t,uint256_t>;
  const Pair pair{uint256_t(1),uint256_t(2)};
  const Bytes preimage = concat({word(1),word(2)});
  const Bytes digest = Hex::toBytes(
    "e90b7bceb6e7df5418fb78d8ee546e97c83a08bbccc01a0644d599ccd2a7c2e0");
  // Crypto++ Keccak is a separate implementation from Utils::sha3/ethash.
  // Both reference execution and BDK execution happen in this test.
  std::array<uint8_t,32> reference{};
  CryptoPP::Keccak_256 keccak;
  keccak.CalculateDigest(reference.data(),preimage.data(),preimage.size());
  REQUIRE(Bytes(reference.begin(),reference.end()) == digest);
  CHECK(ABI::EventEncoder::TypeEncoder<Pair>::encode(pair) == preimage);
  CHECK(ABI::EventEncoder::encodeTopicSignature(pair).asBytes() == digest);
  const std::vector<uint256_t> vector{uint256_t(1),uint256_t(2)};
  CHECK(ABI::EventEncoder::encodeTopicSignature(vector).asBytes() == digest);
  const ABI::FixedArray<uint256_t,2> fixed{uint256_t(1),uint256_t(2)};
  CHECK(ABI::EventEncoder::encodeTopicSignature(fixed).asBytes() == digest);
}
