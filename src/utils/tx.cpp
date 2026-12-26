/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "tx.h"
#include "bytes/cast.h"
#include "contract/activation.h"
#include "dynamicexception.h"
#include "evmcconv.h"
#include <limits>

namespace {

struct RlpItem {
  View<Bytes> payload;
  bool isList;
};

// Every cursor operation checks its own remaining bytes before indexing or
// slicing. A child cursor can therefore never run past its declared list.
class RlpCursor {
  View<Bytes> bytes_;
  size_t offset_ = 0;

  size_t takeLength(size_t count) {
    if (count == 0 || count > sizeof(size_t) || count > bytes_.size() - offset_) {
      throw DynamicException("Invalid RLP length width");
    }
    if (bytes_[offset_] == 0) throw DynamicException("Noncanonical RLP length");
    size_t length = 0;
    for (size_t i = 0; i < count; ++i) {
      const auto digit = bytes_[offset_ + i];
      if (length > (std::numeric_limits<size_t>::max() - digit) / 256) {
        throw DynamicException("RLP length overflow");
      }
      length = length * 256 + digit;
    }
    offset_ += count;
    return length;
  }

  RlpItem takePayload(size_t length, bool isList) {
    if (length > bytes_.size() - offset_) throw DynamicException("Truncated RLP payload");
    const View<Bytes> payload = bytes_.subspan(offset_, length);
    offset_ += length;
    return {payload, isList};
  }

 public:
  explicit RlpCursor(View<Bytes> bytes) : bytes_(bytes) {}

  bool atEnd() const { return offset_ == bytes_.size(); }

  RlpItem read() {
    if (atEnd()) throw DynamicException("Missing RLP field");
    const uint8_t prefix = bytes_[offset_++];
    if (prefix < 0x80) return {bytes_.subspan(offset_ - 1, 1), false};
    if (prefix <= 0xb7) {
      const size_t length = prefix - 0x80;
      if (length == 1 && offset_ < bytes_.size() && bytes_[offset_] < 0x80) {
        throw DynamicException("Noncanonical RLP single byte");
      }
      return takePayload(length, false);
    }
    if (prefix <= 0xbf) {
      const size_t length = takeLength(prefix - 0xb7);
      if (length < 56) throw DynamicException("Noncanonical RLP long string");
      return takePayload(length, false);
    }
    if (prefix <= 0xf7) return takePayload(prefix - 0xc0, true);
    const size_t length = takeLength(prefix - 0xf7);
    if (length < 56) throw DynamicException("Noncanonical RLP long list");
    return takePayload(length, true);
  }
};

View<Bytes> stringField(RlpCursor& cursor) {
  const RlpItem item = cursor.read();
  if (item.isList) throw DynamicException("RLP field must be a string");
  return item.payload;
}

template<typename T>
T integerField(RlpCursor& cursor, size_t maxBytes) {
  const View<Bytes> payload = stringField(cursor);
  if (payload.size() > maxBytes) throw DynamicException("RLP integer is too wide");
  if (!payload.empty() && payload[0] == 0) throw DynamicException("Noncanonical RLP integer");
  return Utils::fromBigEndian<T>(payload);
}

size_t scalarRlpSize(const uint256_t& value) {
  return value < 0x80 ? 1 : 1 + Utils::bytesRequired(value);
}

// Finite resource limits for the canonical EIP-2930 access list.
constexpr size_t kMaxAccessListEntries = 1024;
constexpr size_t kMaxStorageKeysPerEntry = 4096;

std::vector<AccessListEntry> parseAccessList(View<Bytes> payload) {
  std::vector<AccessListEntry> entries;
  RlpCursor list(payload);
  while (!list.atEnd()) {
    if (entries.size() >= kMaxAccessListEntries) {
      throw DynamicException("Access list has too many entries");
    }
    const RlpItem entry = list.read();
    if (!entry.isList) throw DynamicException("Access list entry is not a list");
    RlpCursor entryFields(entry.payload);
    const RlpItem address = entryFields.read();
    if (address.isList) throw DynamicException("Access list address is not a string");
    if (address.payload.size() != 20) throw DynamicException("Access list address is not 20 bytes");
    const RlpItem keys = entryFields.read();
    if (!keys.isList) throw DynamicException("Access list storage keys is not a list");
    if (!entryFields.atEnd()) throw DynamicException("Access list entry has extra fields");
    AccessListEntry out;
    out.address = Address(address.payload);
    RlpCursor keyCursor(keys.payload);
    while (!keyCursor.atEnd()) {
      if (out.storageKeys.size() >= kMaxStorageKeysPerEntry) {
        throw DynamicException("Access list entry has too many storage keys");
      }
      const RlpItem key = keyCursor.read();
      if (key.isList) throw DynamicException("Access list storage key is not a string");
      if (key.payload.size() != 32) throw DynamicException("Access list storage key is not 32 bytes");
      out.storageKeys.emplace_back(key.payload.begin(), key.payload.end());
    }
    entries.push_back(std::move(out));
  }
  return entries;
}

size_t rlpListSize(size_t payloadSize) {
  return payloadSize <= 55 ? 1 + payloadSize
                           : 1 + Utils::bytesRequired(payloadSize) + payloadSize;
}

size_t accessListPayloadSize(const std::vector<AccessListEntry>& entries) {
  size_t total = 0;
  for (const AccessListEntry& entry : entries) {
    const size_t keysPayload = entry.storageKeys.size() * 33;
    const size_t entryPayload = 21 + rlpListSize(keysPayload);
    total += rlpListSize(entryPayload);
  }
  return total;
}

size_t accessListRlpSize(const std::vector<AccessListEntry>& entries) {
  return rlpListSize(accessListPayloadSize(entries));
}

void appendListHeader(Bytes& ret, size_t payloadSize) {
  if (payloadSize <= 55) {
    ret.insert(ret.end(), char(0xc0 + payloadSize));
  } else {
    const Bytes lengthBytes = Utils::uintToBytes(payloadSize);
    ret.insert(ret.end(), char(0xf7 + lengthBytes.size()));
    Utils::appendBytes(ret, lengthBytes);
  }
}

void appendAccessList(Bytes& ret, const std::vector<AccessListEntry>& entries) {
  appendListHeader(ret, accessListPayloadSize(entries));
  for (const AccessListEntry& entry : entries) {
    const size_t keysPayload = entry.storageKeys.size() * 33;
    appendListHeader(ret, 21 + rlpListSize(keysPayload));
    ret.insert(ret.end(), 0x94);
    Utils::appendBytes(ret, entry.address);
    appendListHeader(ret, keysPayload);
    for (const Bytes& key : entry.storageKeys) {
      ret.insert(ret.end(), 0xa0);
      Utils::appendBytes(ret, key);
    }
  }
}

} // namespace

