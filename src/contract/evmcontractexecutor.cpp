#include "evmcontractexecutor.h"

#include "bytes/cast.h"
#include "bytes/hex.h"
#include "activation.h"
#include "common.h"
#include "outofgas.h"
#include "precompiledcontractexecutor.h"
#include "utils/evmcconv.h"
#include "contract/costs.h"
#include "core/feeprofile.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <string>
#include <type_traits>
#include <utility>

static_assert(EVMC_ABI_VERSION == 19);
static_assert(static_cast<int>(ExecutionContext::StorageStatus::Assigned) == EVMC_STORAGE_ASSIGNED);
static_assert(static_cast<int>(ExecutionContext::StorageStatus::Added) == EVMC_STORAGE_ADDED);
static_assert(static_cast<int>(ExecutionContext::StorageStatus::Deleted) == EVMC_STORAGE_DELETED);
static_assert(static_cast<int>(ExecutionContext::StorageStatus::Modified) == EVMC_STORAGE_MODIFIED);
static_assert(static_cast<int>(ExecutionContext::StorageStatus::DeletedAdded) == EVMC_STORAGE_DELETED_ADDED);
static_assert(static_cast<int>(ExecutionContext::StorageStatus::ModifiedDeleted) == EVMC_STORAGE_MODIFIED_DELETED);
static_assert(static_cast<int>(ExecutionContext::StorageStatus::DeletedRestored) == EVMC_STORAGE_DELETED_RESTORED);
static_assert(static_cast<int>(ExecutionContext::StorageStatus::AddedDeleted) == EVMC_STORAGE_ADDED_DELETED);
static_assert(static_cast<int>(ExecutionContext::StorageStatus::ModifiedRestored) == EVMC_STORAGE_MODIFIED_RESTORED);

namespace {
// A runtime validation failure is not an ordinary EVM REVERT. It crosses the
// noexcept EVMC callback as its exact selected status so an enclosing frame
// cannot mistake it for catchable constructor failure.
class ContractValidationFailure final : public std::exception {
public:
  const char* what() const noexcept override { return "EVM contract validation failure"; }
};

// A selected-profile creation destination collision executes like an invalid
// first initcode opcode. Keep it distinct from an ordinary constructor revert
// so a host-reached CREATE/CREATE2 reports the exceptional EVMC status.
class ContractCollisionFailure final : public std::exception {
public:
  const char* what() const noexcept override { return "EVM creation destination collides with existing state"; }
};
}

Bytes AccountCodeIdentity::nativeCode() const {
  std::string code(nativePrefix_);
  code.append(nativeContract_->getContractName());
  return Bytes(code.begin(), code.end());
}

size_t AccountCodeIdentity::size() const {
  if (!exists_) return 0;
  if (account_.getContractType() == ContractType::CPP) {
    return nativePrefix_.size() + nativeContract_->getContractName().size();
  }
  return account_.getCode().size();
}

Hash AccountCodeIdentity::hash() const {
  if (!exists_) return {};
  if (account_.getContractType() == ContractType::CPP) return Utils::sha3(nativeCode());
  const auto code = account_.getCode();
  if (!code.empty()) return Hash(account_.getCodeHash());
  // EIP-161 empty accounts have the same EXTCODEHASH result as absent ones.
  if (account_.getNonce() == 0 && account_.getBalance() == 0) return {};
  return Utils::sha3(Bytes{});
}

size_t AccountCodeIdentity::copy(size_t offset, uint8_t* buffer, size_t bufferSize) const {
  if (!exists_ || bufferSize == 0 || buffer == nullptr) return 0;
  if (account_.getContractType() == ContractType::CPP) {
    const auto code = nativeCode();
    if (offset >= code.size()) return 0;
    const auto count = std::min(bufferSize, code.size() - offset);
    std::copy_n(code.data() + offset, count, buffer);
    return count;
  }
  const auto code = account_.getCode();
  if (offset >= code.size()) return 0;
  const auto count = std::min(bufferSize, code.size() - offset);
  std::copy_n(code.data() + offset, count, buffer);
  return count;
}

Bytes AccountCodeIdentity::bytes() const {
  if (!exists_) return {};
  if (account_.getContractType() == ContractType::CPP) return nativeCode();
  const auto code = account_.getCode();
  return code.empty() ? Bytes{} : Bytes(code);
}

constexpr decltype(auto) getAndThen(auto&& map, const auto& key, auto&& andThen, auto&& orElse) {
  const auto it = map.find(key);

  if (it == map.end()) {
    return std::invoke(orElse);
  } else {
    return std::invoke(andThen, it->second);
  }
}

constexpr auto getAndThen(auto&& map, const auto& key, auto&& andThen) {
  using Result = std::invoke_result_t<decltype(andThen), decltype(map.find(key)->second)>;
  return getAndThen(map, key, andThen, [] () { return Result{}; });
}


template<concepts::Message M>
constexpr evmc_call_kind getEvmcKind(const M& msg) {
  if constexpr (concepts::SaltMessage<M>) {
    return EVMC_CREATE2;
  } else if (concepts::CreateMessage<M>) {
    return EVMC_CREATE;
  } else if (concepts::DelegateCallMessage<M>) {
    return EVMC_DELEGATECALL;
  } else if (concepts::CallCodeMessage<M>) {
    return EVMC_CALLCODE;
  } else {
    return EVMC_CALL;
  }

  std::unreachable();
}

