/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/event.h"

#include "bytes/view.h"
#include "bytes/random.h"
#include "bytes/hex.h"
#include <cryptopp/keccak.h>

namespace TEvent {
  TEST_CASE("Event Class", "[unit][contract][event]") {
    SECTION("EVM Event Constructor") {
      Hash txHash = bytes::random();
      Hash blockHash = bytes::random();
      std::vector<Hash> topics = {bytes::random(), bytes::random(), bytes::random(), bytes::random(), bytes::random()};
      Address add(bytes::hex("0x1234567890123456789012345678901234567890"));
      Bytes data{0xDE, 0xAD, 0xBE, 0xEF};

      Event e(0, txHash, 1, blockHash, 2, add, data, topics, false);  
      REQUIRE(e.getLogIndex() == 0);
      REQUIRE(e.getTxHash() == txHash);
      REQUIRE(e.getTxIndex() == 1);
      REQUIRE(e.getBlockHash() == blockHash);
      REQUIRE(e.getBlockIndex() == 2);
      REQUIRE(e.getAddress() == add);
      REQUIRE(e.getData() == data);
      REQUIRE(e.getTopics().size() == 5);
      REQUIRE(e.getTopics()[0] == topics[0]);
      REQUIRE(e.getTopics()[1] == topics[1]);
      REQUIRE(e.getTopics()[2] == topics[2]);
      REQUIRE(e.getTopics()[3] == topics[3]);
      REQUIRE(e.getTopics()[4] == topics[4]);
      REQUIRE(e.isAnonymous() == false);
      REQUIRE(e.getSelector() == topics[0]);
    }

    SECTION("CPP Event Constructor") {
      Hash txHash = bytes::random();
      Hash blockHash = bytes::random();
      Address add(bytes::hex("0x1234567890123456789012345678901234567890"));

      // Anonymous event
      Event e1("myEvent", 0, txHash, 1, blockHash, 2, add, std::make_tuple(
        EventParam<std::string, true>("p1"),
        EventParam<std::string, true>("p2"),
        EventParam<std::string, true>("p3"),
        EventParam<std::string, true>("p4"),
        EventParam<std::string, true>("p5")
      ), true);
      REQUIRE(e1.getLogIndex() == 0);
      REQUIRE(e1.getTxHash() == txHash);
      REQUIRE(e1.getTxIndex() == 1);
      REQUIRE(e1.getBlockHash() == blockHash);
      REQUIRE(e1.getBlockIndex() == 2);
      REQUIRE(e1.getAddress() == add);
      REQUIRE(e1.getData() == Bytes());
      REQUIRE(e1.getTopics().size() == 4); // topics only goes up to 4 even though we put 5
      REQUIRE(e1.isAnonymous() == true);
      REQUIRE(e1.getSelector() == Hash());

      // Non-anonymous event
      Event e2("myEvent", 0, txHash, 1, blockHash, 2, add, std::make_tuple(
        EventParam<std::string, true>("p1"),
        EventParam<std::string, true>("p2"),
        EventParam<std::string, true>("p3"),
        EventParam<std::string, true>("p4"),
        EventParam<std::string, true>("p5")
      ), false);
      REQUIRE(e2.getLogIndex() == 0);
      REQUIRE(e2.getTxHash() == txHash);
      REQUIRE(e2.getTxIndex() == 1);
      REQUIRE(e2.getBlockHash() == blockHash);
      REQUIRE(e2.getBlockIndex() == 2);
      REQUIRE(e2.getAddress() == add);
      REQUIRE(e2.getData() == Bytes());
      REQUIRE(e2.getTopics().size() == 4); // topics only goes up to 4 (event signature + 3) even though we put 5
      REQUIRE(e2.isAnonymous() == false);
      REQUIRE(e2.getSelector() != Hash());
    }

    SECTION("JSON String Constructor") {
      // Copied from above
      std::string e1Str = "{\"name\":\"myEvent\",\"logIndex\":0,\"txHash\":\"0x05846d60d5b92b068c28a9017831e29827243bd4f642734977dcb111ccd40425\",\"txIndex\":1,\"blockHash\":\"0xec313458e29969850621411a36ab7b93c2b494ffb1ca77b5e62ea5b42100674d\",\"blockIndex\":2,\"address\":\"0x1234567890123456789012345678901234567890\",\"data\":[],\"topics\":[\"0x260e065801cba6ca065f28640c3d94ef235f67db5431448aae1a51af7214efaf\",\"0xc30a3ae685bfcb917dceb41e4afed5342f332572d5b3a8212679077685c494cb\",\"0xff05acda0d6ef15409d713cb0f124d2c3a3fd95b33af096109172229d5c8671a\",\"0x0c38459a0b5ed2a98afa2a407dc31ff1744c1c3159dbbbd3aef8736778a0e063\"],\"anonymous\":true}";
      std::string e2Str = "{\"name\":\"myEvent\",\"logIndex\":0,\"txHash\":\"0x05846d60d5b92b068c28a9017831e29827243bd4f642734977dcb111ccd40425\",\"txIndex\":1,\"blockHash\":\"0xec313458e29969850621411a36ab7b93c2b494ffb1ca77b5e62ea5b42100674d\",\"blockIndex\":2,\"address\":\"0x1234567890123456789012345678901234567890\",\"data\":[],\"topics\":[\"0x386cc2513b9e8b9e78a0792c33d6f69798774e0fa5424d3042fdd0fe7647420b\",\"0x260e065801cba6ca065f28640c3d94ef235f67db5431448aae1a51af7214efaf\",\"0xc30a3ae685bfcb917dceb41e4afed5342f332572d5b3a8212679077685c494cb\",\"0xff05acda0d6ef15409d713cb0f124d2c3a3fd95b33af096109172229d5c8671a\"],\"anonymous\":false}";

      Event e1(e1Str);
      Event e2(e2Str);

      REQUIRE(e1.getLogIndex() == 0);
      REQUIRE(e1.getTxHash().hex(true).get() == "0x05846d60d5b92b068c28a9017831e29827243bd4f642734977dcb111ccd40425");
      REQUIRE(e1.getTxIndex() == 1);
      REQUIRE(e1.getBlockHash().hex(true).get() == "0xec313458e29969850621411a36ab7b93c2b494ffb1ca77b5e62ea5b42100674d");
      REQUIRE(e1.getBlockIndex() == 2);
      REQUIRE(e1.getAddress().hex(true).get() == "0x1234567890123456789012345678901234567890");
      REQUIRE(e1.getData() == Bytes());
      REQUIRE(e1.getTopics().size() == 4);
      REQUIRE(e1.getTopics()[0].hex(true).get() == "0x260e065801cba6ca065f28640c3d94ef235f67db5431448aae1a51af7214efaf");
      REQUIRE(e1.getTopics()[1].hex(true).get() == "0xc30a3ae685bfcb917dceb41e4afed5342f332572d5b3a8212679077685c494cb");
      REQUIRE(e1.getTopics()[2].hex(true).get() == "0xff05acda0d6ef15409d713cb0f124d2c3a3fd95b33af096109172229d5c8671a");
      REQUIRE(e1.getTopics()[3].hex(true).get() == "0x0c38459a0b5ed2a98afa2a407dc31ff1744c1c3159dbbbd3aef8736778a0e063");
      REQUIRE(e1.isAnonymous() == true);
      REQUIRE(e1.getSelector() == Hash());

      REQUIRE(e2.getLogIndex() == 0);
      REQUIRE(e2.getTxHash().hex(true).get() == "0x05846d60d5b92b068c28a9017831e29827243bd4f642734977dcb111ccd40425");
      REQUIRE(e2.getTxIndex() == 1);
      REQUIRE(e2.getBlockHash().hex(true).get() == "0xec313458e29969850621411a36ab7b93c2b494ffb1ca77b5e62ea5b42100674d");
      REQUIRE(e2.getBlockIndex() == 2);
      REQUIRE(e2.getAddress().hex(true).get() == "0x1234567890123456789012345678901234567890");
      REQUIRE(e2.getData() == Bytes());
      REQUIRE(e2.getTopics().size() == 4);
      REQUIRE(e2.getTopics()[0].hex(true).get() == "0x386cc2513b9e8b9e78a0792c33d6f69798774e0fa5424d3042fdd0fe7647420b");
      REQUIRE(e2.getTopics()[1].hex(true).get() == "0x260e065801cba6ca065f28640c3d94ef235f67db5431448aae1a51af7214efaf");
      REQUIRE(e2.getTopics()[2].hex(true).get() == "0xc30a3ae685bfcb917dceb41e4afed5342f332572d5b3a8212679077685c494cb");
      REQUIRE(e2.getTopics()[3].hex(true).get() == "0xff05acda0d6ef15409d713cb0f124d2c3a3fd95b33af096109172229d5c8671a");
      REQUIRE(e2.isAnonymous() == false);
      REQUIRE(e2.getSelector() != Hash());
    }

    SECTION("Serialization (Normal + RPC)") {
      Hash txHash(Hex::toBytes("0x53472c61f1db8612fcdd17f24b78986bfa111ea3e323522456b1a78560f2215a"));
      Hash blockHash(Hex::toBytes("0x2b9b8644330d50ffb90c5fea02b73b562dfc550ec7f8c85f643b20391a972d5f"));
      Address add(bytes::hex("0x1234567890123456789012345678901234567890"));
      Event e1("myEvent", 0, txHash, 1, blockHash, 2, add, std::make_tuple(
        EventParam<std::string, true>("p1"),
        EventParam<std::string, true>("p2"),
        EventParam<std::string, true>("p3"),
        EventParam<std::string, true>("p4"),
        EventParam<std::string, true>("p5")
      ), false);

      std::string e1Str = e1.serializeToJson();
      json e1Json = e1.serializeForRPC();

      REQUIRE(e1Str == "{\"logIndex\":0,\"txHash\":\"0x53472c61f1db8612fcdd17f24b78986bfa111ea3e323522456b1a78560f2215a\",\"txIndex\":1,\"blockHash\":\"0x2b9b8644330d50ffb90c5fea02b73b562dfc550ec7f8c85f643b20391a972d5f\",\"blockIndex\":2,\"address\":\"0x1234567890123456789012345678901234567890\",\"data\":[],\"topics\":[\"0x386cc2513b9e8b9e78a0792c33d6f69798774e0fa5424d3042fdd0fe7647420b\",\"0x260e065801cba6ca065f28640c3d94ef235f67db5431448aae1a51af7214efaf\",\"0xc30a3ae685bfcb917dceb41e4afed5342f332572d5b3a8212679077685c494cb\",\"0xff05acda0d6ef15409d713cb0f124d2c3a3fd95b33af096109172229d5c8671a\"],\"anonymous\":false}");
      REQUIRE(e1Json.dump() == "{\"address\":\"0x1234567890123456789012345678901234567890\",\"blockHash\":\"0x2b9b8644330d50ffb90c5fea02b73b562dfc550ec7f8c85f643b20391a972d5f\",\"blockNumber\":\"0x2\",\"data\":\"0x\",\"logIndex\":\"0x0\",\"removed\":false,\"topics\":[\"0x386cc2513b9e8b9e78a0792c33d6f69798774e0fa5424d3042fdd0fe7647420b\",\"0x260e065801cba6ca065f28640c3d94ef235f67db5431448aae1a51af7214efaf\",\"0xc30a3ae685bfcb917dceb41e4afed5342f332572d5b3a8212679077685c494cb\",\"0xff05acda0d6ef15409d713cb0f124d2c3a3fd95b33af096109172229d5c8671a\"],\"transactionHash\":\"0x53472c61f1db8612fcdd17f24b78986bfa111ea3e323522456b1a78560f2215a\",\"transactionIndex\":\"0x1\"}");

      Event e2(e1Str);
      REQUIRE(e2.getLogIndex() == 0);
      REQUIRE(e2.getTxHash() == txHash);
      REQUIRE(e2.getTxIndex() == 1);
      REQUIRE(e2.getBlockHash() == blockHash);
      REQUIRE(e2.getBlockIndex() == 2);
      REQUIRE(e2.getAddress() == add);
      REQUIRE(e2.getData() == Bytes());
      REQUIRE(e2.getTopics().size() == 4);
      REQUIRE(e2.getTopics()[0].hex(true).get() == "0x386cc2513b9e8b9e78a0792c33d6f69798774e0fa5424d3042fdd0fe7647420b");
      REQUIRE(e2.getTopics()[1].hex(true).get() == "0x260e065801cba6ca065f28640c3d94ef235f67db5431448aae1a51af7214efaf");
      REQUIRE(e2.getTopics()[2].hex(true).get() == "0xc30a3ae685bfcb917dceb41e4afed5342f332572d5b3a8212679077685c494cb");
      REQUIRE(e2.getTopics()[3].hex(true).get() == "0xff05acda0d6ef15409d713cb0f124d2c3a3fd95b33af096109172229d5c8671a");
      REQUIRE(e2.isAnonymous() == false);
      REQUIRE(e2.getSelector() != Hash());
    }
  }

