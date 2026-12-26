/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/encodedmessages.h"
#include "contract/packedmessages.h"
#include "contract/templates/snailtracer.h"
#include "contract/templates/snailtraceroptimized.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "utils/hex.h"

#include "../../sdktestsuite.hpp"

#include <filesystem>
#include <limits>
#include <memory>
#include <unistd.h>

namespace {
  /// Deterministic deployment address for the scratch-lifecycle oracle.
  Address scratchAddress() {
    return Address(Hex::toBytes("0x0000000000000000000000000000000000000a01"));
  }

  /// Deterministic creator address for the scratch-lifecycle oracle.
  Address scratchCreator() {
    return Address(Hex::toBytes("0x0000000000000000000000000000000000000a02"));
  }

  /// Canonical byte serialization of a contract snapshot. dump() emits a
  /// fixed-order batch, so concatenating its keys and values is deterministic
  /// and independent of container iteration order.
  Bytes canonicalSnapshot(const DBBatch& batch) {
    Bytes out;
    for (const DBEntry& entry : batch.getPuts()) {
      out.insert(out.end(), entry.key.begin(), entry.key.end());
      out.push_back(0x00);
      out.insert(out.end(), entry.value.begin(), entry.value.end());
      out.push_back(0x00);
    }
    return out;
  }

  /// Deterministic 64-bit FNV-1a digest of a contract snapshot.
  uint64_t snapshotDigest(const DBBatch& batch) {
    uint64_t hash = 1469598103934665603ULL;
    for (const uint8_t byte : canonicalSnapshot(batch)) {
      hash ^= byte;
      hash *= 1099511628211ULL;
    }
    return hash;
  }

  /// Assert the signed cosine of a tracer at axis and quadrant representatives,
  /// using independent mathematical constants as the reference. The defect
  /// this guards is that the Pythagorean identity alone only yields |cos|, so
  /// the quadrant sign must be restored by the product code.
  template <typename Tracer, typename Int>
  void requireSignedCosQuadrants(Tracer& tracer) {
    auto absolute = [](Int value) { return value < 0 ? -value : value; };
    auto near = [&absolute](Int actual, Int expected, Int tolerance) {
      REQUIRE(absolute(actual - expected) <= tolerance);
    };

    const Int piOver4 = 785398;
    const Int threePiOver4 = 2356194;
    const Int pi = 3141592;
    const Int fivePiOver4 = 3926990;
    const Int threePiOver2 = 4712388;
    const Int sevenPiOver4 = 5497786;
    const Int twoPi = 6283184;

    // Quadrant I (0, PI/2): cosine is positive.
    REQUIRE(tracer.cos(Int(0)) == Int(1000000));
    REQUIRE(tracer.cos(piOver4) > 0);
    near(tracer.cos(piOver4), Int(707106), Int(40000));

    // Quadrant II (PI/2, PI): cosine is negative.
    REQUIRE(tracer.cos(threePiOver4) < 0);
    near(tracer.cos(threePiOver4), Int(-707106), Int(40000));
    REQUIRE(tracer.cos(pi) < 0);
    near(tracer.cos(pi), Int(-1000000), Int(5000));

    // Quadrant III (PI, 3PI/2): cosine is negative.
    REQUIRE(tracer.cos(fivePiOver4) < 0);
    near(tracer.cos(fivePiOver4), Int(-707106), Int(40000));

    // Quadrant IV (3PI/2, 2PI): cosine is positive; just past the 3PI/2 axis
    // it is small and positive, while just before it (quadrant III) it is
    // small and negative. These offsets avoid the |sin| ~ 1 boundary where the
    // magnitude identity is least informative.
    REQUIRE(tracer.cos(threePiOver2 + Int(100000)) > 0);
    near(tracer.cos(threePiOver2 + Int(100000)), Int(99832), Int(5000));
    REQUIRE(tracer.cos(threePiOver2 - Int(100000)) < 0);
    near(tracer.cos(threePiOver2 - Int(100000)), Int(-99832), Int(5000));
    REQUIRE(tracer.cos(sevenPiOver4) > 0);
    near(tracer.cos(sevenPiOver4), Int(707106), Int(40000));

    // Axis wrap-around keeps the same deterministic values.
    REQUIRE(tracer.cos(twoPi) == Int(1000000));

    // Large and negative arguments are reduced with a bounded modulo.
    REQUIRE(tracer.cos(threePiOver4 + twoPi) == tracer.cos(threePiOver4));
    REQUIRE(tracer.cos(-threePiOver4) < 0);
    near(tracer.cos(-threePiOver4), Int(-707106), Int(40000));
  }
}