template<concepts::Message M>
constexpr evmc_flags getEvmcFlags(const M& msg, bool inheritedReadOnly) {
  if (inheritedReadOnly || concepts::StaticCallMessage<M>) {
    return EVMC_STATIC;
  } else {
    return evmc_flags{};
  }
}

template<concepts::CallMessage M>
constexpr evmc_message makeEvmcMessage(const M& msg, int32_t depth, bool readOnly) {
  return evmc_message{
    .kind = getEvmcKind(msg),
    .flags = getEvmcFlags(msg, readOnly),
    .depth = depth,
    .gas = int64_t(msg.gas()),
    .recipient = bytes::cast<evmc_address>(messageRecipientOrDefault(msg)),
    .sender = bytes::cast<evmc_address>(msg.from()),
    .input_data = msg.input().data(),
    .input_size = msg.input().size(),
    .value = EVMCConv::uint256ToEvmcUint256(messageValueOrZero(msg)),
    .code_address = bytes::cast<evmc_address>(messageCodeAddress(msg))
  };
}

template<concepts::CreateMessage M>
constexpr evmc_message makeEvmcMessage(const M& msg, int32_t depth, View<Address> contractAddress) {
  return evmc_message{
    .kind = getEvmcKind(msg),
    .flags = 0,
    .depth = depth,
    .gas = int64_t(msg.gas()),
    .recipient = bytes::cast<evmc_address>(contractAddress),
    .sender = bytes::cast<evmc_address>(msg.from()),
    .input_data = nullptr,
    .input_size = 0,
    .value = EVMCConv::uint256ToEvmcUint256(messageValueOrZero(msg)),
    .code_address = evmc_address{}
  };
}

Bytes EvmContractExecutor::executeEvmcMessage(evmc_vm* vm, const evmc_host_interface* host, evmc_host_context* context, evmc_message msg, Gas& gas, View<Bytes> code) {
  StaticViolationFrame violation(*this);
  MixedScopeFrame mixedScope(*this);

  // evmone applies host.set_storage before it charges the SSTORE gas, so a
  // frame that runs out of gas (or otherwise fails natively) can leave a
  // journaled write behind. Give every EVMC frame its own checkpoint and only
  // commit the journal when the frame reports success; exceptions and
  // EVMC_OUT_OF_GAS unwind through ~Checkpoint and restore the pre-frame state.
  auto checkpoint = context_.checkpoint();
  msg.code = code.data();
  msg.code_size = code.size();
  evmc::Result result(::evmc_execute(
    vm,
    host,
    context,
    PrecompiledContractExecutor::usesOsaka(context_.getBlockNumber()) ? EVMC_OSAKA : EVMC_PRAGUE,
    &msg,
    code.data(),
    code.size()));

  // BDK policy: no refunds, keep gross gas. The signed EVMC
  // gas_refund counter is deliberately ignored; it cannot replenish executable
  // gas or enter root settlement, including through nested or mixed frames.
  gas = Gas(result.gas_left);

  // A transient journal/retrieval failure is a native fault: poison the whole
  // body rather than letting a nested EVMC_REVERT look like an ordinary
  // contract failure that the enclosing frame could catch and continue from.
  if (context_.hasTransientFault()) {
    throw DynamicException("EVM transient storage journal failure");
  }

  // The same whole-body poisoning applies to SSTORE classification/journal
  // failures: a nested EVMC_REVERT must not mask an internal host fault.
  if (context_.hasStorageFault()) {
    throw DynamicException("EVM storage journal failure");
  }
  if (selfdestructFault_) {
    throw DynamicException("EVM SELFDESTRUCT journal or balance failure");
  }

  if (violation.violated) {
    throw DynamicException("Read-only EVM frame attempted a state change");
  }

  if (result.status_code == EVMC_SUCCESS) {
    Bytes output;
    if (result.output_size != 0) {
      output.assign(result.output_data, result.output_data + result.output_size);
    }
    mixedScope.commit();
    checkpoint.commit();
    return output;
  } else if (result.status_code == EVMC_OUT_OF_GAS) {
    throw OutOfGas();
  } else {
    // At the Osaka activation boundary, each EVMC frame must expose its own
    // output to its caller. The cached deepest error is only a diagnostic for
    // the eventual RPC message; it is not the frame's return-data buffer.
    const bool frameByteFidelity = PrecompiledContractExecutor::usesOsaka(context_.getBlockNumber());
    if (result.output_size > 0) {
      Bytes frameData(result.output_data, result.output_data + result.output_size);
      if (this->deepestError_) {
        if (frameByteFidelity) {
          throw VMExecutionError(deepestError_->code(), std::string(deepestError_->message()), std::move(frameData));
        }
        throw *this->deepestError_;
      } else {
        std::string reason;
        if (frameByteFidelity) {
          // Invalid Error(string) encoding is still opaque EVM revert data.
          // Diagnostic decoding must never rewrite the bytes sent to a caller.
          try {
            reason = ABI::Decoder::decodeError(View<Bytes>(frameData));
          } catch (const std::bad_alloc&) {
            throw;
          } catch (const std::exception&) {
            reason.clear();
          }
        } else {
          reason = ABI::Decoder::decodeError(View<Bytes>(result.output_data, result.output_size));
        }
        this->deepestError_ = std::make_unique<VMExecutionError>(
         -32000,
          "EVM Contract execution failed with "
            + ((!reason.empty()) ? "\"" + reason + "\" " : "unknown reason ")
            + "with the deepest "
            + ((msg.recipient.bytes != msg.code_address.bytes) ? "DELEGATED CALL " : "CALL ")
            + "fail from: "
            + Address(msg.sender).hex(true).get()
            + " to: " + Address(msg.recipient).hex(true).get()
            + " code address: " + Address(msg.code_address).hex(true).get()
            + " and input: " + Hex::fromBytes(View<Bytes>(msg.input_data, msg.input_size), true).get(),
            std::move(frameData)
        );
        throw *this->deepestError_;
      }
    }

    if (frameByteFidelity && this->deepestError_) {
      throw VMExecutionError(deepestError_->code(), std::string(deepestError_->message()), Bytes{});
    }

    this->deepestError_ = std::make_unique<VMExecutionError>(
      -32000,
      std::string("EVM Contract execution failed with no specified reason with the deepest ")
        + ((msg.recipient.bytes != msg.code_address.bytes) ? "DELEGATED CALL " : "CALL ")
        + "fail from: "
        + Address(msg.sender).hex(true).get()
        + " to: " + Address(msg.recipient).hex(true).get()
        + " code address: " + Address(msg.code_address).hex(true).get(),
        Bytes()
    );
    throw *this->deepestError_;
  }
}