TxBlock::TxBlock(const View<Bytes> bytes, const uint64_t& requiredChainId, bool verifySig) {
  if (bytes.empty() || bytes[0] != 0x02) throw DynamicException("Tx is not type 2");
  RlpCursor envelope(bytes.subspan(1));
  const RlpItem list = envelope.read();
  if (!list.isList || !envelope.atEnd()) throw DynamicException("Tx is not one complete RLP list");
  RlpCursor fields(list.payload);

  this->chainId_ = integerField<uint64_t>(fields, 8);
  // The canonical parsed transaction domain must match the configured chain ID
  // before any field, sender, hash or cache/index/persistence state is produced.
  if (this->chainId_ != requiredChainId) {
    throw DynamicException("TxBlock(): chainId_ " + std::to_string(this->chainId_) + " != " + std::to_string(requiredChainId));
  }
  this->nonce_ = integerField<uint256_t>(fields, 32);
  this->maxPriorityFeePerGas_ = integerField<uint256_t>(fields, 32);
  this->maxFeePerGas_ = integerField<uint256_t>(fields, 32);
  this->gasLimit_ = integerField<uint256_t>(fields, 32);
  const View<Bytes> to = stringField(fields);
  this->toPresent_ = !to.empty();
  if (this->toPresent_) {
    if (to.size() != 20) throw DynamicException("Receiver address is not 20 bytes");
    this->to_ = Address(to);
  } else {
    this->to_ = Address();
  }
  this->value_ = integerField<uint256_t>(fields, 32);
  const View<Bytes> data = stringField(fields);
  this->data_.assign(data.begin(), data.end());
  const RlpItem accessList = fields.read();
  if (!accessList.isList) throw DynamicException("Access list is not a list");
  this->accessList_ = parseAccessList(accessList.payload);
  this->v_ = integerField<uint8_t>(fields, 1);
  if (this->v_ > 1) throw DynamicException("V is not 0 or 1");
  this->r_ = integerField<uint256_t>(fields, 32);
  this->s_ = integerField<uint256_t>(fields, 32);
  if (!fields.atEnd()) throw DynamicException("Tx has extra RLP fields");

  // Scalar range checks are required before recovery in either mode. Recovery
  // still runs in both modes, as it did before this parser change.
  (void)verifySig;
  if (!Secp256k1::verifySig(this->r_, this->s_, this->v_)) {
    throw DynamicException("Invalid tx signature - doesn't fit elliptic curve verification");
  }

  // Reconstruct transaction sender address
  Signature sig = Secp256k1::makeSig(this->r_, this->s_, this->v_);
  Hash msgHash = Utils::sha3(this->rlpSerializeInternal(false)); // Do not include signature in hash
  UPubKey key = Secp256k1::recover(sig, msgHash);
  if (!key) {
    throw DynamicException("Invalid tx signature - cannot recover public key");
  }
  this->from_ = Secp256k1::toAddress(key);
  this->hash_ = Utils::sha3(bytes);
}