  TEST_CASE("Event nonindexed recursive tuple head size", "[unit][contract][abi-recursive-head]") {
    using Inner = std::tuple<uint256_t, uint256_t>;
    using S = std::tuple<Inner, uint256_t>;
    // Independent big-endian word construction; the oracle must not reuse the
    // encoder that it is validating.
    const auto word = [](uint64_t value) {
      Bytes out(32, 0);
      for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
      return out;
    };
    // Dynamic bytes are right-padded inside their final data word.
    const auto tailWord = [](uint8_t value) {
      Bytes out(32, 0);
      out[0] = value;
      return out;
    };
    const auto concat = [](std::initializer_list<Bytes> parts) {
      Bytes out;
      for (const Bytes& part : parts) Utils::appendBytes(out, part);
      return out;
    };
    const S value{Inner{uint256_t(1), uint256_t(2)}, uint256_t(3)};
    const Bytes tail{0x61};
    const auto params = std::make_tuple(
      EventParam<S, false>(value), EventParam<Bytes, false>(tail));
    const Bytes expected = concat({
      word(static_cast<uint64_t>(1)), word(static_cast<uint64_t>(2)), word(static_cast<uint64_t>(3)),
      word(static_cast<uint64_t>(0x80)), word(static_cast<uint64_t>(1)), tailWord(0x61)});
    REQUIRE(ABI::EventEncoder::encodeEventData(params) == expected);
  }