void EvmContractExecutor::createContractImpl(auto& msg, ExecutionContext& context, View<Address> contractAddress, evmc_vm *vm, evmc::Host& host, int32_t depth) {
  // Ordered creation state machine. Admission was already performed without
  // mutation by the caller. Everything below is journaled under this child
  // checkpoint so a failed initcode, validation or deposit restores the
  // destination, its endowment and any code-cache entry. The creator nonce
  // transition is intentionally outside this checkpoint: a caught child
  // failure consumes it, while an enclosing/root failure still removes it.
  auto checkpoint = context.checkpoint();

  const uint256_t value = messageValueOrZero(msg);

  // Destination preparation before initcode: journaled presence, the selected
  // initial nonce and the empty-runtime identity. EXTCODESIZE/EXTCODEHASH of
  // the address under construction observe an empty account from here on.
  {
    auto account = context.createAccount(contractAddress);
    account.setNonce(1);
    // A prefunded but empty destination may carry a stale empty-code pointer
    // or hash. It is admissible, yet the constructor and snapshot loader must
    // see one canonical empty-runtime identity until nonempty code is stored.
    account.setCode(nullptr, Hash{});
    account.setContractType(ContractType::NOT_A_CONTRACT);
    context.registerEvmCreation(contractAddress);
  }

  // Complete prefund-plus-endowment: debit the creator exactly once and credit
  // the destination before the constructor runs, so initcode observes the
  // credited balance and the creator cannot be charged twice.
  context.transferBalance(msg.from(), contractAddress, value);

  Bytes code = executeEvmcMessage(vm, &evmc::Host::get_interface(), host.to_context(),
    makeEvmcMessage(msg, depth, contractAddress), msg.gas(), msg.code());

  // Activated runtime rules, enforced after initcode but before publication.
  if (code.size() > 24576) {
    // EIP-170 classifies an oversized returned runtime as out of gas. The
    // exceptional abort consumes the whole remaining creation gas for both a
    // host-reached child and a signed top-level transaction.
    msg.gas().use(static_cast<uint256_t>(msg.gas()));
    throw OutOfGas{};
  }
  if (!code.empty() && code[0] == 0xef) {
    // EIP-3541 keeps the selected EVMC validation status for a 0xEF prefix,
    // but its exceptional abort still consumes every remaining gas unit.
    msg.gas().use(static_cast<uint256_t>(msg.gas()));
    throw ContractValidationFailure{};
  }

  // Checked proportional code-deposit gas (200 per deployed byte), distinct
  // from and in addition to the fixed host creation surcharge.
  msg.gas().use(uint256_t(code.size()) * uint256_t(200));

  // A successful constructor may return no runtime bytes. The prepared
  // nonce-1 account is still present and keeps its endowment, but publishing
  // an EVM type with null/empty code would fail State's snapshot loader's
  // account sanity check. Empty code has no cache entry or executable route.
  if (code.empty()) {
    checkpoint.commit();
    return;
  }

  auto codeHash = Utils::sha3(code);
  auto contract = context.checkEVMContract(codeHash, code);
  if (contract == nullptr) {
    throw DynamicException("EVMContractExecutor: failed to store contract");
  }
  auto account = context.createAccount(contractAddress);
  // Preparation set nonce 1 before initcode. A constructor may CREATE a
  // child and advance this account further; publication must preserve it.
  account.setCode(contract, codeHash);
  account.setContractType(ContractType::EVM);
  context.notifyNewContract(contractAddress, nullptr);
  checkpoint.commit();
}