uint64_t TxBlock::peekChainId(const View<Bytes> bytes) {
  if (bytes.empty() || bytes[0] != 0x02) throw DynamicException("Tx is not type 2");
  RlpCursor envelope(bytes.subspan(1));
  const RlpItem list = envelope.read();
  if (!list.isList || !envelope.atEnd()) throw DynamicException("Tx is not one complete RLP list");
  RlpCursor fields(list.payload);
  return integerField<uint64_t>(fields, 8);
}

TxBlock::TxBlock(
  const Address& to, const Address& from, const Bytes& data,
  const uint64_t& chainId, const uint256_t& nonce, const uint256_t& value,
  const uint256_t& maxPriorityFeePerGas, const uint256_t& maxFeePerGas, const uint256_t& gasLimit, const PrivKey& privKey
) : TxBlock(
  (to == Address()) ? std::optional<Address>() : std::optional<Address>(to),
  from, data, chainId, nonce, value, maxPriorityFeePerGas, maxFeePerGas, gasLimit, privKey
) {}

TxBlock::TxBlock(
  const std::optional<Address>& to, const Address& from, const Bytes& data,
  const uint64_t& chainId, const uint256_t& nonce, const uint256_t& value,
  const uint256_t& maxPriorityFeePerGas, const uint256_t& maxFeePerGas, const uint256_t& gasLimit, const PrivKey& privKey,
  const std::vector<AccessListEntry>& accessList
) : to_(to.value_or(Address())), toPresent_(to.has_value()), from_(from), data_(data),
  chainId_(chainId), nonce_(nonce),
  value_(value), maxPriorityFeePerGas_(maxPriorityFeePerGas), maxFeePerGas_(maxFeePerGas), gasLimit_(gasLimit),
  accessList_(accessList)
{
  UPubKey pubKey = Secp256k1::toUPub(privKey);
  if (Address add = Secp256k1::toAddress(pubKey); add != this->from_) {
    throw DynamicException("Private key does not match sender address (from)");
  }

  Hash msgHash = Utils::sha3(this->rlpSerializeInternal(false)); // Do not include signature
  Signature sig = Secp256k1::sign(msgHash, privKey);
  this->r_ = UintConv::bytesToUint256(sig.view(0, 32));
  this->s_ = UintConv::bytesToUint256(sig.view(32,32));
  this->v_ = sig[64];

  if (pubKey != Secp256k1::recover(sig, msgHash)) {
    throw DynamicException("Invalid tx signature - derived key doesn't match public key");
  }
  if (!Secp256k1::verifySig(this->r_, this->s_, this->v_)) {
    throw DynamicException("Invalid tx signature - doesn't fit elliptic curve verification");
  }
  this->hash_ = Utils::sha3(this->rlpSerializeInternal(true)); // Include signature
}