  TEST_CASE("Event data head excludes indexed parameters", "[unit][contract][native-event-data-head]") {
    // Independent big-endian word construction; these oracles never call the
    // production encoder, decoder or offset helper.
    const auto word = [](uint64_t value) {
      Bytes out(32, 0);
      for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
      return out;
    };
    const auto paddedTail = [&word](const auto& value) {
      Bytes out = word(static_cast<uint64_t>(value.size()));
      Bytes payload;
      payload.reserve(value.size());
      for (const auto& item : value) payload.push_back(static_cast<uint8_t>(item));
      size_t padded = ((payload.size() + 31) / 32) * 32;
      if (padded == 0) padded = 32;
      payload.resize(padded, 0);
      out.insert(out.end(), payload.begin(), payload.end());
      return out;
    };
    const auto concat = [](std::initializer_list<Bytes> parts) {
      Bytes out;
      for (const Bytes& part : parts) Utils::appendBytes(out, part);
      return out;
    };

    SECTION("indexed scalar plus nonindexed string") {
      const uint256_t id(7);
      const std::string text = "A";
      const auto params = std::make_tuple(
        EventParam<uint256_t, true>(id), EventParam<std::string, false>(text));
      const Bytes expected = concat({word(0x20), paddedTail(text)});
      REQUIRE(expected.size() == 96);
      REQUIRE(ABI::EventEncoder::encodeEventData(params) == expected);
    }

    SECTION("indexed dynamic tag plus static and dynamic survivors") {
      const std::string tag = "I";
      const uint256_t count(9);
      const std::string text = "A";
      const auto params = std::make_tuple(
        EventParam<std::string, true>(tag), EventParam<uint256_t, false>(count),
        EventParam<std::string, false>(text));
      const Bytes expected = concat({word(9), word(0x40), paddedTail(text)});
      REQUIRE(expected.size() == 128);
      REQUIRE(ABI::EventEncoder::encodeEventData(params) == expected);
    }

    SECTION("two indexed fields and two dynamic survivors") {
      const uint256_t id(7);
      const std::string a = "A";
      const bool flag = true;
      const Bytes b{0x42, 0x43};
      const auto params = std::make_tuple(
        EventParam<uint256_t, true>(id), EventParam<std::string, false>(a),
        EventParam<bool, true>(flag), EventParam<Bytes, false>(b));
      const Bytes expected = concat({word(0x40), word(0x80), paddedTail(a), paddedTail(b)});
      REQUIRE(expected.size() == 192);
      REQUIRE(ABI::EventEncoder::encodeEventData(params) == expected);
    }

    SECTION("flat static tuple survives at full width") {
      const bool flag = true;
      const std::tuple<uint256_t, uint256_t> pair{uint256_t(1), uint256_t(2)};
      const std::string text = "A";
      const auto params = std::make_tuple(
        EventParam<bool, true>(flag), EventParam<std::tuple<uint256_t, uint256_t>, false>(pair),
        EventParam<std::string, false>(text));
      const Bytes expected = concat({word(1), word(2), word(0x60), paddedTail(text)});
      REQUIRE(expected.size() == 160);
      REQUIRE(ABI::EventEncoder::encodeEventData(params) == expected);
    }

    SECTION("no indexed parameters keeps the existing head width") {
      const uint256_t id(7);
      const std::string text = "A";
      const auto params = std::make_tuple(
        EventParam<uint256_t, false>(id), EventParam<std::string, false>(text));
      const Bytes expected = concat({word(7), word(0x40), paddedTail(text)});
      REQUIRE(expected.size() == 128);
      REQUIRE(ABI::EventEncoder::encodeEventData(params) == expected);
    }

    SECTION("static mixed event data is unchanged") {
      const Address from(bytes::hex("0x0000000000000000000000000000000000000001"));
      const Address to(bytes::hex("0x0000000000000000000000000000000000000002"));
      const uint256_t amount(42);
      const auto params = std::make_tuple(
        EventParam<Address, true>(from), EventParam<Address, true>(to),
        EventParam<uint256_t, false>(amount));
      REQUIRE(ABI::EventEncoder::encodeEventData(params) == concat({word(42)}));
    }

    SECTION("all indexed event data is empty") {
      const uint256_t id(7);
      const std::string tag = "I";
      const auto params = std::make_tuple(
        EventParam<uint256_t, true>(id), EventParam<std::string, true>(tag));
      REQUIRE(ABI::EventEncoder::encodeEventData(params) == Bytes());
    }

    SECTION("indexed placement does not move surviving data") {
      const uint256_t id(7);
      const uint256_t count(9);
      const std::string text = "A";
      const auto leading = std::make_tuple(
        EventParam<uint256_t, true>(id), EventParam<std::string, false>(text),
        EventParam<uint256_t, false>(count));
      const auto middle = std::make_tuple(
        EventParam<std::string, false>(text), EventParam<uint256_t, true>(id),
        EventParam<uint256_t, false>(count));
      const auto trailing = std::make_tuple(
        EventParam<uint256_t, false>(count), EventParam<std::string, false>(text),
        EventParam<uint256_t, true>(id));
      const Bytes expectedLeading = concat({word(0x40), word(9), paddedTail(text)});
      const Bytes expectedTrailing = concat({word(9), word(0x40), paddedTail(text)});
      REQUIRE(expectedLeading.size() == 128);
      REQUIRE(ABI::EventEncoder::encodeEventData(leading) == expectedLeading);
      REQUIRE(ABI::EventEncoder::encodeEventData(middle) == expectedLeading);
      REQUIRE(ABI::EventEncoder::encodeEventData(trailing) == expectedTrailing);
    }

    SECTION("nonempty payload length boundaries") {
      const uint256_t id(7);
      const std::string len1 = "A";
      const std::string len31(31, 'B');
      const std::string len32(32, 'C');
      const std::string len33(33, 'D');
      const auto encode = [&id](const std::string& text) {
        return ABI::EventEncoder::encodeEventData(std::make_tuple(
          EventParam<uint256_t, true>(id), EventParam<std::string, false>(text)));
      };
      REQUIRE(encode(len1) == concat({word(0x20), paddedTail(len1)}));
      REQUIRE(encode(len31) == concat({word(0x20), paddedTail(len31)}));
      REQUIRE(encode(len32) == concat({word(0x20), paddedTail(len32)}));
      REQUIRE(encode(len33) == concat({word(0x20), paddedTail(len33)}));
      REQUIRE(encode(len1).size() == 96);
      REQUIRE(encode(len31).size() == 96);
      REQUIRE(encode(len32).size() == 96);
      REQUIRE(encode(len33).size() == 128);
    }

    SECTION("Event constructor stores filtered data") {
      const uint256_t id(7);
      const std::string text = "A";
      Hash txHash;
      Hash blockHash;
      const Address add(bytes::hex("0x1234567890123456789012345678901234567890"));
      Event event("Mixed", 0, txHash, 1, blockHash, 2, add, std::make_tuple(
        EventParam<uint256_t, true>(id), EventParam<std::string, false>(text)), false);
      REQUIRE(event.getData() == concat({word(0x20), paddedTail(text)}));
    }
  }
  TEST_CASE("Legacy array event preimage and nonindexed data preserve padding",
            "[unit][contract][abi-legacy-array-padding-edge]") {
    const auto word = [](uint64_t value) {
      Bytes out(32, 0);
      for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
      return out;
    };
    const auto frame = [](std::initializer_list<Bytes> parts) {
      Bytes out;
      for (const Bytes& part : parts) out.insert(out.end(), part.begin(), part.end());
      return out;
    };
    using Array = std::array<std::string, 2>;
    const Array value{"A", ""};
    Bytes letter(32, 0);
    letter[0] = 0x41;
    const Bytes preimage = frame({letter, word(0)});
    REQUIRE(ABI::EventEncoder::TypeEncoder<Array>::encode(value) == preimage);

    const Event nonindexed("Legacy", 0, Hash{}, 0, Hash{}, 0, Address{},
                           std::make_tuple(EventParam<Array, false>(value)), false);
    REQUIRE(nonindexed.getData() ==
            frame({word(2), word(0x40), word(0x80),
                   word(1), letter, word(0), word(0)}));
  }
}