int32_t EvmContractExecutor::enterEvmFrameDepth() noexcept {
  const int32_t sharedDepth = context_.messageFrameDepth();
  if (sharedDepth != 0) return sharedDepth;
  return static_cast<int32_t>(++depth_);
}

Bytes EvmContractExecutor::execute(EncodedCallMessage& msg) {
  // msg.gas().use(EVM_CONTRACT_CALL_COST); When executing a EVM contract
  // We let the VM handle the gas usage
  auto depthGuard = transactional::copy(depth_); // TODO: checkpoint (and deprecate copy)
  const Bytes output = executeEvmcMessage(this->vm_, &this->get_interface(), this->to_context(),
    makeEvmcMessage(msg, enterEvmFrameDepth(), context_.isReadOnly()), msg.gas(), context_.getAccount(msg.to()).getCode());

  return output;
}

Bytes EvmContractExecutor::execute(EncodedStaticCallMessage& msg) {
  ExecutionContext::ReadOnlyFrame readOnlyFrame(context_, true);
  // msg.gas().use(EVM_CONTRACT_CALL_COST); When executing a EVM contract
  // We let the VM handle the gas usage
  View<Bytes> code = context_.getAccount(msg.to()).getCode();

  auto depthGuard = transactional::copy(depth_);
  return executeEvmcMessage(this->vm_, &this->get_interface(), this->to_context(),
    makeEvmcMessage(msg, enterEvmFrameDepth(), context_.isReadOnly()), msg.gas(), code);
}

Bytes EvmContractExecutor::execute(EncodedDelegateCallMessage& msg) {
  if (PrecompiledContractExecutor::usesOsaka(context_.getBlockNumber()) &&
      PrecompiledContractExecutor::isOsakaPrecompile(msg.codeAddress())) {
    return PrecompiledContractExecutor::executeOsaka(msg.codeAddress(), msg.input(), msg.gas());
  }
  // msg.gas().use(EVM_CONTRACT_CALL_COST); When executing a EVM contract
  // We let the VM handle the gas usage
  auto depthGuard = transactional::copy(depth_);
  const Bytes output = executeEvmcMessage(this->vm_, &this->get_interface(), this->to_context(),
    makeEvmcMessage(msg, enterEvmFrameDepth(), context_.isReadOnly()), msg.gas(), context_.getAccount(msg.codeAddress()).getCode());

  return output;
}

Bytes EvmContractExecutor::execute(EncodedCallCodeMessage& msg) {
  if (PrecompiledContractExecutor::usesOsaka(context_.getBlockNumber()) &&
      PrecompiledContractExecutor::isOsakaPrecompile(msg.codeAddress())) {
    return PrecompiledContractExecutor::executeOsaka(msg.codeAddress(), msg.input(), msg.gas());
  }
  // CALLCODE runs the code at codeAddress() in the recipient's (to()) storage,
  // balance and address context. The value is passed to the frame but no
  // balance transfer happens: sender and recipient are the same account.
  auto depthGuard = transactional::copy(depth_);
  // Standard precompiles are selected by the independent code address, never
  // by the recipient. The recipient account is untouched: no transfer, nonce,
  // code or storage mutation. Direct executor use has no externally seeded
  // generator, so the custom randomness precompile uses a deterministic seed
  // here; dispatcher-owned execution keeps its own generator and is unaffected.
  if (PrecompiledContractExecutor precompiles{RandomGen(Hash{}), context_.getBlockNumber()};
      precompiles.isPrecompiled(msg.codeAddress())) {
    return precompiles.execute(msg);
  }

  // Native code is never entered for CALLCODE. Refuse before any native or
  // recipient effect so the failure is deterministic and repeatable.
  if (context_.getAccount(msg.codeAddress()).getContractType() == ContractType::CPP) {
    throw DynamicException("Callcode not supported for C++ contracts");
  }

  const Bytes output = executeEvmcMessage(this->vm_, &this->get_interface(), this->to_context(),
    makeEvmcMessage(msg, enterEvmFrameDepth(), context_.isReadOnly()), msg.gas(), context_.getAccount(msg.codeAddress()).getCode());

  return output;
}

Address EvmContractExecutor::execute(EncodedCreateMessage& msg) {
  context_.requireMutable();
  msg.gas().use(EVM_CONTRACT_CREATION_COST);
  auto depthGuard = transactional::copy(depth_);
  const auto vmAddress = std::exchange(pendingCreateAddress_, std::nullopt);
  const Address contractAddress = vmAddress ? *vmAddress :
    generateContractAddress(context_.getAccount(msg.from()).getNonce(), msg.from());
  // EIP-2929: a top-level creation has no VM caller, so its created address is
  // marked here. A host-reached creation was already marked by call(), before
  // the child checkpoint, so a failed initcode or collision keeps it warm.
  if (!vmAddress) context_.warmAccount(contractAddress);
  if (context_.inspectCreationDestination(contractAddress).collision()) {
    msg.gas().use(static_cast<uint256_t>(msg.gas()));
    throw ContractCollisionFailure{};
  }
  createContractImpl(msg, context_, contractAddress, vm_, *this, enterEvmFrameDepth());
  return contractAddress;
}

