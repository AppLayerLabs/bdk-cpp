#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/templates/snailtracer.h"
#include "contract/templates/snailtraceroptimized.h"
#include "utils/db.h"
#include "signed-scene-old-producer-fixture.h"
#include <filesystem>
#include <fstream>
#include <unistd.h>

TEST_CASE("Signed ABI preserves old Snail scene keys values and wider stored int136 domain",
          "[signed-scene-compat]") {
  const Address address(Hex::toBytes("0000000000000000000000000000000000000a01"));
  for (const bool optimized : {false,true}) {
    for (const bool wide : {false,true}) {
      DYNAMIC_SECTION("optimized=" << optimized << ", wide persisted scene=" << wide) {
        DBBatch batch;
        for (const auto& row : TOldScene::rows) {
          if ((row.profile == "optimized") != optimized) continue;
          Bytes key = Hex::toBytes(std::string(row.key));
          Bytes value = Hex::toBytes(std::string(row.value));
          if (std::string(key.begin(),key.end()).ends_with("spheres_")) {
            REQUIRE(value.size() == 2880);
            // Second sphere position.x is the source literal -99901000000.
            CHECK(Bytes(value.begin()+448,value.begin()+480) == Hex::toBytes(
              "ffffffffffffffffffffffffffffffffffffffffffffffffffffffe8bd6fb6c0"));
          }
          const std::string name(key.end()-std::min<size_t>(key.size(),7),key.end());
          if (wide && name == "deltaX_") {
            REQUIRE(value.size() == 96);
            // Exact word2^135+1 fits the old C++ int136 magnitude but lies
            // outside public ABI int136. Normal tracer uses valid int256.
            std::fill(value.begin(),value.begin()+32,0);
            value[15] = 0x80;
            value[31] = 1;
          }
          batch.push_back(DBEntry{key,value});
        }
        REQUIRE_FALSE(batch.getPuts().empty());
        const auto path = std::filesystem::temp_directory_path()/
          ("bdk-signed-old-fixture-"+std::to_string(::getpid()));
        {
          DB db(path);
          REQUIRE(db.putBatch(batch));
          const auto verify = [&]<typename Tracer>() {
            Tracer loaded(address,db);
            const auto after = loaded.dump();
            REQUIRE(after.getPuts().size() == batch.getPuts().size());
            for (size_t i=0;i<batch.getPuts().size();++i) {
              CHECK(after.getPuts()[i].key == batch.getPuts()[i].key);
              CHECK(after.getPuts()[i].value == batch.getPuts()[i].value);
            }
            REQUIRE(db.putBatch(after));
            Tracer loadedAgain(address,db);
            const auto again = loadedAgain.dump();
            for (size_t i=0;i<after.getPuts().size();++i) {
              CHECK(again.getPuts()[i].key == after.getPuts()[i].key);
              CHECK(again.getPuts()[i].value == after.getPuts()[i].value);
            }
          };
          if (optimized) verify.template operator()<SnailTracerOptimized>();
          else verify.template operator()<SnailTracer>();
        }
        std::filesystem::remove_all(path);
      }
    }
  }
}