namespace TLegacyArrayTopic {
Bytes word(uint64_t number) {
  Bytes result(32,0);
  for (unsigned i=0;i<8;++i) result[31-i]=uint8_t(number>>(8*i));
  return result;
}
Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes result;
  for (const auto& part:parts) result.insert(result.end(),part.begin(),part.end());
  return result;
}
Bytes padded(const Bytes& input) {
  Bytes result=input;
  result.resize(input.empty()?32:((input.size()+31)/32)*32,0);
  return result;
}
Bytes digest(const Bytes& preimage) {
  // Independent of BDK's ethash-backed Utils::sha3, with a fixed vector below.
  std::array<uint8_t,32> result{};
  CryptoPP::Keccak_256 keccak;
  keccak.CalculateDigest(result.data(),preimage.data(),preimage.size());
  return Bytes(result.begin(),result.end());
}
template<class T> void checkTopic(const T& value,const Bytes& expectedPreimage) {
  REQUIRE(ABI::EventEncoder::TypeEncoder<T>::encode(value)==expectedPreimage);
  CHECK(ABI::EventEncoder::encodeTopicSignature(value).asBytes()==digest(expectedPreimage));
}
}

TEST_CASE("Legacy indexed static arrays hash both multiword and single-word preimages",
          "[unit][contract][legacy-array-topic]") {
  using namespace TLegacyArrayTopic;
  SECTION("multiword") {
    const std::array<uint256_t,2> value{uint256_t(1),uint256_t(2)};
    const Bytes preimage=concat({word(1),word(2)});
    REQUIRE(digest(preimage)==Hex::toBytes(
      "e90b7bceb6e7df5418fb78d8ee546e97c83a08bbccc01a0644d599ccd2a7c2e0"));
    checkTopic(value,preimage);
  }
  SECTION("one-word must be hashed instead of stored raw") {
    const std::array<uint256_t,1> value{uint256_t(7)};
    REQUIRE(digest(word(7))!=word(7));
    checkTopic(value,word(7));
  }
  SECTION("zero extent hashes the empty preimage") {
    const std::array<uint256_t,0> value{};
    REQUIRE(digest(Bytes{})==Hex::toBytes(
      "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470"));
    checkTopic(value,Bytes{});
  }
  SECTION("one byte is a word array rather than the Bytes alias") {
    const std::array<uint8_t,1> value{0x41};
    checkTopic(value,word(0x41));
  }
}