Address EvmContractExecutor::execute(EncodedSaltCreateMessage& msg) {
  context_.requireMutable();
  msg.gas().use(EVM_CONTRACT_CREATION_COST);
  auto depthGuard = transactional::copy(depth_);
  // CREATE2 is nonce-independent for its address but still advances the
  // creator exactly once; call() already performed that host-reached bump.
  // A direct top-level execution must not double State's sender settlement.
  const auto vmAddress = std::exchange(pendingCreateAddress_, std::nullopt);
  const Address contractAddress = vmAddress ? *vmAddress :
    generateContractAddress(msg.from(), msg.salt(), msg.code());
  // EIP-2929: a top-level creation has no VM caller, so its created address is
  // marked here. A host-reached creation was already marked by call(), before
  // the child checkpoint, so a failed initcode or collision keeps it warm.
  if (!vmAddress) context_.warmAccount(contractAddress);
  if (context_.inspectCreationDestination(contractAddress).collision()) {
    msg.gas().use(static_cast<uint256_t>(msg.gas()));
    throw ContractCollisionFailure{};
  }
  createContractImpl(msg, context_, contractAddress, vm_, *this, enterEvmFrameDepth());
  return contractAddress;
}

bool EvmContractExecutor::account_exists(const evmc::address& addr) const noexcept {
  return context_.accountExists(addr);
}

evmc::bytes32 EvmContractExecutor::get_storage(const evmc::address& addr, const evmc::bytes32& key) const noexcept {
  return bytes::cast<evmc::bytes32>(context_.retrieve(addr, key));
}

evmc_storage_status EvmContractExecutor::set_storage(const evmc::address& addr, const evmc::bytes32& key, const evmc::bytes32& value) noexcept {
  if (context_.isReadOnly()) {
    latchStaticViolation();
    return EVMC_STORAGE_ASSIGNED;
  }
  try {
    return static_cast<evmc_storage_status>(context_.storeStorage(addr, key, value));
  } catch (...) {
    // The context captures the original and installs the undo record before
    // mutating, so a failure here leaves the previous word intact. Latch a
    // native whole-body fault instead of reporting a successful SSTORE across
    // the nonthrowing C ABI.
    context_.latchStorageFault();
    return EVMC_STORAGE_ASSIGNED;
  }
}

evmc::uint256be EvmContractExecutor::get_balance(const evmc::address& addr) const noexcept {
  try {
    return EVMCConv::uint256ToEvmcUint256(context_.getAccount(addr).getBalance());
  } catch (const std::exception&) {
    return evmc::uint256be{};
  }
}

uint64_t EvmContractExecutor::get_nonce(const evmc::address& addr) const noexcept {
  try {
    const uint64_t nonce = context_.getAccount(addr).getNonce();
    if (nonce == std::numeric_limits<uint64_t>::max() &&
        context_.getBlockNumber() <= ContractActivation::lastLegacyHeight) {
      // The pinned Prague VM uses this callback for CREATE and CREATE2. Pass
      // its light-failure check so call() can reject the actual terminal
      // nonce and consume the forwarded gas as the legacy VM did. The
      // intervening access_account callback does not mutate account state.
      return nonce - 1;
    }
    return nonce;
  } catch (...) {
    bodyAbort_ = true;
    return std::numeric_limits<uint64_t>::max();
  }
}

size_t EvmContractExecutor::get_code_size(const evmc::address& addr) const noexcept {
  try {
    return codeIdentity(addr).size();
  } catch (const std::exception&) {
    return 0;
  }
}

evmc::bytes32 EvmContractExecutor::get_code_hash(const evmc::address& addr) const noexcept {
  try {
    return bytes::cast<evmc::bytes32>(codeIdentity(addr).hash());
  } catch (const std::exception&) {
    return evmc::bytes32{};
  }
}

size_t EvmContractExecutor::copy_code(const evmc::address& addr, size_t code_offset, uint8_t* buffer_data, size_t buffer_size) const noexcept {
  try {
    return codeIdentity(addr).copy(code_offset, buffer_data, buffer_size);
  } catch (const std::exception&) {
    return 0;
  }
}

AccountCodeIdentity EvmContractExecutor::codeIdentity(const evmc::address& addr) const {
  const auto exists = context_.accountExists(addr);
  const auto account = context_.getAccount(addr);
  const BaseContract* native = nullptr;
  if (exists && account.getContractType() == ContractType::CPP) {
    native = &context_.getContract(addr);
  }
  return AccountCodeIdentity(account, exists, native);
}

bool EvmContractExecutor::selfdestruct(const evmc::address& addr, const evmc::address& beneficiary) noexcept {
  if (context_.isReadOnly()) {
    latchStaticViolation();
    return false;
  }
  try {
    // EVMC's bool reports first registration, independently of opcode success.
    return context_.selfdestructEvmAccount(addr, beneficiary);
  } catch (...) {
    selfdestructFault_ = true;
    latchBodyAbort();
    return false;
  }
}

