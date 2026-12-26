#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/evmcontractexecutor.h"
#include "contract/executioncontext.h"
#include "contract/common.h"
#include "bytes/cast.h"
#include "evmone/evmone.h"
#include <algorithm>
#include <array>
#include <memory>
#include <type_traits>

namespace TCallCodeEdge {
Address address(uint8_t last) { Bytes raw(20,0); raw[0]=0xb8; raw.back()=last; return Address(raw); }
const Address origin=address(1), recipient=address(2), owner=address(3), created=address(4);
Hash word(uint64_t value) { return Hash(uint256_t(value)); }
struct Observed {
  int kind=-1;
  Address from{},to{},code{};
  uint256_t value=0;
  Bytes input;
  bool readOnly=false;
};
std::shared_ptr<const ExecutionContext::BlockHashHistory> historyFor(uint64_t height) {
  if (height < 10) return {};
  auto history = std::make_shared<ExecutionContext::BlockHashHistory>();
  history->baseHeight = 9;
  for (uint64_t number = 10; number <= height; ++number) {
    history->blocks.emplace_back(number, Hash(uint256_t(0x1100 + number)));
  }
  return history;
}
struct Fixture {
  std::unique_ptr<evmc_vm,void(*)(evmc_vm*)> vm{evmc_create_evmone(),evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  std::shared_ptr<const ExecutionContext::BlockHashHistory> history;
  ExecutionContext context;
  EvmContractExecutor executor;
  bool probe=false;
  unsigned calls=0;
  Observed seen;
  explicit Fixture(uint64_t height=1, uint64_t timestampMicros=1,
                   Address coinbase=Address{}, uint64_t gasPrice=0)
    : history(historyFor(height)),
      context(ExecutionContext::Builder().storage(storage).storageOccupancy(occupancy)
        .accounts(accounts).contracts(contracts).evmContracts(code).blockGasLimit(1'000'000)
        .blockNumber(height).blockTimestamp(timestampMicros).txIndex(0).blockCoinbase(coinbase).txOrigin(origin)
        .blockHash(Hash{}).blockHashHistory(history).txHash(Hash{}).chainId(uint256_t(8080))
        .txGasPrice(uint256_t(gasPrice)).build()),
      executor(AnyEncodedMessageHandler::from(*this),context,vm.get(),IndexingMode::RPC_TRACE) {
    REQUIRE(vm);
  }
  template<concepts::CallMessage M> Bytes onMessage(M& msg) {
    if (!probe) return executor.execute(msg);
    ++calls;
    if constexpr (std::is_same_v<M,EncodedCallMessage>) seen.kind=0;
    if constexpr (std::is_same_v<M,EncodedStaticCallMessage>) seen.kind=1;
    if constexpr (std::is_same_v<M,EncodedDelegateCallMessage>) seen.kind=2;
    if constexpr (std::is_same_v<M,EncodedCallCodeMessage>) seen.kind=3;
    seen.from=Address(msg.from()); seen.to=Address(msg.to());
    if constexpr (std::is_same_v<M,EncodedDelegateCallMessage> || std::is_same_v<M,EncodedCallCodeMessage>)
      seen.code=Address(msg.codeAddress());
    else seen.code=Address(msg.to());
    if constexpr (!std::is_same_v<M,EncodedStaticCallMessage>) seen.value=msg.value();
    seen.input=Bytes(msg.input()); seen.readOnly=context.isReadOnly();
    msg.gas().use(7);
    return Bytes{0xa1,0x00,0xff};
  }
  template<concepts::CreateMessage M> Address onMessage(M& msg) {
    if (!probe) return executor.execute(msg);
    ++calls;
    if constexpr (std::is_same_v<M,EncodedCreateMessage>) seen.kind=4;
    if constexpr (std::is_same_v<M,EncodedSaltCreateMessage>) seen.kind=5;
    seen.from=Address(msg.from()); seen.value=msg.value(); seen.input=Bytes(msg.code());
    seen.readOnly=context.isReadOnly();
    msg.gas().use(7);
    return created;
  }
  void install(const Address& at,const Bytes& runtime) {
    auto account=context.createAccount(at); account.setNonce(1); account.setBalance(100);
    account.setContractType(ContractType::EVM);
    const auto hash=Utils::sha3(runtime); account.setCode(context.checkEVMContract(hash,runtime),hash);
  }
};
void append(Bytes& to,const Bytes& more) { to.insert(to.end(),more.begin(),more.end()); }
void pushAddress(Bytes& code,const Address& at) {
  code.push_back(0x73); const auto raw=bytes::cast<evmc_address>(at);
  code.insert(code.end(),raw.bytes,raw.bytes+20);
}
// Writes are deliberately after fingerprint construction. On failure the
// recipient's persistent/transient words and LOG0 must all roll back.
Bytes fingerprint(bool writes,uint8_t terminal=0xf3) {
  Bytes code{0x30,0x5f,0x52, 0x33,0x60,0x20,0x52, 0x34,0x60,0x40,0x52,
             0x5f,0x35,0x60,0x60,0x52};
  if (writes) append(code,Bytes{0x60,0x2a,0x60,0x02,0x55, 0x60,0x2b,0x60,0x03,0x5d, 0x5f,0x5f,0xa0});
  append(code,Bytes{0x60,0x80,0x5f,terminal}); return code;
}
Bytes parent(const Address& target,uint16_t childGas=50'000,uint8_t terminal=0xf3) {
  // Copy four input bytes, then CALLCODE(out=empty,in=0/4,value=7,target,gas).
  Bytes code{0x60,0x04,0x5f,0x5f,0x37, 0x5f,0x5f,0x60,0x04,0x5f,0x60,0x07};
  pushAddress(code,target);
  append(code,Bytes{0x61,uint8_t(childGas>>8),uint8_t(childGas),0xf2,
    0x5f,0x52, // success at memory 0
    0x3d,0x5f,0x60,0x20,0x3e, // copy all return/revert data after success
    0x3d,0x60,0x20,0x01,0x5f,terminal});
  return code;
}
Bytes expectedFingerprint(const Bytes& input) {
  Bytes result(128,0);
  const auto raw=bytes::cast<evmc_address>(recipient);
  std::copy(raw.bytes,raw.bytes+20,result.begin()+12);
  std::copy(raw.bytes,raw.bytes+20,result.begin()+44);
  result[95]=7; std::copy(input.begin(),input.end(),result.begin()+96); return result;
}
}

TEST_CASE("Independent EVMC frame mapping covers every supported kind and inherited static flag",
          "[regression][callcode-edge]") {
  using namespace TCallCodeEdge;
  // Literal expected encoded kind, value and code target. No production mapping
  // helper supplies the expected row. CREATE and CREATE2 supply a VM destination.
  struct Row { evmc_call_kind kind; bool flag; int encoded; bool creating; uint64_t value; Address code; };
  const std::array<Row,7> rows{{
    {EVMC_CALL,false,0,false,9,recipient},{EVMC_CALL,true,1,false,0,recipient},
    {EVMC_DELEGATECALL,false,2,false,9,owner},{EVMC_CALLCODE,false,3,false,9,owner},
    {EVMC_CALLCODE,true,3,false,9,owner},{EVMC_CREATE,false,4,true,9,Address{}},
    {EVMC_CREATE2,false,5,true,9,Address{}}
  }};
  const Bytes input{0xde,0x00,0xad,0xff};
  for (const auto& row:rows) for (bool inherited:{false,true}) {
    DYNAMIC_SECTION("kind="<<int(row.kind)<<" flag="<<row.flag<<" inherited="<<inherited) {
      Fixture env; env.probe=true;
      env.context.createAccount(origin).setNonce(11); env.context.commit();
      evmc_message msg{}; msg.kind=row.kind; msg.flags=row.flag?EVMC_STATIC:0; msg.depth=17; msg.gas=123456;
      msg.sender=bytes::cast<evmc_address>(origin);
      msg.recipient=bytes::cast<evmc_address>(row.creating ? created : recipient);
      msg.code_address=bytes::cast<evmc_address>(owner); msg.value.bytes[31]=9;
      msg.input_data=input.data(); msg.input_size=input.size();
      {
        ExecutionContext::ReadOnlyFrame readOnly(env.context,inherited);
        const auto result=env.executor.call(msg);
        if (row.creating && inherited) {
          CHECK(result.status_code==EVMC_STATIC_MODE_VIOLATION); CHECK(env.calls==0);
          CHECK(env.context.getAccount(origin).getNonce()==11);
        } else {
          REQUIRE(result.status_code==EVMC_SUCCESS); CHECK(result.gas_left==123449); CHECK(result.gas_refund==0);
          CHECK(env.calls==1); CHECK(env.seen.kind==row.encoded); CHECK(env.seen.from==origin);
          CHECK(env.seen.value==row.value); CHECK(env.seen.input==input);
          CHECK(env.seen.readOnly==(inherited||row.flag));
          if (row.creating) {
            CHECK(result.output_size==0);
            CHECK(env.context.getAccount(origin).getNonce()==12);
          } else {
            CHECK(env.seen.to==recipient); CHECK(env.seen.code==row.code);
            REQUIRE(result.output_size==3); CHECK(Bytes(result.output_data,result.output_data+result.output_size)==Bytes{0xa1,0x00,0xff});
            CHECK(env.context.getAccount(origin).getNonce()==11);
          }
        }
        CHECK(env.context.isReadOnly()==inherited);
      }
      CHECK_FALSE(env.context.isReadOnly()); CHECK(env.storage.empty()); CHECK(env.context.getEvents().empty());
    }
  }
}

TEST_CASE("Unsupported ABI call kinds remain total under flags and nonempty inputs",
          "[regression][callcode-edge]") {
  using namespace TCallCodeEdge;
  // 5,6,7 are representable in this EVMC enum, including its unsupported EOF kind.
  for (int kind:{5,6,7}) for (bool flag:{false,true}) {
    DYNAMIC_SECTION("kind="<<kind<<" static="<<flag) {
      Fixture env; env.probe=true; env.context.createAccount(origin).setNonce(11); env.context.commit();
      const Bytes input{0xff,0,0x42};
      evmc_message msg{}; msg.kind=static_cast<evmc_call_kind>(kind); msg.flags=flag?EVMC_STATIC:0;
      msg.gas=77; msg.sender=bytes::cast<evmc_address>(origin); msg.recipient=bytes::cast<evmc_address>(recipient);
      msg.input_data=input.data(); msg.input_size=input.size(); msg.value.bytes[31]=9;
      for (int repeat=0;repeat<3;++repeat) {
        const auto result=env.executor.call(msg);
        CHECK(result.status_code==EVMC_FAILURE); CHECK(result.gas_left==0); CHECK(result.gas_refund==0);
        CHECK(result.output_size==0); CHECK(result.output_data==nullptr); CHECK(env.calls==0);
        CHECK(env.context.getAccount(origin).getNonce()==11); CHECK(env.accounts.size()==1);
        CHECK(env.storage.empty()); CHECK(env.context.getEvents().empty()); CHECK_FALSE(env.context.isReadOnly());
      }
    }
  }
}

TEST_CASE("Pinned VM reads configured host environment through real bytecode",
          "[regression][host-environment]") {
  using namespace TCallCodeEdge;
  // Six independent EVM opcodes write six 32-byte words. The literal expected
  // words come from this fixture's declared context, not a host callback or
  // the engine's returned metadata.
  const Bytes runtime{
    0x46,0x60,0x00,0x52, // CHAINID
    0x43,0x60,0x20,0x52, // NUMBER
    0x42,0x60,0x40,0x52, // TIMESTAMP
    0x45,0x60,0x60,0x52, // GASLIMIT
    0x32,0x60,0x80,0x52, // ORIGIN
    0x41,0x60,0xa0,0x52, // COINBASE
    0x60,0xc0,0x5f,0xf3
  };
  Bytes expected(192,0);
  expected[30]=0x1f; expected[31]=0x90; // chain ID 8080
  expected[93]=0x0f; expected[94]=0x42; expected[95]=0x41; // timestamp 1,000,001 microseconds
  expected[125]=0x0f; expected[126]=0x42; expected[127]=0x40; // gas limit 1,000,000
  expected[140]=0xb8; expected[159]=1; // tx origin
  expected[172]=0xb8; expected[191]=5; // nonzero coinbase
  for (const uint64_t height : {10u,11u}) for (const bool readOnly : {false,true}) {
    DYNAMIC_SECTION("height="<<height<<" static="<<readOnly) {
      Fixture env(height,1'000'001,address(5)); env.install(recipient,runtime); env.context.commit();
      expected[63]=static_cast<uint8_t>(height); // independently selected block number
      Gas gas(1'000'000);
      if (readOnly) {
        EncodedStaticCallMessage msg(origin,recipient,gas,Bytes{});
        CHECK(env.executor.execute(msg)==expected);
      } else {
        EncodedCallMessage msg(origin,recipient,gas,uint256_t(0),Bytes{});
        CHECK(env.executor.execute(msg)==expected);
      }
      CHECK(env.context.getEvents().empty());
      CHECK(env.storage.empty());
      CHECK_FALSE(env.context.isReadOnly());
    }
  }
}

TEST_CASE("Pinned VM executes every supported host message kind with inherited static capability",
          "[regression][evmc-kinds]") {
  using namespace TCallCodeEdge;
  const Bytes input{0xde,0xad,0,0xef};
  struct Kind { evmc_call_kind kind; bool staticFlag; Address code; uint8_t value; };
  const std::array<Kind,4> calls{{
    {EVMC_CALL,false,recipient,9},
    {EVMC_CALL,true,recipient,0},
    {EVMC_CALLCODE,false,owner,9},
    {EVMC_DELEGATECALL,false,owner,9}
  }};
  for (uint64_t height : {10u,11u}) for (bool inherited : {false,true}) {
    for (const auto& row : calls) {
      DYNAMIC_SECTION("height="<<height<<" inherited="<<inherited
                      <<" kind="<<int(row.kind)<<" static="<<row.staticFlag) {
        Fixture env(height); env.install(recipient,fingerprint(false));
        env.install(owner,fingerprint(false)); env.context.commit();
        evmc_message message{};
        message.kind=row.kind;
        message.flags=row.staticFlag ? EVMC_STATIC : 0;
        message.depth=1; message.gas=500'000;
        message.sender=bytes::cast<evmc_address>(origin);
        message.recipient=bytes::cast<evmc_address>(recipient);
        message.code_address=bytes::cast<evmc_address>(row.code);
        message.value.bytes[31]=row.value;
        message.input_data=input.data(); message.input_size=input.size();
        ExecutionContext::ReadOnlyFrame outer(env.context,inherited);
        const auto result=env.executor.call(message);
        REQUIRE(result.status_code==EVMC_SUCCESS);
        REQUIRE(result.output_size==128);
        Bytes expected(128,0);
        const auto receiver=bytes::cast<evmc_address>(recipient);
        const auto sender=bytes::cast<evmc_address>(origin);
        std::copy(receiver.bytes,receiver.bytes+20,expected.begin()+12);
        std::copy(sender.bytes,sender.bytes+20,expected.begin()+44);
        expected[95]=row.value;
        std::copy(input.begin(),input.end(),expected.begin()+96);
        CHECK(Bytes(result.output_data,result.output_data+result.output_size)==expected);
        CHECK(env.context.isReadOnly()==inherited);
        CHECK(env.storage.empty()); CHECK(env.context.getEvents().empty());
      }
    }
    for (const auto kind : {EVMC_CREATE,EVMC_CREATE2}) {
      DYNAMIC_SECTION("height="<<height<<" inherited="<<inherited
                      <<" create="<<int(kind)) {
        Fixture env(height); env.context.createAccount(origin).setNonce(11); env.context.commit();
        const Bytes initcode{0x60,0x00,0x60,0x00,0xf3};
        evmc_message message{};
        message.kind=kind; message.depth=1; message.gas=500'000;
        message.sender=bytes::cast<evmc_address>(origin);
        message.recipient=bytes::cast<evmc_address>(created);
        message.input_data=initcode.data(); message.input_size=initcode.size();
        ExecutionContext::ReadOnlyFrame outer(env.context,inherited);
        const auto result=env.executor.call(message);
        if (inherited) {
          CHECK(result.status_code==EVMC_STATIC_MODE_VIOLATION);
          CHECK_FALSE(env.context.accountExists(created));
          CHECK(env.context.getAccount(origin).getNonce()==11);
        } else {
          CHECK(result.status_code==EVMC_SUCCESS);
          CHECK(env.context.accountExists(created));
          CHECK(env.context.getAccount(origin).getNonce()==12);
        }
        CHECK(env.context.isReadOnly()==inherited);
        CHECK(env.storage.empty()); CHECK(env.context.getEvents().empty());
      }
    }
  }
}

TEST_CASE("Pinned VM returns deterministic failure for unsupported host kinds at both forks",
          "[regression][evmc-kinds]") {
  using namespace TCallCodeEdge;
  const Bytes input{0xff,0,0x42};
  for (uint64_t height : {10u,11u}) for (int kind : {5,6,7}) {
    Fixture env(height); env.install(recipient,fingerprint(true)); env.context.commit();
    evmc_message message{};
    message.kind=static_cast<evmc_call_kind>(kind); message.gas=77;
    message.sender=bytes::cast<evmc_address>(origin);
    message.recipient=bytes::cast<evmc_address>(recipient);
    message.input_data=input.data(); message.input_size=input.size();
    for (int repeat=0;repeat<3;++repeat) {
      const auto result=env.executor.call(message);
      CHECK(result.status_code==EVMC_FAILURE);
      CHECK(result.gas_left==0); CHECK(result.output_size==0);
      CHECK(env.storage.empty()); CHECK(env.context.getEvents().empty());
      CHECK_FALSE(env.context.isReadOnly());
    }
  }
}

TEST_CASE("Pinned VM reads the complete selected host environment at heights ten and eleven",
          "[regression][evmc-environment]") {
  using namespace TCallCodeEdge;
  for (uint64_t height : {10u,11u}) for (bool readOnly : {false,true}) {
    DYNAMIC_SECTION("height="<<height<<" static="<<readOnly) {
      Fixture env(height,1'000'001,address(5),12'345);
      Bytes runtime;
      auto store=[&](uint8_t opcode,uint16_t offset) {
        runtime.push_back(opcode);
        if (offset < 256) { runtime.push_back(0x60); runtime.push_back(uint8_t(offset)); }
        else { runtime.push_back(0x61); runtime.push_back(uint8_t(offset>>8)); runtime.push_back(uint8_t(offset)); }
        runtime.push_back(0x52);
      };
      store(0x46,0);   // CHAINID
      store(0x43,32);  // NUMBER
      store(0x42,64);  // TIMESTAMP in microseconds
      store(0x45,96);  // GASLIMIT
      store(0x32,128); // ORIGIN
      store(0x41,160); // COINBASE
      store(0x3a,192); // GASPRICE
      store(0x48,224); // BASEFEE
      store(0x44,256); // PREVRANDAO
      store(0x4a,288); // BLOBBASEFEE
      runtime.push_back(0x5f); store(0x49,320); // BLOBHASH(0)
      runtime.push_back(0x60); runtime.push_back(uint8_t(height-1));
      store(0x40,352); // BLOCKHASH(previous height)
      append(runtime,Bytes{0x61,0x01,0x80,0x5f,0xf3});
      env.install(recipient,runtime); env.context.commit();

      Bytes expected(384,0);
      auto word64=[&](size_t index,uint64_t number) {
        for (size_t byte=0;byte<8;++byte) expected[index*32+31-byte]=uint8_t(number>>(8*byte));
      };
      auto wordAddress=[&](size_t index,const Address& addressValue) {
        const auto raw=bytes::cast<evmc_address>(addressValue);
        std::copy(raw.bytes,raw.bytes+20,expected.begin()+index*32+12);
      };
      word64(0,8080); word64(1,height); word64(2,1'000'001); word64(3,1'000'000);
      wordAddress(4,origin); wordAddress(5,address(5));
      word64(6,12'345); word64(7,2'500'000'000);
      if (height==11) word64(11,0x110a);

      Gas gas(1'000'000);
      if (readOnly) {
        EncodedStaticCallMessage message(origin,recipient,gas,Bytes{});
        CHECK(env.executor.execute(message)==expected);
      } else {
        EncodedCallMessage message(origin,recipient,gas,uint256_t(0),Bytes{});
        CHECK(env.executor.execute(message)==expected);
      }
      CHECK(env.context.getEvents().empty()); CHECK(env.storage.empty());
      CHECK_FALSE(env.context.isReadOnly());
    }
  }
}

TEST_CASE("Real CALLCODE fingerprint and child journal survive only successful enclosing execution",
          "[regression][callcode-edge]") {
  using namespace TCallCodeEdge;
  const Bytes input{0xde,0xad,0x00,0xef};
  for (int outcome:{0,1,2}) for (bool rootRevert:{false,true}) for (bool discard:{false,true}) {
    DYNAMIC_SECTION("child="<<outcome<<" rootRevert="<<rootRevert<<" discard="<<discard) {
      Fixture env; env.install(owner,fingerprint(true,outcome==1?0xfd:0xf3));
      env.install(recipient,parent(owner,outcome==2?18000:50000,rootRevert?0xfd:0xf3)); env.context.commit();
      const auto recipientBefore=env.accounts.at(recipient)->serialize(), ownerBefore=env.accounts.at(owner)->serialize();
      const auto run=[&] {
        Gas gas(1'000'000); EncodedCallMessage msg(origin,recipient,gas,uint256_t(0),input);
        if (rootRevert) { CHECK_THROWS_AS(env.executor.execute(msg),VMExecutionError); }
        else {
          const auto output=env.executor.execute(msg);
          REQUIRE(output.size()==(outcome==2?32:160));
          Bytes expected(32,0); expected.back()=outcome==0?1:0;
          if (outcome!=2) append(expected,expectedFingerprint(input));
          CHECK(output==expected);
        }
        const bool survives=outcome==0&&!rootRevert;
        CHECK(env.context.retrieve(recipient,word(2))==word(survives?42:0));
        CHECK(env.context.retrieveTransient(recipient,word(3))==word(survives?43:0));
        CHECK(env.context.retrieve(owner,word(2))==Hash{}); CHECK(env.context.retrieveTransient(owner,word(3))==Hash{});
        CHECK(env.context.getEvents().size()==(survives?1:0));
        if (survives) {
          REQUIRE(env.context.getEvents().size()==1);
          const auto& event=env.context.getEvents().front();
          CHECK(event.getAddress()==recipient); CHECK(event.getData().empty()); CHECK(event.getTopics().empty());
        }
        CHECK(env.accounts.at(recipient)->serialize()==recipientBefore); CHECK(env.accounts.at(owner)->serialize()==ownerBefore);
        CHECK(env.accounts.size()==2); CHECK(env.contracts.empty());
      };
      if (discard) {
        auto simulation=env.context.checkpoint(); run(); simulation.revert();
        CHECK(env.context.retrieve(recipient,word(2))==Hash{}); CHECK(env.context.retrieveTransient(recipient,word(3))==Hash{});
        CHECK(env.context.getEvents().empty());
      } else run();
    }
  }
}

TEST_CASE("Inherited static CALLCODE allows identity reads but rejects all child writes without leaking capability",
          "[regression][callcode-edge]") {
  using namespace TCallCodeEdge;
  const Bytes input{0xde,0xad,0x00,0xef};
  for (bool writes:{false,true}) {
    DYNAMIC_SECTION("writes="<<writes) {
      Fixture env; env.install(owner,fingerprint(writes)); env.install(recipient,parent(owner)); env.context.commit();
      Gas gas(1'000'000); EncodedStaticCallMessage msg(origin,recipient,gas,input);
      const auto output=env.executor.execute(msg);
      Bytes expected(32,0); expected.back()=writes?0:1;
      if (!writes) append(expected,expectedFingerprint(input));
      CHECK(output==expected); CHECK(env.storage.empty()); CHECK(env.context.getEvents().empty());
      CHECK(env.context.retrieveTransient(recipient,word(3))==Hash{}); CHECK_FALSE(env.context.isReadOnly());
      Gas retryGas(1'000'000); EncodedCallMessage retry(origin,recipient,retryGas,uint256_t(0),input);
      REQUIRE_NOTHROW(env.executor.execute(retry));
      CHECK(env.context.retrieve(recipient,word(2))==word(writes?42:0));
    }
  }
}

TEST_CASE("CREATE2 resolves its nonzero salt into the VM message recipient",
          "[regression][callcode-edge]") {
  using namespace TCallCodeEdge;
  struct CaptureVM : evmc_vm {
    evmc_message seen{};
    unsigned calls=0;
    CaptureVM() : evmc_vm{} {
      execute=[](evmc_vm* raw,const evmc_host_interface*,evmc_host_context*,evmc_revision,
                 const evmc_message* message,const uint8_t*,size_t) noexcept {
        auto& self=*static_cast<CaptureVM*>(raw); self.seen=*message; ++self.calls;
        evmc_result result{}; result.status_code=EVMC_SUCCESS; result.gas_left=message->gas;
        return result;
      };
    }
  } vm;
  Fixture env; env.context.createAccount(origin).setBalance(100); env.context.commit();
  EvmContractExecutor executor(env.context,&vm,IndexingMode::RPC_TRACE);
  const Bytes initcode{0x00}; const Hash salt=word(0x7b); Gas gas(1'000'000);
  EncodedSaltCreateMessage message(origin,gas,uint256_t(0),initcode,salt);
  REQUIRE_NOTHROW(executor.execute(message));
  REQUIRE(vm.calls==1); CHECK(vm.seen.kind==EVMC_CREATE2);
  CHECK(Address(vm.seen.sender)==origin); CHECK(vm.seen.depth==1);
  CHECK(Address(vm.seen.recipient)==generateContractAddress(origin,salt,initcode));
}