uint64_t TxBlock::rlpSize() const {
  uint64_t total_size = 0;
  uint64_t reqBytesChainId = Utils::bytesRequired(this->chainId_);
  uint64_t reqBytesNonce = Utils::bytesRequired(this->nonce_);
  uint64_t reqBytesMaxPriorityFeePerGas = Utils::bytesRequired(this->maxPriorityFeePerGas_);
  uint64_t reqBytesMaxFeePerGas = Utils::bytesRequired(this->maxFeePerGas_);
  uint64_t reqBytesGasLimit = Utils::bytesRequired(this->gasLimit_);
  uint64_t reqBytesValue = Utils::bytesRequired(this->value_);
  uint64_t reqBytesData = this->data_.size();

  // Calculate total sizes
  total_size += (this->chainId_ < 0x80) ? 1 : 1 + reqBytesChainId;
  total_size += (this->nonce_ < 0x80) ? 1 : 1 + reqBytesNonce;
  total_size += (this->maxPriorityFeePerGas_ < 0x80) ? 1 : 1 + reqBytesMaxPriorityFeePerGas;
  total_size += (this->maxFeePerGas_ < 0x80) ? 1 : 1 + reqBytesMaxFeePerGas;
  total_size += (this->gasLimit_ < 0x80) ? 1 : 1 + reqBytesGasLimit;
  total_size += this->toPresent_ ? 1 + 20 : 1;
  total_size += (this->value_ < 0x80) ? 1 : 1 + reqBytesValue;
  total_size += accessListRlpSize(this->accessList_);

  if (this->data_.empty() || (this->data_.size() == 1 && this->data_[0] < 0x80)) {
    total_size += 1;
  } else if (reqBytesData <= 55) {
    total_size += 1 + reqBytesData;
  } else {
    total_size += 1 + Utils::bytesRequired(reqBytesData) + reqBytesData;
  }

  total_size += 1; // V
  total_size += scalarRlpSize(this->r_);
  total_size += scalarRlpSize(this->s_);
  return total_size;
}

Bytes TxBlock::rlpSerializeInternal(bool includeSig) const {
  Bytes ret = { 0x02 };
  uint64_t total_size = 0;
  uint64_t reqBytesChainId = Utils::bytesRequired(this->chainId_);
  uint64_t reqBytesNonce = Utils::bytesRequired(this->nonce_);
  uint64_t reqBytesMaxPriorityFeePerGas = Utils::bytesRequired(this->maxPriorityFeePerGas_);
  uint64_t reqBytesMaxFeePerGas = Utils::bytesRequired(this->maxFeePerGas_);
  uint64_t reqBytesGasLimit = Utils::bytesRequired(this->gasLimit_);
  uint64_t reqBytesValue = Utils::bytesRequired(this->value_);
  uint64_t reqBytesData = this->data_.size();
  uint64_t reqBytesR = Utils::bytesRequired(this->r_);
  uint64_t reqBytesS = Utils::bytesRequired(this->s_);

  // Calculate total sizes
  total_size += (this->chainId_ < 0x80) ? 1 : 1 + reqBytesChainId;
  total_size += (this->nonce_ < 0x80) ? 1 : 1 + reqBytesNonce;
  total_size += (this->maxPriorityFeePerGas_ < 0x80) ? 1 : 1 + reqBytesMaxPriorityFeePerGas;
  total_size += (this->maxFeePerGas_ < 0x80) ? 1 : 1 + reqBytesMaxFeePerGas;
  total_size += (this->gasLimit_ < 0x80) ? 1 : 1 + reqBytesGasLimit;
  total_size += this->toPresent_ ? 1 + 20 : 1;
  total_size += (this->value_ < 0x80) ? 1 : 1 + reqBytesValue;
  total_size += accessListRlpSize(this->accessList_);

  if (this->data_.empty() || (this->data_.size() == 1 && this->data_[0] < 0x80)) {
    total_size += 1;
  } else if (reqBytesData <= 55) {
    total_size += 1 + reqBytesData;
  } else {
    total_size += 1 + Utils::bytesRequired(reqBytesData) + reqBytesData;
  }

  if (includeSig) {
    total_size += 1; // V
    total_size += scalarRlpSize(this->r_);
    total_size += scalarRlpSize(this->s_);
  }

  // Serialize everything, in order: total size, chainId, nonce, maxPriorityFeePerGas,
  // maxFeePerGas, gasLimit, to, value, data, access list, v/r/s
  if (total_size <= 55) {
    ret.reserve(total_size + 1);
    ret.insert(ret.end(), char(total_size + 0xc0));
  } else {
    uint64_t sizeBytes = Utils::bytesRequired(total_size);
    ret.reserve(total_size + sizeBytes + 1);
    ret.insert(ret.end(), char(sizeBytes + 0xf7));
    Utils::appendBytes(ret, Utils::uintToBytes(total_size));
  }

  this->serializeChainId(ret, reqBytesChainId);
  this->serializeNonce(ret, reqBytesNonce);
  this->serializeMaxPriorityFeePerGas(ret, reqBytesMaxPriorityFeePerGas);
  this->serializeMaxFeePerGas(ret, reqBytesMaxFeePerGas);
  this->serializeGasLimit(ret, reqBytesGasLimit);
  this->serializeTo(ret);
  this->serializeValue(ret, reqBytesValue);
  this->serializeData(ret, reqBytesData);
  appendAccessList(ret, this->accessList_);
  if (includeSig) this->serializeVRS(ret, reqBytesR, reqBytesS);

  return ret;
}