evmc_tx_context EvmContractExecutor::get_tx_context() const noexcept {
  // TIMESTAMP is the native BDK block time in microseconds, at every height.
  // Deployed contracts and the native DEX deadline use this
  // unit. Only the eth_getBlock RPC view converts to seconds.
  return evmc_tx_context{
    .tx_gas_price = EVMCConv::uint256ToEvmcUint256(context_.getTxGasPrice()),
    .tx_origin = bytes::cast<evmc_address>(context_.getTxOrigin()),
    .block_coinbase = bytes::cast<evmc_address>(context_.getBlockCoinbase()),
    .block_number = context_.getBlockNumber(),
    .block_timestamp = context_.getBlockTimestamp(),
    .block_gas_limit = context_.getBlockGasLimit(),
    .block_prev_randao = {},
    .chain_id = EVMCConv::uint256ToEvmcUint256(context_.getChainId()),
    .block_base_fee = EVMCConv::uint256ToEvmcUint256(FeeProfile::price),
    .blob_base_fee = {},
    .blob_hashes = nullptr,
    .blob_hashes_count = 0,
    .block_slot_number = 0
  };
}

evmc::bytes32 EvmContractExecutor::get_block_hash(int64_t number) const noexcept {
  return bytes::cast<evmc::bytes32>(context_.getAncestorBlockHash(number));
}

void EvmContractExecutor::emit_log(const evmc::address& addr, const uint8_t* data, size_t dataSize, const evmc::bytes32 topics[], size_t topicsCount) noexcept {
  if (context_.isReadOnly()) {
    latchStaticViolation();
    return;
  }
  try {
    // We need the following arguments to build a event:
    // (std::string) name The event's name.
    // (uint64_t) logIndex The event's position on the block.
    // (Hash) txHash The hash of the transaction that emitted the event.
    // (uint64_t) txIndex The position of the transaction in the block.
    // (Hash) blockHash The hash of the block that emitted the event.
    // (uint64_t) blockIndex The height of the block.
    // (Address) address The address that emitted the event.
    // (Bytes) data The event's arguments.
    // (std::vector<Hash>) topics The event's indexed arguments.
    // (bool) anonymous Whether the event is anonymous or not.
    std::vector<Hash> topicsVec;
    topicsVec.reserve(topicsCount);
    for (uint64_t i = 0; i < topicsCount; i++) {
      topicsVec.emplace_back(topics[i]);
    }

    context_.addEvent(addr, View<Bytes>(data, dataSize), std::move(topicsVec));

  } catch (...) {
    latchStaticViolation();
  }
}

// EIP-2929 from the first height after activation; earlier heights keep the
// historical always-warm price. The VM asks in the caller's frame, before the
// child frame's checkpoint, so a failed child leaves its own address warm while
// a failed caller makes it cold again. The answer cannot throw through EVMC: an
// allocation failure is latched and fails the whole transaction body.
evmc_access_status EvmContractExecutor::access_account(const evmc::address& addr) noexcept {
  try {
    if (!context_.usesAccessSets()) return EVMC_ACCESS_WARM;
    const View<Address> address(addr);
    const PrecompiledContractExecutor precompiles{RandomGen(Hash{}), context_.getBlockNumber()};
    if (PrecompiledContractExecutor::isOsakaPrecompile(address) || precompiles.isPrecompiled(address)) {
      return EVMC_ACCESS_WARM;
    }
    return context_.warmAccount(address) ? EVMC_ACCESS_COLD : EVMC_ACCESS_WARM;
  } catch (...) {
    context_.latchStorageFault();
    return EVMC_ACCESS_COLD;
  }
}

evmc_access_status EvmContractExecutor::access_storage(const evmc::address& addr, const evmc::bytes32& key) noexcept {
  try {
    return context_.warmStorage(addr, key) ? EVMC_ACCESS_COLD : EVMC_ACCESS_WARM;
  } catch (...) {
    context_.latchStorageFault();
    return EVMC_ACCESS_COLD;
  }
}

evmc::bytes32 EvmContractExecutor::get_transient_storage(const evmc::address &addr, const evmc::bytes32 &key) const noexcept {
  try {
    return bytes::cast<evmc::bytes32>(context_.retrieveTransient(addr, key));
  } catch (...) {
    // The EVMC ABI cannot throw, so report a zero word here but latch a native
    // fault; executeEvmcMessage turns it into a whole-body failure, so an
    // internal retrieval error can never masquerade as a successful TLOAD(0).
    context_.latchTransientFault();
    return evmc::bytes32{};
  }
}

void EvmContractExecutor::set_transient_storage(const evmc::address &addr, const evmc::bytes32 &key, const evmc::bytes32 &value) noexcept {
  if (context_.isReadOnly()) {
    latchStaticViolation();
    return;
  }
  try {
    context_.storeTransient(addr, key, value);
  } catch (...) {
    // The context installs the undo record before mutating, so a failure here
    // leaves the previous word intact. Latch a native whole-body fault instead
    // of reporting a successful TSTORE across the nonthrowing C ABI.
    context_.latchTransientFault();
  }
}