TEST_CASE("Legacy indexed string arrays preserve first and last empty padding before hashing",
          "[unit][contract][legacy-array-topic]") {
  using namespace TLegacyArrayTopic;
  const int mode=GENERATE(0,1,2,3);
  const std::array<std::string,2> value{
    mode==0||mode==2?"":"A",mode==1||mode==2?"":"BC"};
  const Bytes first=value[0].empty()?word(0):padded(Bytes{'A'});
  const Bytes second=value[1].empty()?word(0):padded(Bytes{'B','C'});
  CAPTURE(mode);
  checkTopic(value,concat({first,second}));
}

TEST_CASE("Legacy indexed Bytes arrays preserve empty and multiword element padding",
          "[unit][contract][legacy-array-topic]") {
  using namespace TLegacyArrayTopic;
  const int mode=GENERATE(0,1,2,3);
  const std::array<Bytes,2> value{
    mode==0||mode==2?Bytes{}:Bytes{0xa1},mode==1||mode==2?Bytes{}:Bytes(33,0xb2)};
  CAPTURE(mode);
  checkTopic(value,concat({padded(value[0]),padded(value[1])}));
}

TEST_CASE("Legacy indexed nested arrays and tuples hash the full in-place preimage",
          "[unit][contract][legacy-array-topic]") {
  using namespace TLegacyArrayTopic;
  SECTION("array of tuples propagates legacy empty padding") {
    using Pair=std::tuple<std::string,uint256_t>;
    const std::array<Pair,2> value{Pair{"",uint256_t(7)},Pair{"A",uint256_t(9)}};
    checkTopic(value,concat({word(0),word(7),padded(Bytes{'A'}),word(9)}));
  }
  SECTION("array of legacy arrays") {
    using Inner=std::array<std::string,2>;
    const std::array<Inner,1> value{Inner{"A",""}};
    checkTopic(value,concat({padded(Bytes{'A'}),word(0)}));
  }
  SECTION("legacy array of dynamic vectors") {
    const std::array<std::vector<std::string>,1> value{std::vector<std::string>{"","BC"}};
    checkTopic(value,concat({word(0),padded(Bytes{'B','C'})}));
  }
}