void TxBlock::serializeChainId(Bytes& ret, const uint64_t& reqBytes) const {
  if (this->chainId_ == 0) {
    ret.insert(ret.end(), 0x80);
  } else if (this->chainId_ < 0x80) {
    ret.insert(ret.end(), char(this->chainId_));
  } else {
    ret.insert(ret.end(), char(reqBytes + 0x80));
    Utils::appendBytes(ret, Utils::uintToBytes(this->chainId_));
  }
}

void TxBlock::serializeNonce(Bytes& ret, const uint64_t& reqBytes) const {
  if (this->nonce_ == 0) {
    ret.insert(ret.end(), 0x80);
  } else if (this->nonce_ < 0x80) {
    ret.insert(ret.end(), char(this->nonce_));
  } else {
    ret.insert(ret.end(), char(reqBytes + 0x80));
    Utils::appendBytes(ret, Utils::uintToBytes(this->nonce_));
  }
}

void TxBlock::serializeMaxPriorityFeePerGas(Bytes& ret, const uint64_t& reqBytes) const {
  if (this->maxPriorityFeePerGas_ == 0) {
    ret.insert(ret.end(), 0x80);
  } else if (this->maxPriorityFeePerGas_ < 0x80) {
    ret.insert(ret.end(), char(this->maxPriorityFeePerGas_));
  } else {
    ret.insert(ret.end(), char(reqBytes + 0x80));
    Utils::appendBytes(ret, Utils::uintToBytes(this->maxPriorityFeePerGas_));
  }
}

void TxBlock::serializeMaxFeePerGas(Bytes& ret, const uint64_t& reqBytes) const {
  if (this->maxFeePerGas_ == 0) {
    ret.insert(ret.end(), 0x80);
  } else if (this->maxFeePerGas_ < 0x80) {
    ret.insert(ret.end(), char(this->maxFeePerGas_));
  } else {
    ret.insert(ret.end(), char(reqBytes + 0x80));
    Utils::appendBytes(ret, Utils::uintToBytes(this->maxFeePerGas_));
  }
}

void TxBlock::serializeGasLimit(Bytes& ret, const uint64_t& reqBytes) const {
  if (this->gasLimit_ == 0) {
    ret.insert(ret.end(), 0x80);
  } else if (this->gasLimit_ < 0x80) {
    ret.insert(ret.end(), char(this->gasLimit_));
  } else {
    ret.insert(ret.end(), char(reqBytes + 0x80));
    Utils::appendBytes(ret, Utils::uintToBytes(this->gasLimit_));
  }
}

void TxBlock::serializeTo(Bytes& ret) const {
  if (!this->toPresent_) {
    ret.insert(ret.end(), 0x80);
  } else {
    ret.insert(ret.end(), 0x94);
    Utils::appendBytes(ret, this->to_);
  }
}

void TxBlock::serializeValue(Bytes& ret, const uint64_t& reqBytes) const {
  if (this->value_ == 0) {
    ret.insert(ret.end(), 0x80);
  } else if (this->value_ < 0x80) {
    ret.insert(ret.end(), char(this->value_));
  } else {
    ret.insert(ret.end(), char(reqBytes + 0x80));
    Utils::appendBytes(ret, Utils::uintToBytes(this->value_));
  }
}

void TxBlock::serializeData(Bytes& ret, const uint64_t& reqBytes) const {
  if (this->data_.size() == 0) {
    ret.insert(ret.end(), 0x80);
  } else if (this->data_.size() == 1 && this->data_[0] < 0x80) {
    ret.insert(ret.end(), this->data_[0]);
  } else if (reqBytes <= 55) {
    ret.insert(ret.end(), char(reqBytes + 0x80));
    ret.insert(ret.end(), this->data_.begin(), this->data_.end());
  } else {
    ret.insert(ret.end(), char(Utils::bytesRequired(reqBytes) + 0xb7));
    Utils::appendBytes(ret, Utils::uintToBytes(reqBytes));
    ret.insert(ret.end(), this->data_.begin(), this->data_.end());
  }
}