evmc::Result EvmContractExecutor::call(const evmc_message& msg) noexcept {
  try {
  if (msg.state_gas != 0) {
    // The selected Prague revision has no state-gas budget.
    return evmc::Result(EVMC_FAILURE, evmc::StateGas{.left = msg.state_gas});
  }
  MixedScopeFrame mixedScope(*this);
  ExecutionContext::ReadOnlyFrame readOnlyFrame(context_, (msg.flags & EVMC_STATIC) != 0);
  // Reject kinds without a supported message mapping before constructing a
  // message or invoking the handler. EVMC_FAILURE consumes the supplied gas.
  // The kind is copied into its underlying integer first: an EVMC host may be
  // handed any 32-bit value, and loading one outside the enumeration's value
  // range as evmc_call_kind is undefined behaviour. Every later msg.kind read
  // in this function is reached only after this switch accepted the value.
  using RawCallKind = std::underlying_type_t<evmc_call_kind>;
  RawCallKind rawKind;
  static_assert(sizeof(rawKind) == sizeof(msg.kind));
  std::memcpy(&rawKind, &msg.kind, sizeof(rawKind));
  switch (rawKind) {
    case static_cast<RawCallKind>(EVMC_DELEGATECALL):
    case static_cast<RawCallKind>(EVMC_CALLCODE):
    case static_cast<RawCallKind>(EVMC_CALL):
    case static_cast<RawCallKind>(EVMC_CREATE):
    case static_cast<RawCallKind>(EVMC_CREATE2):
      break;
    default:
      return evmc::Result(EVMC_FAILURE);
  }

  // CREATE is prohibited in a static frame before any creator-nonce attempt.
  // This is an ordinary EVM static-mode rejection, not a native journal fault
  // that poisons the enclosing transaction body.
  if ((msg.kind == EVMC_CREATE || msg.kind == EVMC_CREATE2) && context_.isReadOnly()) {
    return evmc::Result(EVMC_STATIC_MODE_VIOLATION);
  }

  if (context_.messageFrameLimitReached()) {
    // Prague normally rejects this before the callback. Keep the same failed
    // call and unused gas if the host receives it. Check before CREATE can
    // advance its sender nonce or any dispatcher frame can transfer value.
    return evmc::Result(EVMC_REVERT, msg.gas, 0);
  }

  Gas gas(msg.gas);
  const uint256_t value = EVMCConv::evmcUint256ToUint256(msg.value);

  // Every EVMC child frame owns a checkpoint over the shared transaction
  // journal, exactly like a nested MessageDispatcher message. A successful
  // frame commits so its writes remain revertible by the enclosing frame; any
  // failed frame (revert, out of gas, native fault) restores every journaled
  // mutation - transient words included - before evmone observes the result.
  // This boundary is required because a host may be driven without the
  // dispatcher (direct executor use), while production frames get the same
  // ordering through the nested dispatcher checkpoint.
  // Host-reached CREATE/CREATE2 advance the contract creator exactly once
  // before destination admission and initcode. This transition is outside the
  // child frame checkpoint below, so a caught child failure consumes it, but
  // it remains inside the enclosing journal so an enclosing/root failure
  // removes it. Direct top-level execution never enters this path and must not
  // double State's separate sender settlement.
  if (msg.kind == EVMC_CREATE || msg.kind == EVMC_CREATE2) {
    try {
      const Address creator(msg.sender);
      const uint64_t creatorNonce = context_.getAccount(creator).getNonce();
      // A terminal nonce cannot be advanced. Reject it before creating an
      // absent creator account or touching the destination.
      if (creatorNonce == std::numeric_limits<uint64_t>::max()) {
        return evmc::Result(EVMC_FAILURE);
      }
      // Keep the bump outside the child frame checkpoint, but make its own
      // account insertion and nonce journal atomic if either step throws.
      auto nonceCheckpoint = context_.checkpoint();
      context_.createAccount(creator).setNonce(creatorNonce + 1);
      nonceCheckpoint.commit();
      // EIP-2929: the created address is warm from here on, also when the
      // initcode reverts, runs out of gas or collides. Mark it outside the
      // child checkpoint below, as geth does before its snapshot; only a
      // failure of the enclosing frame makes it cold again.
      context_.warmAccount(Address(msg.recipient));
      pendingCreateAddress_ = Address(msg.recipient);
    } catch (...) {
      // Journal/allocation faults are native failures. The child result cannot
      // throw through EVMC, but its enclosing body must not catch and commit.
      latchBodyAbort();
      return evmc::Result(EVMC_FAILURE);
    }
  }
  auto checkpoint = context_.checkpoint();
  // The account whose code this EVMC frame dispatches to. CALL/STATICCALL run
  // the recipient's code; DELEGATECALL/CALLCODE run codeAddress(). CREATE and
  // CREATE2 do not dispatch to an existing account, so they never count here.
  const bool nativeCandidate =
    msg.kind == EVMC_CALL || msg.kind == EVMC_DELEGATECALL || msg.kind == EVMC_CALLCODE;
  const Address codeTarget = (msg.kind == EVMC_DELEGATECALL || msg.kind == EVMC_CALLCODE)
    ? Address(msg.code_address) : Address(msg.recipient);
  evmc::Result result = [&] () -> evmc::Result {
    const auto process = [&] (auto& msg) -> evmc::Result {
      try {
        [[maybe_unused]] const auto output = messageHandler_.onMessage(msg);

        // Advance the monotonic native-participation counter only after native
        // code actually returned successfully. Precompiles and pure EVM targets
        // never match, so their ordinary reverts stay catchable by the caller.
        if (nativeCandidate && context_.getAccount(codeTarget).getContractType() == ContractType::CPP) {
          noteNativeParticipation();
        }

        // Child callbacks expose zero refund under the same permanent BDK
        // gross-only rule, for EVM, native and precompile execution alike.
        if constexpr (concepts::CreateMessage<decltype(msg)>) {
          return evmc::Result(EVMC_SUCCESS, int64_t(gas), 0);
        } else {
          return evmc::Result(EVMC_SUCCESS, int64_t(gas), 0, output.data(), output.size());
        }
      } catch (const OutOfGas&) {
        // TODO: ExecutionReverted exception is important
        return evmc::Result(EVMC_OUT_OF_GAS);
      } catch (const PrecompileFailure&) {
        return evmc::Result(EVMC_PRECOMPILE_FAILURE);
      } catch (const ContractValidationFailure&) {
        return evmc::Result(EVMC_CONTRACT_VALIDATION_FAILURE);
      } catch (const ContractCollisionFailure&) {
        return evmc::Result(EVMC_INVALID_INSTRUCTION);
      } catch (const std::bad_alloc&) {
        // Allocation and journal failures are host faults, including during
        // destination preparation. They cannot become a catchable EVM REVERT
        // with remaining gas or let an enclosing body commit after the child
        // checkpoint has rolled back.
        latchBodyAbort();
        return evmc::Result(EVMC_FAILURE);
      } catch (const VMExecutionError& err) {
        if (!deepestError_) {
          // Make sure that if C++ throws VMExecutionError, we store it so if there is another EVM on top of this call
          // it can access the true deepest error.
          deepestError_ = std::make_unique<VMExecutionError>(err);
        }
        return evmc::Result(EVMC_REVERT, int64_t(gas), 0, err.data().data(), err.data().size());
      } catch (const std::exception& err) {
        Bytes output;
        if (err.what() != nullptr) {
          output = ABI::Encoder::encodeError(err.what()); // TODO: this may throw...
        }
        return evmc::Result(EVMC_REVERT, int64_t(gas), 0, output.data(), output.size());
      } catch (...) {
        // A non-std exception escaping a native body cannot cross this noexcept
        // EVMC callback. It must not be reported as accepted body success
        // either: latch the whole-body abort for native targets so the
        // enclosing host reverts instead of committing a partial body. Pure
        // EVM targets keep their ordinary failure handling and stay unlatched.
        bool nativeTarget = nativeCandidate;
        if (nativeTarget) {
          try {
            nativeTarget = context_.getAccount(codeTarget).getContractType() == ContractType::CPP;
          } catch (...) {
            // Fail closed: a target that cannot be read is not proven pure EVM.
            nativeTarget = true;
          }
        }
        if (nativeTarget) {
          latchBodyAbort();
        }
        return evmc::Result(EVMC_FAILURE);
      }
    };
    if (msg.kind == EVMC_DELEGATECALL) {
      EncodedDelegateCallMessage encodedMessage(msg.sender, msg.recipient, gas, value, View<Bytes>(msg.input_data, msg.input_size), msg.code_address);
      return process(encodedMessage);
    } else if (msg.kind == EVMC_CALLCODE) {
      EncodedCallCodeMessage encodedMessage(msg.sender, msg.recipient, gas, value, View<Bytes>(msg.input_data, msg.input_size), msg.code_address);
      return process(encodedMessage);
    } else if (msg.kind == EVMC_CALL && (msg.flags & EVMC_STATIC) != 0) {
      EncodedStaticCallMessage encodedMessage(msg.sender, msg.recipient, gas, View<Bytes>(msg.input_data, msg.input_size));
      return process(encodedMessage);
    } else if (msg.kind == EVMC_CALL) {
      EncodedCallMessage encodedMessage(msg.sender, msg.recipient, gas, value, View<Bytes>(msg.input_data, msg.input_size));
      return process(encodedMessage);
    } else if (msg.kind == EVMC_CREATE) {
      EncodedCreateMessage encodedMessage(msg.sender, gas, value, View<Bytes>(msg.input_data, msg.input_size));
      return process(encodedMessage);
    } else if (msg.kind == EVMC_CREATE2) {
      // The VM already resolved the salt into recipient. The placeholder is
      // unused because execute() consumes the pending VM address first.
      const Hash unusedSalt{};
      EncodedSaltCreateMessage encodedMessage(msg.sender, gas, value, View<Bytes>(msg.input_data, msg.input_size), unusedSalt);
      return process(encodedMessage);
    }

    return evmc::Result(EVMC_FAILURE);
  }();

  if (result.status_code == EVMC_SUCCESS) {
    mixedScope.commit();
    checkpoint.commit();
  } else {
    checkpoint.revert();
  }
  // The VM address belongs to this one host callback. In
  // particular, the fixed creation surcharge can run out of gas before
  // execute() consumes it; a later direct top-level creation must not reuse it.
  if (msg.kind == EVMC_CREATE || msg.kind == EVMC_CREATE2) {
    pendingCreateAddress_.reset();
  }
  return result;
  } catch (...) {
    // This EVMC callback is noexcept, including message construction and
    // failure encoding paths. An unexpected native fault must poison the
    // enclosing body, and no address hint may leak into a later creation.
    if (msg.kind == EVMC_CREATE || msg.kind == EVMC_CREATE2) {
      pendingCreateAddress_.reset();
    }
    latchBodyAbort();
    return evmc::Result(EVMC_FAILURE);
  }
}
