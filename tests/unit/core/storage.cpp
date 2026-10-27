/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "libs/zpp_bits.h"
#include "core/blockchain.h"
#include "core/storage.h"
#include "utils/db.h"
#include "utils/hex.h"
#include "utils/options.h"
#include "utils/tx.h"
#include "utils/utils.h"

#include "../../sdktestsuite.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace {
  /// Byte container matching the production `Bytes` alias (std::vector<Byte>)
  /// used by Storage persistence, so on-disk values compare without conversion.
  using SerializedBytes = Bytes;

  /// Build a fully initialized metadata record. Default construction leaves the
  /// bool indeterminate, which would itself be undefined to read.
  TxAdditionalData makeTxAdditionalData(bool succeeded) {
    TxAdditionalData data;
    data.hash = Hash(Hex::toBytes(
      "0x1111111111111111111111111111111111111111111111111111111111111111"));
    data.gasUsed = 21000;
    data.succeeded = succeeded;
    data.contractAddress = Address(Hex::toBytes(
      "0x2222222222222222222222222222222222222222"));
    return data;
  }

  /// Build a distinct 32-byte transaction hash from a single trailing nibble so
  /// every isolated DB record has a stable, collision-free key.
  Hash makeHash(char trailingHexDigit) {
    std::string hex = "0x";
    hex.append(63, '3');
    hex.push_back(trailingHexDigit);
    return Hash(Hex::toBytes(hex));
  }

  /// Serialize exactly as Storage::putTxAdditionalData does: a default
  /// zpp::bits::out over the metadata record followed by or_throw().
  SerializedBytes serializeTxAdditionalData(const TxAdditionalData& data) {
    SerializedBytes serialized;
    zpp::bits::out out(serialized);
    out(data).or_throw();
    return serialized;
  }

  /// Decode exactly as Storage::getTxAdditionalData does: a default
  /// zpp::bits::in over the persisted bytes, returning the raw codec result so
  /// the oracle can distinguish corruption from truncation.
  zpp::bits::errc decodeTxAdditionalData(SerializedBytes& blob,
                                         TxAdditionalData& data) {
    zpp::bits::in in(blob);
    return in(data);
  }
}

TEST_CASE("Persisted transaction status rejects noncanonical bool bytes",
          "[metadata-bool-codec]") {
  // Freeze the writer-produced canonical blobs for both legal status values.
  const SerializedBytes canonicalFalse = serializeTxAdditionalData(makeTxAdditionalData(false));
  const SerializedBytes canonicalTrue = serializeTxAdditionalData(makeTxAdditionalData(true));

  REQUIRE(canonicalFalse.size() == canonicalTrue.size());

  // Locate the status byte by differential writer output instead of assuming a
  // fixed offset. The two records differ only in `succeeded`, so exactly one
  // byte may differ and it must be the canonical 0x00 / 0x01 pair.
  std::vector<std::size_t> differingOffsets;
  for (std::size_t i = 0; i < canonicalFalse.size(); ++i) {
    if (canonicalFalse[i] != canonicalTrue[i]) differingOffsets.push_back(i);
  }
  REQUIRE(differingOffsets.size() == 1);
  const std::size_t statusByteOffset = differingOffsets.front();
  REQUIRE(statusByteOffset > 0);
  REQUIRE(statusByteOffset < canonicalFalse.size());

  // Golden writer bytes: the historical writer emitted the canonical scalar
  // representation, so the fix must not change the persisted bytes at all.
  REQUIRE(canonicalFalse[statusByteOffset] == Byte{0x00});
  REQUIRE(canonicalTrue[statusByteOffset] == Byte{0x01});

  SECTION("table-driven raw status byte decode") {
    struct Case {
      unsigned char raw;
      bool accepted;
      bool expectedSucceeded;
    };
    const Case cases[] = {
      {0x00u, true, false},
      {0x01u, true, true},
      {0x02u, false, false},
      {0xffu, false, false},
    };

    for (const Case& testCase : cases) {
      // Only the status byte changes; all other frozen bytes are untouched.
      SerializedBytes blob = canonicalFalse;
      blob[statusByteOffset] = static_cast<Byte>(testCase.raw);

      TxAdditionalData decoded = makeTxAdditionalData(false);
      const zpp::bits::errc result = decodeTxAdditionalData(blob, decoded);

      if (testCase.accepted) {
        // Canonical 0/1 controls keep their bytes and receipt meaning.
        REQUIRE(result.code == std::errc{});
        REQUIRE(decoded.succeeded == testCase.expectedSucceeded);
        REQUIRE(decoded.gasUsed == 21000);
        REQUIRE(decoded.contractAddress ==
                makeTxAdditionalData(testCase.expectedSucceeded).contractAddress);
        // Round-tripping the decoded record reproduces the canonical blob.
        REQUIRE(serializeTxAdditionalData(decoded) == blob);
      } else {
        // Noncanonical representations are rejected at the codec boundary,
        // before any C++ bool is constructed or read.
        REQUIRE(result.code == std::errc::illegal_byte_sequence);
        REQUIRE(decoded.succeeded == false);
        REQUIRE(decoded.gasUsed == 21000);
      }
    }
  }

  SECTION("short buffer is truncation, not corruption") {
    // Truncate exactly before the status scalar: the prefix fields still decode
    // but the bool has no bytes left, which must stay distinguishable from a
    // corrupt-but-present status byte.
    SerializedBytes truncated(
      canonicalFalse.begin(),
      canonicalFalse.begin() + static_cast<std::ptrdiff_t>(statusByteOffset));

    TxAdditionalData decoded = makeTxAdditionalData(false);
    const zpp::bits::errc result = decodeTxAdditionalData(truncated, decoded);
    REQUIRE(result.code == std::errc::result_out_of_range);
  }
}

