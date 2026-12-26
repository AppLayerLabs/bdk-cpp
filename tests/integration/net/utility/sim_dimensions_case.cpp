#include "bins/network-sim/src/networksimulator.h"
#include "libs/catch2/catch_amalgamated.hpp"

#include <limits>
#include <stdexcept>
#include <vector>

namespace {

using Endpoints = std::vector<std::pair<net::ip::address_v4, uint16_t>>;
constexpr uint64_t maxCount = std::numeric_limits<uint64_t>::max();

const Endpoints localEndpoints{{net::ip::address_v4::loopback(), 1}};

void constructSimulator(uint64_t packetSize, uint64_t packetCount, uint64_t workers,
                        const Endpoints& endpoints, const uint256_t& initialBalance = 1) {
  const PrivKey dummy(Hash(uint256_t(7)));
  NetworkSimulator simulator(dummy, 42, packetSize, packetCount, initialBalance, 1, workers, endpoints);
}

} // namespace

TEST_CASE("Simulator constructor rejects invalid dimensions before setup", "[sim-dimensions]") {
  CHECK_THROWS_AS(constructSimulator(0, 1, 1, localEndpoints), std::invalid_argument);
  CHECK_THROWS_AS(constructSimulator(1, 0, 1, localEndpoints), std::invalid_argument);
  CHECK_THROWS_AS(constructSimulator(1, 1, 0, {}), std::invalid_argument);
  CHECK_THROWS_AS(constructSimulator(1, 1, 1, {}), std::invalid_argument);
  CHECK_THROWS_AS(constructSimulator(1, 1, 1, {{net::ip::address_v4::loopback(), 0}}), std::invalid_argument);
  CHECK_THROWS_AS(constructSimulator(1, 1, 2, localEndpoints), std::invalid_argument);
  CHECK_THROWS_AS(constructSimulator(100001, 1, 1, localEndpoints), std::invalid_argument);
  CHECK_THROWS_AS(constructSimulator(2, maxCount, 1, localEndpoints), std::overflow_error);
  CHECK_THROWS_AS(constructSimulator(2, 1, maxCount, localEndpoints), std::overflow_error);
  CHECK_THROWS_AS(constructSimulator(2, 1, 1, localEndpoints, std::numeric_limits<uint256_t>::max()),
                  std::overflow_error);
}

TEST_CASE("Simulator constructor accepts the tiny and maximum packet sizes", "[sim-dimensions]") {
  CHECK_NOTHROW(constructSimulator(1, 1, 1, localEndpoints));
  CHECK_NOTHROW(constructSimulator(100000, 1, 1, localEndpoints));
}