// Regression oracle for the SnailTracer ephemeral scratch state (buffer_ and
// seed_). All observations are made through the public rendering surface, so
// the oracle is independent of the private member layout.
TEST_CASE("SnailTracer scratch state lifecycle is deterministic", "[snailtracer-scratch-lifecycle]") {
  const Address address = scratchAddress();
  const Address creator = scratchCreator();
  const uint64_t chainId = 8080;
  const int256_t width = 2;
  const int256_t height = 2;
  const int256_t spp = 1;

  SECTION("repeated scanline renders return only the current scanline") {
    SnailTracer tracer(width, height, address, creator, chainId);
    Bytes first = tracer.TraceScanline(0, spp);
    REQUIRE(first.size() == static_cast<std::size_t>(width) * 3);
    Bytes second = tracer.TraceScanline(0, spp);
    REQUIRE(second.size() == first.size());
    REQUIRE(second == first);
    Bytes other = tracer.TraceScanline(1, spp);
    REQUIRE(other.size() == first.size());
    Bytes otherAgain = tracer.TraceScanline(1, spp);
    REQUIRE(otherAgain == other);
  }

  SECTION("repeated image renders are byte-identical") {
    SnailTracer tracer(width, height, address, creator, chainId);
    Bytes first = tracer.TraceImage(spp);
    REQUIRE(first.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3);
    Bytes second = tracer.TraceImage(spp);
    REQUIRE(second.size() == first.size());
    REQUIRE(second == first);
  }

  SECTION("benchmark measurement does not leak its dimensions into later renders") {
    SnailTracer measured(width, height, address, creator, chainId);
    (void)measured.Benchmark();
    Bytes afterBenchmark = measured.TraceScanline(0, spp);

    SnailTracer control(width, height, address, creator, chainId);
    REQUIRE(afterBenchmark.size() == static_cast<std::size_t>(width) * 3);
    REQUIRE(afterBenchmark == control.TraceScanline(0, spp));
  }

  SECTION("dump and reload restores a deterministic scratch state") {
    const std::filesystem::path dbPath =
      std::filesystem::temp_directory_path() /
      ("bdk-snailtracer-scratch-lifecycle-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dbPath);

    Bytes expected;
    {
      SnailTracer tracer(width, height, address, creator, chainId);
      expected = tracer.TraceImage(spp);
      DB db(dbPath);
      REQUIRE(db.putBatch(tracer.dump()));
    }

    DB db(dbPath);
    SnailTracer reloaded(address, db);
    Bytes first = reloaded.TraceImage(spp);
    REQUIRE(first.size() == expected.size());
    REQUIRE(first == expected);
    Bytes second = reloaded.TraceImage(spp);
    REQUIRE(second == first);
  }

  SECTION("native failure after scratch mutation leaves later renders deterministic") {
    SnailTracer control(width, height, address, creator, chainId);
    const Bytes expected = control.TraceImage(spp);
    const uint64_t expectedDigest = snapshotDigest(control.dump());

    SnailTracer mutant(width, height, address, creator, chainId);
    REQUIRE(mutant.TraceImage(spp) == expected); // populate the ephemeral scratch

    // Native execution failure after the scratch mutation (the failure
    // abandons the contract body). The checked boost multiprecision backend
    // throws std::overflow_error once the result leaves the representable
    // 256-bit range, so the contract call throws only after the scratch
    // buffer has already been touched.
    const int256_t overflow = std::numeric_limits<int256_t>::max();
    auto induceNativeFailure = [&mutant, &overflow]() {
      (void)mutant.mul(std::make_tuple(overflow, overflow, overflow), int256_t(2));
    };
    REQUIRE_THROWS(induceNativeFailure());

    const Bytes afterFailure = mutant.TraceImage(spp);
    REQUIRE(afterFailure.size() == expected.size());
    REQUIRE(afterFailure == expected);
    REQUIRE(snapshotDigest(mutant.dump()) == expectedDigest);
  }

  SECTION("simulation discard after scratch mutation leaves later renders deterministic") {
    const std::filesystem::path dbPath =
      std::filesystem::temp_directory_path() /
      ("bdk-snailtracer-scratch-discard-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dbPath);

    SnailTracer control(width, height, address, creator, chainId);
    const Bytes expected = control.TraceImage(spp);
    const uint64_t expectedDigest = snapshotDigest(control.dump());
    {
      DB db(dbPath);
      REQUIRE(db.putBatch(control.dump()));
    }

    // A simulated (eth_call-style) execution mutates the ephemeral scratch
    // state, but its durable effects are discarded.
    SnailTracer simulated(width, height, address, creator, chainId);
    REQUIRE(simulated.TraceImage(spp) == expected);

    DB db(dbPath);
    SnailTracer reloaded(address, db);
    const Bytes afterReload = reloaded.TraceImage(spp);
    REQUIRE(afterReload.size() == expected.size());
    REQUIRE(afterReload == expected);
    REQUIRE(snapshotDigest(reloaded.dump()) == expectedDigest);

    // The in-memory contract that ran the discarded simulation must not leak
    // its scratch buffer into the next render.
    const Bytes afterDiscard = simulated.TraceImage(spp);
    REQUIRE(afterDiscard.size() == expected.size());
    REQUIRE(afterDiscard == expected);
    REQUIRE(snapshotDigest(simulated.dump()) == expectedDigest);
  }
}

// Regression oracle for signed SnailTracer cosine. The Pythagorean identity
// alone only yields |cos|; this case pins the quadrant sign for both the
// int256 and int136 implementations and keeps the fixed-seed render
// reproducible.
TEST_CASE("SnailTracer cosine restores quadrant signs", "[snailtracer-cos-quadrant]") {
  const Address address = scratchAddress();
  const Address creator = scratchCreator();
  const uint64_t chainId = 8080;

  SECTION("int256 tracer cosine signs match all four quadrants") {
    SnailTracer tracer(int256_t(2), int256_t(2), address, creator, chainId);
    requireSignedCosQuadrants<SnailTracer, int256_t>(tracer);
  }

  SECTION("int136 optimized tracer cosine signs match all four quadrants") {
    SnailTracerOptimized tracer(int136_t(2), int136_t(2), address, creator, chainId);
    requireSignedCosQuadrants<SnailTracerOptimized, int136_t>(tracer);
  }

  SECTION("fixed-seed diffuse render is reproducible") {
    const int256_t width = 2;
    const int256_t height = 2;
    const int256_t spp = 1;
    SnailTracer tracer(width, height, address, creator, chainId);
    Bytes first = tracer.TraceImage(spp);
    REQUIRE(first.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3);
    REQUIRE(tracer.TraceImage(spp) == first);
    SnailTracer control(width, height, address, creator, chainId);
    REQUIRE(control.TraceImage(spp) == first);
  }
}

namespace {

struct OfflineTracerChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

template<typename Tracer, typename Int>
void requireTracerayResults(const std::string& fixture) {
  using Vector = std::tuple<Int, Int, Int>;
  using Ray = std::tuple<Vector, Vector, Int, bool>;
  const Vector direction(Int(1'000'000), Int(0), Int(0));
  // The first ray leaves the reflective sphere from its exact center. The
  // second runs parallel to the scene at a height beyond every primitive.
  const Ray hit(Vector(Int(27'000'000), Int(16'500'000), Int(47'000'000)), direction, Int(0), false);
  const Ray miss(Vector(Int(0), Int(1'000'000'000'000LL), Int(0)), direction, Int(0), false);
  using Result = decltype(std::declval<Tracer&>().traceray(hit));
  using Primitive = std::tuple_element_t<1, Result>;
  using Id = std::tuple_element_t<2, Result>;
  const Result sphereHit(Int(16'500'000), static_cast<Primitive>(0), Id(6));
  const Result missSentinel(Int(0), static_cast<Primitive>(0), Id(0));

  const auto root = SDKTestSuite::createTestDumpPath(fixture);
  const auto options = SDKTestSuite::getOptionsForTest(root);
  OfflineTracerChain chain(options, fixture);
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);
  const Address sender = options.getChainOwner();
  const Address target = scratchAddress();
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(0)));
  auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
  account->contractType = ContractType::CPP;
  accounts.emplace(target, std::move(account));
  contracts.emplace(target, std::make_unique<Tracer>(Int(1), Int(1), target, sender, options.getChainID()));
  auto context = ExecutionContext::Builder()
    .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
    .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
  const auto selector = UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<const Ray&>("traceray").value);

  const auto check = [&](const Ray& ray, const Result& expected) {
    auto& tracer = static_cast<Tracer&>(*contracts.at(target));
    CHECK(tracer.traceray(ray) == expected);
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    const Bytes encodedRay = ABI::Encoder::encodeData<const Ray&>(ray);
    const Bytes input = Utils::makeBytes(bytes::join(selector, encodedRay));
    Gas packedGas(1'000'000);
    PackedCallMessage<decltype(&Tracer::traceray), const Ray&> packed(
      sender, target, packedGas, uint256_t(0), tracer, &Tracer::traceray, ray);
    CHECK(messageInputEncoded(packed) == input);
    CHECK(host.execute(packed) == expected);
    Gas encodedGas(1'000'000);
    EncodedCallMessage encoded(sender, target, encodedGas, uint256_t(0), input);
    const Bytes output = ABI::Encoder::encodeData(expected);
    CHECK_NOTHROW(([&] { CHECK(host.execute(encoded) == output); }()));
  };

  check(hit, sphereHit);
  check(miss, missSentinel);
  check(miss, missSentinel);
  DB reload(std::filesystem::path(root) / "tracer-reload");
  REQUIRE(reload.putBatch(contracts.at(target)->dump()));
  contracts.at(target) = std::make_unique<Tracer>(target, reload);
  check(hit, sphereHit);
  check(miss, missSentinel);
}

} // namespace

TEST_CASE("SnailTracer public ray results survive repeated calls and reload", "[snailtracer-traceray-miss-result]") {
  SECTION("int256 tracer") {
    requireTracerayResults<SnailTracer, int256_t>("snailtracer-ray-result");
  }
  SECTION("int136 tracer") {
    requireTracerayResults<SnailTracerOptimized, int136_t>("snailtracer-optimized-ray-result");
  }
}