void TxBlock::serializeVRS(Bytes& ret, const uint64_t& reqBytesR, const uint64_t& reqBytesS) const {
  ret.insert(ret.end(), (this->v_ == 0x00) ? 0x80 : this->v_);
  if (this->r_ == 0) ret.insert(ret.end(), 0x80);
  else if (this->r_ < 0x80) ret.insert(ret.end(), static_cast<Byte>(this->r_));
  else {
    ret.insert(ret.end(), char(reqBytesR + 0x80));
    Utils::appendBytes(ret, Utils::uintToBytes(this->r_));
  }
  if (this->s_ == 0) ret.insert(ret.end(), 0x80);
  else if (this->s_ < 0x80) ret.insert(ret.end(), static_cast<Byte>(this->s_));
  else {
    ret.insert(ret.end(), char(reqBytesS + 0x80));
    Utils::appendBytes(ret, Utils::uintToBytes(this->s_));
  }
}

bool TxGas::allowsType2GasLimit(const uint256_t& gasLimit, uint64_t blockHeight) {
  return blockHeight <= static_cast<uint64_t>(ContractActivation::lastLegacyHeight)
      || gasLimit <= osakaGasLimit;
}

TxGas::Ruleset TxGas::rulesetAt(uint64_t blockHeight) {
  return blockHeight > static_cast<uint64_t>(ContractActivation::lastLegacyHeight)
    ? Ruleset::Osaka : selectedRuleset;
}

TxGas::Admission TxGas::checkAdmission(
  const uint256_t& gasLimit, const Bytes& data, bool isCreate,
  const std::vector<AccessListEntry>& accessList, Ruleset ruleset
) {
  Admission result{};
  // The EVMC host domain is a fixed ABI invariant, not a revision-scoped rule:
  // an unrepresentable gasLimit must never reach the int64 conversion.
  result.representable = gasLimit <= uint256_t(maxRepresentableGasLimit);
  if (ruleset == Ruleset::PrePrague) {
    // Before the selected activation the EIP-3860 initcode limit and the
    // type-2 intrinsic floor are not enforced, so pre-activation bodies that
    // were valid when included remain admissible.
    result.initcodeTooLarge = false;
    result.sufficient = true;
    result.intrinsicGas = 0;
    return result;
  }
  result.initcodeTooLarge = isCreate && uint256_t(data.size()) > uint256_t(maxInitcodeSize);

  uint64_t zeroBytes = 0;
  for (const Byte byte : data) if (byte == 0) ++zeroBytes;
  const uint256_t zeros(zeroBytes);
  const uint256_t nonZeros(data.size() - zeroBytes);
  uint256_t intrinsic = uint256_t(intrinsicBaseGas)
    + zeros * calldataZeroByteGas + nonZeros * calldataNonZeroByteGas;
  if (isCreate) {
    intrinsic += ((uint256_t(data.size()) + 31) / 32) * uint256_t(initcodeWordGas);
  }
  for (const auto& entry : accessList) {
    intrinsic += uint256_t(accessListAddressGas);
    intrinsic += uint256_t(entry.storageKeys.size()) * uint256_t(accessListStorageKeyGas);
  }

  result.intrinsicGas = intrinsic;
  if (ruleset == Ruleset::Osaka) {
    result.floorGas = uint256_t(intrinsicBaseGas)
      + (zeros + nonZeros * calldataTokensPerNonZeroByte) * calldataFloorTokenGas;
  }
  result.sufficient = gasLimit >= intrinsic && gasLimit >= result.floorGas;
  return result;
}

evmc_message TxBlock::txToMessage() const {
  if (this->gasLimit_ > uint256_t(TxGas::maxRepresentableGasLimit)) {
    throw DynamicException(
      "TxBlock::txToMessage(): gasLimit does not fit the EVMC int64 gas field"
    );
  }
  evmc_message msg{};
  msg.kind = this->toPresent_ ? EVMC_CALL : EVMC_CREATE;
  msg.flags = 0;
  msg.depth = 1;
  msg.gas = static_cast<int64_t>(this->gasLimit_);
  msg.recipient = bytes::cast<evmc_address>(this->to_);
  msg.sender = bytes::cast<evmc_address>(this->from_);
  msg.input_data = (this->data_.empty()) ? nullptr : this->data_.data();
  msg.input_size = this->data_.size();
  msg.value = EVMCConv::uint256ToEvmcUint256(this->value_);
  msg.code_address = bytes::cast<evmc_address>(this->to_);
  return msg;
}

EncodedMessageVariant TxBlock::toMessage(Gas& gas) const {
  if (!this->toPresent_) {
    return EncodedCreateMessage(this->from_, gas, this->value_, this->data_);
  } else {
    return EncodedCallMessage(this->from_, this->to_, gas, this->value_, this->data_);
  }
}

