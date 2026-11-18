#include "libs/catch2/catch_amalgamated.hpp"
#include <evmc/evmc.hpp>
#include <evmone/evmone.h>

#include <string_view>

TEST_CASE("The linked evmone VM implements the pinned EVMC ABI",
          "[evmone-024-host]") {
  const evmc::VM vm{evmc_create_evmone()};
  REQUIRE(static_cast<bool>(vm));
  CHECK(vm.is_abi_compatible());
  CHECK(std::string_view{vm.version()} == "0.24.0");
  CHECK(EVMC_ABI_VERSION == 19);
}