TEST_CASE("Legacy array Event construction preserves selector and nonindexed data",
          "[unit][contract][legacy-array-topic]") {
  using namespace TLegacyArrayTopic;
  using Array=std::array<std::string,2>;
  // EventParam stores const references. These values outlive every Event.
  const Array indexed{"A",""};
  const Array nonindexed{"A",""};
  const uint256_t scalar=7;
  const auto params=std::make_tuple(EventParam<Array,true>(indexed),
    EventParam<Array,false>(nonindexed),EventParam<uint256_t,false>(scalar));
  const Bytes arrayBody=concat({word(2),word(64),word(128),word(1),padded(Bytes{'A'}),word(0),word(0)});
  // Historical std::array is inline count/offset body; its following sibling
  // is appended after that body. This is a legacy compatibility control.
  const Bytes expectedData=concat({arrayBody,word(7)});
  REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Array>()=="string[]");
  REQUIRE(ABI::EventEncoder::encodeEventData(params)==expectedData);
  const std::string signature="LegacyTopic(string[],string[],uint256)";
  const Bytes selector=digest(Bytes(signature.begin(),signature.end()));
  for(const bool anonymous:{false,true}) {
    CAPTURE(anonymous);
    const Event event("LegacyTopic",0,Hash{},0,Hash{},1,Address{},params,anonymous);
    REQUIRE(event.getTopics().size()==(anonymous?1:2));
    CHECK(event.getData()==expectedData);
    if(!anonymous) CHECK(event.getTopics().front().asBytes()==selector);
    CHECK(event.getTopics().back().asBytes()==digest(concat({padded(Bytes{'A'}),word(0)})));
    // Stored historical topics are deserialized verbatim; never rewritten.
    const Event restored(event.serializeToJson());
    CHECK(restored.getTopics()==event.getTopics());
    CHECK(restored.getData()==expectedData);
  }
}