TEST_CASE("Persisted transaction status is validated through Storage before bool use",
          "[metadata-bool-storage]") {
  const Hash hashValidFalse = makeHash('1');
  const Hash hashValidTrue = makeHash('2');
  const Hash hashCorrupt02 = makeHash('3');
  const Hash hashCorruptFF = makeHash('4');

  // The two canonical controls share the same transaction hash field so that
  // the writer output differs only at the persisted status byte.
  TxAdditionalData recordFalse = makeTxAdditionalData(false);
  recordFalse.hash = hashValidFalse;
  TxAdditionalData recordTrue = makeTxAdditionalData(true);
  recordTrue.hash = hashValidFalse;

  const SerializedBytes canonicalFalse = serializeTxAdditionalData(recordFalse);
  const SerializedBytes canonicalTrue = serializeTxAdditionalData(recordTrue);
  REQUIRE(canonicalFalse.size() == canonicalTrue.size());

  // Locate the status byte by differential writer output rather than an
  // assumed offset, then freeze the golden canonical representation.
  std::vector<std::size_t> differingOffsets;
  for (std::size_t i = 0; i < canonicalFalse.size(); ++i) {
    if (canonicalFalse[i] != canonicalTrue[i]) differingOffsets.push_back(i);
  }
  REQUIRE(differingOffsets.size() == 1);
  const std::size_t statusByteOffset = differingOffsets.front();
  REQUIRE(statusByteOffset > 0);
  REQUIRE(statusByteOffset < canonicalFalse.size());
  REQUIRE(canonicalFalse[statusByteOffset] == Byte{0x00});
  REQUIRE(canonicalTrue[statusByteOffset] == Byte{0x01});

  // Corrupt records are the exact canonical writer bytes with only the status
  // byte replaced by a noncanonical scalar representation.
  SerializedBytes corrupt02 = canonicalFalse;
  corrupt02[statusByteOffset] = Byte{0x02};
  SerializedBytes corruptFF = canonicalFalse;
  corruptFF[statusByteOffset] = Byte{0xff};

  // Isolated on-disk records. The valid controls are the exact bytes the
  // production writer emits; no migration or layout change is introduced.
  const std::string root = Utils::getTestDumpPath() + "/metadataBoolStorage";
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);
  {
    DB blocksDb(root + "/blocksDb/");
    REQUIRE(blocksDb.put(hashValidFalse, canonicalFalse, DBPrefix::txToAdditionalData));
    REQUIRE(blocksDb.put(hashValidTrue, canonicalTrue, DBPrefix::txToAdditionalData));
    REQUIRE(blocksDb.put(hashCorrupt02, corrupt02, DBPrefix::txToAdditionalData));
    REQUIRE(blocksDb.put(hashCorruptFF, corruptFF, DBPrefix::txToAdditionalData));
  }

  {
    // Explicit non-negative ports keep Options construction socket-free, and
    // the Blockchain is constructed but never started, so no CometBFT process,
    // RPC socket or P2P listener is created.
    Options options = SDKTestSuite::getOptionsForTest(
      root, false, "", 26656, 26657, 0, 1, {}, 0, 1000, "1s", "0s", 8545);
    Blockchain chain(options, "metadata-bool-storage");
    Storage& storage = chain.storage();

    // Canonical controls keep their read semantics and receipt meaning.
    const std::optional<TxAdditionalData> validFalse =
      storage.getTxAdditionalData(hashValidFalse);
    REQUIRE(validFalse.has_value());
    REQUIRE(validFalse->succeeded == false);
    REQUIRE(validFalse->gasUsed == 21000);
    REQUIRE(validFalse->contractAddress == recordFalse.contractAddress);

    const std::optional<TxAdditionalData> validTrue =
      storage.getTxAdditionalData(hashValidTrue);
    REQUIRE(validTrue.has_value());
    REQUIRE(validTrue->succeeded == true);
    REQUIRE(validTrue->gasUsed == 21000);
    REQUIRE(validTrue->contractAddress == recordFalse.contractAddress);

    // Corrupt status bytes must be rejected at the Storage boundary, before the
    // decoded bool reaches receipt code.
    for (const Hash& corruptHash : {hashCorrupt02, hashCorruptFF}) {
      REQUIRE_THROWS_AS(storage.getTxAdditionalData(corruptHash), std::system_error);
      bool threw = false;
      try {
        (void)storage.getTxAdditionalData(corruptHash);
      } catch (const std::system_error& error) {
        threw = true;
        REQUIRE(error.code() ==
                std::make_error_code(std::errc::illegal_byte_sequence));
      }
      REQUIRE(threw);
    }
  }

  // Rejected reads must not rewrite or normalize the stored records.
  {
    DB reopened(root + "/blocksDb/");
    REQUIRE(reopened.get(hashCorrupt02, DBPrefix::txToAdditionalData) == corrupt02);
    REQUIRE(reopened.get(hashCorruptFF, DBPrefix::txToAdditionalData) == corruptFF);
  }

  // Reject-before-use: a pre-populated sentinel proves the decoder returns
  // before assigning the bool, not merely that a later read would notice.
  for (const SerializedBytes& corrupt : {corrupt02, corruptFF}) {
    TxAdditionalData sentinel = makeTxAdditionalData(true);
    SerializedBytes blob = corrupt;
    const zpp::bits::errc result = decodeTxAdditionalData(blob, sentinel);
    REQUIRE(result.code == std::errc::illegal_byte_sequence);
    REQUIRE(sentinel.succeeded == true);
    REQUIRE(sentinel.gasUsed == 21000);
  }
}