TEST_CASE("Legacy array topic encoding retains ordinary scalar string Bytes tuple and vector topics",
          "[unit][contract][legacy-array-topic]") {
  using namespace TLegacyArrayTopic;
  const uint256_t scalar=7;
  CHECK(ABI::EventEncoder::encodeTopicSignature(scalar).asBytes()==word(7));
  const std::string text="A";
  const Bytes content{'A'};
  CHECK(ABI::EventEncoder::encodeTopicSignature(text).asBytes()==digest(content));
  CHECK(ABI::EventEncoder::encodeTopicSignature(content).asBytes()==digest(content));
  const std::tuple<uint256_t,uint256_t> tuple{uint256_t(1),uint256_t(2)};
  const std::vector<uint256_t> vector{uint256_t(1),uint256_t(2)};
  const ABI::FixedArray<uint256_t,2> canonical{uint256_t(1),uint256_t(2)};
  const Bytes expected=digest(concat({word(1),word(2)}));
  CHECK(ABI::EventEncoder::encodeTopicSignature(tuple).asBytes()==expected);
  CHECK(ABI::EventEncoder::encodeTopicSignature(vector).asBytes()==expected);
  CHECK(ABI::EventEncoder::encodeTopicSignature(canonical).asBytes()==expected);
  // Opaque historical one-word topics remain exactly what storage contains.
  const Event historical(0,Hash{},0,Hash{},1,Address{},Bytes{},std::vector<Hash>{Hash(word(7))},true);
  const Event restored(historical.serializeToJson());
  REQUIRE(restored.getTopics().size()==1);
  CHECK(restored.getTopics()[0].asBytes()==word(7));
}

