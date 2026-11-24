/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/variables/safeunorderedmap.h" // safehash.h
#include "contract/dynamiccontract.h"

#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace TSafeUnorderedMap {
  TEST_CASE("SafeUnorderedMap restores the sign of a zero value", "[unit][safevars][safeunorderedmap]") {
    SafeUnorderedMap<uint64_t, double> map;
    map.insert_or_assign(uint64_t(1), 0.0);
    map.commit();

    map.at(1) = -0.0;
    REQUIRE(std::signbit(std::as_const(map).at(1)));
    map.revert();
    CHECK_FALSE(std::signbit(std::as_const(map).at(1)));
  }

  TEST_CASE("SafeUnorderedMap range erase restores exact keys and values",
            "[unit][safevars][safeunorderedmap]") {
    SafeUnorderedMap<std::string, uint64_t> map({{"red", 14}, {"green", 29}, {"blue", 37}});
    map.commit();

    const auto first = map.cbegin();
    auto last = first;
    std::advance(last, 2);
    map.erase(first, last);
    REQUIRE(map.size() == 1);
    map.revert();

    const auto& restored = map;
    REQUIRE(restored.size() == 3);
    CHECK(restored.at("red") == 14);
    CHECK(restored.at("green") == 29);
    CHECK(restored.at("blue") == 37);

    map["green"] = 50;
    map.commit();
    map["green"] = 63;
    map.revert();
    CHECK(restored.at("green") == 50);
  }

  TEST_CASE("SafeUnorderedMap Class", "[unit][safevars][safeunorderedmap]") {
    SECTION("Constructor") {
      Address add1(Utils::randBytes(20));
      Address add2(Utils::randBytes(20));
      Address add3(Utils::randBytes(20));
      uint256_t bal1("19283815712031512");
      uint256_t bal2("96482364197823643");
      uint256_t bal3("29884639238924532");

      SafeUnorderedMap<Address, uint256_t> emptyMap;
      SafeUnorderedMap<Address, uint256_t> map({{add1,bal1},{add2,bal2},{add3,bal3}});
      SafeUnorderedMap<Address, uint256_t> copyMap(map);
      REQUIRE(emptyMap.empty());
      REQUIRE(map.size() == 3);
      REQUIRE(copyMap == map);
      // using count
      REQUIRE(map.count(add1) == 1);
      REQUIRE(map.count(add2) == 1);
      REQUIRE(map.count(add3) == 1);
      // using contains
      REQUIRE(map.contains(add1));
      REQUIRE(map.contains(add2));
      REQUIRE(map.contains(add3));
    }

    SECTION("clear") {
      Address add1(Utils::randBytes(20));
      Address add2(Utils::randBytes(20));
      Address add3(Utils::randBytes(20));
      uint256_t bal1("19283815712031512");
      uint256_t bal2("96482364197823643");
      uint256_t bal3("29884639238924532");
      SafeUnorderedMap<Address, uint256_t> map({{add1,bal1},{add2,bal2},{add3,bal3}});

      map.clear();
      map.revert();
      REQUIRE(map.contains(add1));
      REQUIRE(map.contains(add2));
      REQUIRE(map.contains(add3));
      map.clear();
      map.commit();
      REQUIRE(map.empty());
    }

    SECTION("operator[]") {
      Address add(Utils::randBytes(20));
      uint256_t bal1("19283815712031512");
      uint256_t bal2("96482364197823643");
      SafeUnorderedMap<Address, uint256_t> map;

      // Create an empty key and revert - key should be removed and its value should be empty
      uint256_t emptyVal = map[add];
      map.revert();
      REQUIRE(!map.contains(add));
      REQUIRE(emptyVal == 0);
      // Create a key, assign a value and revert - same as above
      map[add] = bal1;
      map.revert();
      REQUIRE(!map.contains(add));
      // Create a key, assign a value by copy and commit - key and value should remain
      map[add] = bal1;
      map.commit();
      REQUIRE(map.contains(add));
      REQUIRE(map[add] == bal1);
      // Change key value by move and commit - value should be the new one
      uint256_t bal2Ref = bal2;
      map[add] = std::move(bal2);
      map.commit();
      REQUIRE(map[add] == bal2Ref);
    }

    SECTION("at") {
      Address add(Utils::randBytes(20));
      uint256_t bal1("19283815712031512");
      uint256_t bal2("96482364197823643");
      SafeUnorderedMap<Address, uint256_t> map({{add,bal1}});

      // Roughly the same as operator[] but we check for throws if the key doesn't exist
      REQUIRE(std::as_const(map).at(add) == bal1); // const at
      REQUIRE_THROWS(std::as_const(map).at(Address(Utils::randBytes(20))));
      // Assign a value and revert - value should remain the same
      map.at(add) = bal2; // non-const at
      map.revert();
      REQUIRE(std::as_const(map).at(add) == bal1);
      // Assign a value and commit - value should be the new one
      map.at(add) = bal2;
      map.commit();
      REQUIRE(std::as_const(map).at(add) == bal2);
    }

    SECTION("find") {
      Address add(Utils::randBytes(20));
      uint256_t bal("19283815712031512");
      uint256_t bal2("64512342624123513");
      SafeUnorderedMap<Address, uint256_t> map({{add,bal}});

      // Const find: check for existing and non-existing key
      auto found = std::as_const(map).find(add);
      REQUIRE(found != map.end());
      auto notFound = std::as_const(map).find(Address(Utils::randBytes(20)));
      REQUIRE(notFound == map.end());
      // Non-const find: check existing key, assign and revert
      auto found2 = map.find(add);
      found2->second = bal2;
      map.revert();
      REQUIRE(std::as_const(map).find(add)->second == bal);
      // Non-const find: check existing key, assign and commit
      auto found3 = map.find(add);
      found3->second = bal2;
      map.commit();
      REQUIRE(std::as_const(map).find(add)->second == bal2);
      // Non-const find: check for non-existing key
      auto notFound2 = map.find(Address(Utils::randBytes(20)));
      REQUIRE(notFound2 == map.end());
    }

    // TODO: missing tests for begin(), end() cbegin() and cend() due to lack of SafeIterators
    // This is commented on purpose for future reference
    /*
    SECTION("begin, end, cbegin and cend") {
      Address add1(Utils::randBytes(20));
      Address add2(Utils::randBytes(20));
      Address add3(Utils::randBytes(20));
      uint256_t bal1("19283815712031512");
      uint256_t bal2("96482364197823643");
      uint256_t bal3("29884639238924532");
      uint256_t bal0(0);
      SafeUnorderedMap<Address, uint256_t> map({{add1,bal1},{add2,bal2},{add3,bal3}});

      // Const iteration: check that values are not altered
      auto cB = map.cbegin();
      auto cE = map.cend();
      REQUIRE(std::as_const(map).at(add1) == bal1);
      REQUIRE(std::as_const(map).at(add2) == bal2);
      REQUIRE(std::as_const(map).at(add3) == bal3);

      // Non-const iteration: alter all values, then revert
      auto cB2 = map.begin();
      while (cB2 != map.end()) {
        (*cB2).second = bal0;
        std::advance(cB2, 1);
      }
      map.revert();
      REQUIRE(std::as_const(map).at(add1) == bal1);
      REQUIRE(std::as_const(map).at(add2) == bal2);
      REQUIRE(std::as_const(map).at(add3) == bal3);

      // Non-const iteration: alter all values, then commit
      auto cE2 = map.end(); // backwards on purpose - begin() makes copies, end() doesn't
      while (cE2 != map.begin()) {
        std::advance(cE2, -1);
        (*cE2).second = bal0;
      }
      map.commit();
      REQUIRE(std::as_const(map).at(add1) == bal0);
      REQUIRE(std::as_const(map).at(add2) == bal0);
      REQUIRE(std::as_const(map).at(add3) == bal0);
    }
    */

    SECTION("insert (simple)") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // Attempt inserting an existing key, then prepare mass insertions
      REQUIRE(map.insert(std::make_pair(add0, bal0)).second == false);
      std::pair<Address, uint256_t> movePair = std::make_pair(add0, bal0);
      REQUIRE(map.insert(std::move(movePair)).second == false);
      std::vector<std::pair<Address, uint256_t>> values;
      for (uint8_t i = 0; i < 100; i++) { // inserting 100 values
        values.emplace_back(std::make_pair(Address(Utils::randBytes(20)), bal0));
      }
      std::vector<std::pair<Address, uint256_t>> valCopy1 = values; // copies for move ops
      std::vector<std::pair<Address, uint256_t>> valCopy2 = values;

      // Mass insert by copy, then revert
      for (std::pair<Address, uint256_t> val : values) map.insert(val);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass insert by copy, then commit
      for (std::pair<Address, uint256_t> val : values) map.insert(val);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);

      map.clear(); map.insert(std::make_pair(add0, bal0)); map.commit(); // revert to starting map

      // Mass insert by move, then revert
      for (std::pair<Address, uint256_t> val : valCopy1) map.insert(std::move(val));
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass insert by move, then commit
      for (std::pair<Address, uint256_t> val : valCopy2) map.insert(std::move(val));
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);

      // Force failure on insert (for coverage)
      REQUIRE_FALSE(map.insert(valCopy2[0]).second);
    }

    SECTION("insert (hint)") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // Same as insert (simple), but hint is set to cbegin() anyway, we test this just for conscience's sake
      std::vector<std::pair<Address, uint256_t>> values;
      for (uint8_t i = 0; i < 100; i++) { // inserting 100 values
        values.emplace_back(std::make_pair(Address(Utils::randBytes(20)), bal0));
      }
      std::vector<std::pair<Address, uint256_t>> valCopy1 = values; // copies for move ops
      std::vector<std::pair<Address, uint256_t>> valCopy2 = values;

      // Mass insert by copy, then revert
      for (std::pair<Address, uint256_t> val : values) map.insert(map.cbegin(), val);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass insert by copy, then commit
      for (std::pair<Address, uint256_t> val : values) map.insert(map.cbegin(), val);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);

      map.clear(); map.insert(std::make_pair(add0, bal0)); map.commit(); // revert to starting map

      // Mass insert by move, then revert
      for (std::pair<Address, uint256_t> val : valCopy1) map.insert(map.cbegin(), std::move(val));
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass insert by move, then commit
      for (std::pair<Address, uint256_t> val : valCopy2) map.insert(map.cbegin(), std::move(val));
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);
    }

    SECTION("insert (range)") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // Same as insert (simple), but we use iterators to the vector instead (also an ilist)
      std::vector<std::pair<Address, uint256_t>> values;
      for (uint8_t i = 0; i < 100; i++) { // Inserting 100 values
        values.emplace_back(std::make_pair(Address(Utils::randBytes(20)), bal0));
      }
      std::initializer_list<std::pair<const Address, uint256_t>> ilist { // Creating 10 values
        std::make_pair(Address(Utils::randBytes(20)), bal0),
        std::make_pair(Address(Utils::randBytes(20)), bal0),
        std::make_pair(Address(Utils::randBytes(20)), bal0),
        std::make_pair(Address(Utils::randBytes(20)), bal0),
        std::make_pair(Address(Utils::randBytes(20)), bal0),
        std::make_pair(Address(Utils::randBytes(20)), bal0),
        std::make_pair(Address(Utils::randBytes(20)), bal0),
        std::make_pair(Address(Utils::randBytes(20)), bal0),
        std::make_pair(Address(Utils::randBytes(20)), bal0),
        std::make_pair(Address(Utils::randBytes(20)), bal0)
      };

      // Mass insert by iterators, then revert
      map.insert(values.cbegin(), values.cend());
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass insert by iterators, then commit
      map.insert(values.cbegin(), values.cend());
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);

      map.insert(values.cbegin(), values.cend()); // "Re-insert" for coverage

      map.clear(); map.insert(std::make_pair(add0, bal0)); map.commit(); // Revert to starting map

      // Mass insert by ilist, then revert
      map.insert(ilist);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass insert by ilist, then commit
      map.insert(ilist);
      map.commit();
      REQUIRE(map.size() == 11);
      for (auto it = ilist.begin(); it != ilist.end(); it++) REQUIRE(map.at(it->first) == it->second);

      map.insert(ilist); // "Re-insert" for coverage
    }

    SECTION("insert_or_assign (copy)") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // Two rounds: one for insert, another for assign
      uint256_t oldBal("93847329875983254");
      uint256_t newBal("38975489237598433");
      std::vector<std::pair<Address, uint256_t>> oldVals;
      std::vector<std::pair<Address, uint256_t>> newVals;
      for (uint8_t i = 0; i < 100; i++) { // inserting 100 values
        Address newAdd(Utils::randBytes(20));
        oldVals.emplace_back(std::make_pair(newAdd, oldBal));
        newVals.emplace_back(std::make_pair(newAdd, newBal));
      }

      // Insert and revert
      for (std::pair<Address, uint256_t> val : oldVals) map.insert_or_assign(val.first, val.second);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Insert and commit
      for (std::pair<Address, uint256_t> val : oldVals) map.insert_or_assign(val.first, val.second);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : oldVals) REQUIRE(map.at(val.first) == val.second);

      // Assign and revert
      for (std::pair<Address, uint256_t> val : newVals) map.insert_or_assign(val.first, val.second);
      map.revert();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : oldVals) REQUIRE(map.at(val.first) == val.second);

      // Assign and commit
      for (std::pair<Address, uint256_t> val : newVals) map.insert_or_assign(val.first, val.second);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : newVals) REQUIRE(map.at(val.first) == val.second);
    }

    SECTION("insert_or_assign (move)") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // Same logic, but calls the move function instead
      uint256_t oldBal("93847329875983254");
      uint256_t newBal("38975489237598433");
      std::vector<std::pair<Address, uint256_t>> oldVals;
      std::vector<std::pair<Address, uint256_t>> newVals;
      for (uint8_t i = 0; i < 100; i++) { // inserting 100 values
        Address newAdd(Utils::randBytes(20));
        oldVals.emplace_back(std::make_pair(newAdd, oldBal));
        newVals.emplace_back(std::make_pair(newAdd, newBal));
      }
      // We make copies because it'll all be moved, but we still need a reference to compare to
      std::vector<std::pair<Address, uint256_t>> oldVals1 = oldVals;
      std::vector<std::pair<Address, uint256_t>> oldVals2 = oldVals;
      std::vector<std::pair<Address, uint256_t>> newVals1 = newVals;
      std::vector<std::pair<Address, uint256_t>> newVals2 = newVals;

      // Insert and revert
      for (std::pair<Address, uint256_t> val : oldVals1) {
        map.insert_or_assign(std::move(val.first), std::move(val.second));
      }
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Insert and commit
      for (std::pair<Address, uint256_t> val : oldVals2) {
        map.insert_or_assign(std::move(val.first), std::move(val.second));
      }
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : oldVals) REQUIRE(map.at(val.first) == val.second);

      // Assign and revert
      for (std::pair<Address, uint256_t> val : newVals1) {
        map.insert_or_assign(std::move(val.first), std::move(val.second));
      }
      map.revert();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : oldVals) REQUIRE(map.at(val.first) == val.second);

      // Assign and commit
      for (std::pair<Address, uint256_t> val : newVals2) {
        map.insert_or_assign(std::move(val.first), std::move(val.second));
      }
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : newVals) REQUIRE(map.at(val.first) == val.second);
    }

    SECTION("insert_or_assign (copy+hint)") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // Same as insert(hint), again, for conscience's sake
      uint256_t oldBal("93847329875983254");
      uint256_t newBal("38975489237598433");
      std::vector<std::pair<Address, uint256_t>> oldVals;
      std::vector<std::pair<Address, uint256_t>> newVals;
      for (uint8_t i = 0; i < 100; i++) { // inserting 100 values
        Address newAdd(Utils::randBytes(20));
        oldVals.emplace_back(std::make_pair(newAdd, oldBal));
        newVals.emplace_back(std::make_pair(newAdd, newBal));
      }

      // Insert and revert
      for (std::pair<Address, uint256_t> val : oldVals) map.insert_or_assign(map.cbegin(), val.first, val.second);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Insert and commit
      for (std::pair<Address, uint256_t> val : oldVals) map.insert_or_assign(map.cbegin(), val.first, val.second);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : oldVals) REQUIRE(map.at(val.first) == val.second);

      // Assign and revert
      for (std::pair<Address, uint256_t> val : newVals) map.insert_or_assign(map.cbegin(), val.first, val.second);
      map.revert();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : oldVals) REQUIRE(map.at(val.first) == val.second);

      // Assign and commit
      for (std::pair<Address, uint256_t> val : newVals) map.insert_or_assign(map.cbegin(), val.first, val.second);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : newVals) REQUIRE(map.at(val.first) == val.second);
    }

    SECTION("insert_or_assign (move+hint)") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // Ditto (I know this is dumb but hey testing is testing)
      uint256_t oldBal("93847329875983254");
      uint256_t newBal("38975489237598433");
      std::vector<std::pair<Address, uint256_t>> oldVals;
      std::vector<std::pair<Address, uint256_t>> newVals;
      for (uint8_t i = 0; i < 100; i++) { // inserting 100 values
        Address newAdd(Utils::randBytes(20));
        oldVals.emplace_back(std::make_pair(newAdd, oldBal));
        newVals.emplace_back(std::make_pair(newAdd, newBal));
      }
      // We make copies because it'll all be moved, but we still need a reference to compare to
      std::vector<std::pair<Address, uint256_t>> oldVals1 = oldVals;
      std::vector<std::pair<Address, uint256_t>> oldVals2 = oldVals;
      std::vector<std::pair<Address, uint256_t>> newVals1 = newVals;
      std::vector<std::pair<Address, uint256_t>> newVals2 = newVals;

      // Insert and revert
      for (std::pair<Address, uint256_t> val : oldVals1) {
        map.insert_or_assign(map.cbegin(), std::move(val.first), std::move(val.second));
      }
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Insert and commit
      for (std::pair<Address, uint256_t> val : oldVals2) {
        map.insert_or_assign(map.cbegin(), std::move(val.first), std::move(val.second));
      }
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : oldVals) REQUIRE(map.at(val.first) == val.second);

      // Assign and revert
      for (std::pair<Address, uint256_t> val : newVals1) {
        map.insert_or_assign(map.cbegin(), std::move(val.first), std::move(val.second));
      }
      map.revert();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : oldVals) REQUIRE(map.at(val.first) == val.second);

      // Assign and commit
      for (std::pair<Address, uint256_t> val : newVals2) {
        map.insert_or_assign(map.cbegin(), std::move(val.first), std::move(val.second));
      }
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : newVals) REQUIRE(map.at(val.first) == val.second);
    }

    SECTION("emplace + emplace_hint") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // Same as insert but it's emplace... yadda yadda yadda...
      REQUIRE(map.emplace(std::make_pair(add0, bal0)).second == false);
      std::pair<Address, uint256_t> movePair = std::make_pair(add0, bal0);
      REQUIRE(map.emplace(std::move(movePair)).second == false);
      std::vector<std::pair<Address, uint256_t>> values;
      for (uint8_t i = 0; i < 100; i++) { // emplacing 100 values
        values.emplace_back(std::make_pair(Address(Utils::randBytes(20)), bal0));
      }

      // Mass emplace, then revert
      for (std::pair<Address, uint256_t> val : values) map.emplace(val);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass emplace, then commit
      for (std::pair<Address, uint256_t> val : values) map.emplace(val);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);

      map.clear(); map.insert(std::make_pair(add0, bal0)); map.commit(); // revert to starting map

      // Mass emplace with hint, then revert
      for (std::pair<Address, uint256_t> val : values) map.emplace_hint(map.cbegin(), val);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass emplace with hint, then commit
      for (std::pair<Address, uint256_t> val : values) map.emplace_hint(map.cbegin(), val);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);
    }

    SECTION("try_emplace (copy key + move key)") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // ...yadda yadda yadda but there's one extra step to test the
      // "do nothing if key exists" part ok I think we all get it by now
      std::vector<std::pair<Address, uint256_t>> values;
      for (uint8_t i = 0; i < 100; i++) { // emplacing 100 values
        values.emplace_back(std::make_pair(Address(Utils::randBytes(20)), bal0));
      }
      std::vector<std::pair<Address, uint256_t>> values1 = values; // copies for move ops
      std::vector<std::pair<Address, uint256_t>> values2 = values;
      std::vector<std::pair<Address, uint256_t>> values3 = values;

      // Mass emplace by key copy, then revert
      for (std::pair<Address, uint256_t> val : values) map.try_emplace(val.first, val.second);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass emplace by key copy, then commit
      for (std::pair<Address, uint256_t> val : values) map.try_emplace(val.first, val.second);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);

      // Mass emplace again, but confirm it's doing nothing
      for (std::pair<Address, uint256_t> val : values) {
        REQUIRE(map.try_emplace(val.first, val.second).second == false);
      }

      map.clear(); map.insert(std::make_pair(add0, bal0)); map.commit(); // revert to starting map

      // Mass emplace by key move, then revert
      for (std::pair<Address, uint256_t> val : values1) map.try_emplace(std::move(val.first), val.second);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass emplace by key move, then commit
      for (std::pair<Address, uint256_t> val : values2) map.try_emplace(std::move(val.first), val.second);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);

      // Mass emplace again, but confirm it's doing nothing
      for (std::pair<Address, uint256_t> val : values3) {
        REQUIRE(map.try_emplace(val.first, val.second).second == false);
      }
    }

    SECTION("try_emplace (copy key hint + move key hint)") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});

      // literally feeling like youtube id ILoWMEWd7Yk rn
      std::vector<std::pair<Address, uint256_t>> values;
      for (uint8_t i = 0; i < 100; i++) { // emplacing 100 values
        values.emplace_back(std::make_pair(Address(Utils::randBytes(20)), bal0));
      }
      std::vector<std::pair<Address, uint256_t>> values1 = values; // copies for move ops
      std::vector<std::pair<Address, uint256_t>> values2 = values;

      // Mass emplace by key copy, then revert
      for (std::pair<Address, uint256_t> val : values) map.try_emplace(map.cbegin(), val.first, val.second);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass emplace by key copy, then commit
      for (std::pair<Address, uint256_t> val : values) map.try_emplace(map.cbegin(), val.first, val.second);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);

      map.clear(); map.insert(std::make_pair(add0, bal0)); map.commit(); // revert to starting map

      // Mass emplace by key move, then revert
      for (std::pair<Address, uint256_t> val : values1) map.try_emplace(map.cbegin(), std::move(val.first), val.second);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(map.at(add0) == bal0);

      // Mass emplace by key move, then commit
      for (std::pair<Address, uint256_t> val : values2) map.try_emplace(map.cbegin(), std::move(val.first), val.second);
      map.commit();
      REQUIRE(map.size() == 101);
      for (std::pair<Address, uint256_t> val : values) REQUIRE(map.at(val.first) == val.second);
    }

    SECTION("erase") {
      Address add0(Utils::randBytes(20));
      uint256_t bal0("19283815712031512");
      SafeUnorderedMap<Address, uint256_t> map({{add0,bal0}});
      std::vector<std::pair<Address, uint256_t>> values;
      for (uint8_t i = 0; i < 100; i++) { // emplacing 100 values
        values.emplace_back(std::make_pair(Address(Utils::randBytes(20)), bal0));
      }
      map.insert(values.cbegin(), values.cend());
      map.commit();
      REQUIRE(map.size() == 101);

      // Erase a single key using an iterator
      std::pair<Address, uint256_t> firstVal = (*map.cbegin());
      map.erase(map.cbegin());
      map.revert();
      REQUIRE(map.size() == 101);
      REQUIRE((map.cbegin()->first == firstVal.first && map.cbegin()->second == firstVal.second));
      map.erase(map.cbegin());
      map.commit();
      REQUIRE(map.size() == 100);
      REQUIRE(!map.contains(firstVal.first));
      map[firstVal.first] = firstVal.second; map.commit(); REQUIRE(map.size() == 101); // Re-add the key for next test

      // Erase a single key using a value
      map.erase(add0);
      map.revert();
      REQUIRE(map.size() == 101);
      REQUIRE(map[add0] == bal0);
      map.erase(add0);
      map.commit();
      REQUIRE(map.size() == 100);
      REQUIRE(!map.contains(add0));

      // Erase a range of keys using iterators
      auto itB = map.cbegin();
      auto itE = map.cbegin();
      std::advance(itE, map.size() / 2); // Thanos snap, half the map is gone
      map.erase(itB, itE);
      map.revert();
      REQUIRE(map.size() == 100);
      itB = map.cbegin(); // Refresh iterators just in case
      itE = map.cbegin();
      std::advance(itE, map.size() / 2);
      map.erase(itB, itE);
      map.commit();
      REQUIRE(map.size() == 50);
    }
  }
}

namespace TSafeUnorderedMapRegression {
  using Map = SafeUnorderedMap<std::string, uint64_t>;
  using RawMap = boost::unordered_flat_map<std::string, uint64_t, SafeHash>;

  struct CountedValue {
    uint64_t value = 0;
    static inline size_t copies = 0;

    CountedValue() = default;
    explicit CountedValue(uint64_t current) : value(current) {}
    CountedValue(const CountedValue& other) : value(other.value) { ++copies; }
    CountedValue(CountedValue&& other) noexcept : value(other.value) {}
    CountedValue& operator=(const CountedValue& other) {
      value = other.value;
      ++copies;
      return *this;
    }
    CountedValue& operator=(CountedValue&& other) noexcept {
      value = other.value;
      return *this;
    }
    bool operator==(const CountedValue&) const = default;
  };

  struct ThrowOnMarkerCopy {
    uint64_t value = 0;
    static inline std::function<bool()> atInsertedKey;

    ThrowOnMarkerCopy() = default;
    explicit ThrowOnMarkerCopy(uint64_t current) : value(current) {}
    ThrowOnMarkerCopy(const ThrowOnMarkerCopy& other) : value(other.value) {
      if (atInsertedKey && atInsertedKey()) throw std::runtime_error("new-key marker copy");
    }
    ThrowOnMarkerCopy(ThrowOnMarkerCopy&&) noexcept = default;
    ThrowOnMarkerCopy& operator=(const ThrowOnMarkerCopy&) = default;
    ThrowOnMarkerCopy& operator=(ThrowOnMarkerCopy&&) noexcept = default;
    bool operator==(const ThrowOnMarkerCopy&) const = default;
  };

  // SafeHash's pair overload uses boost::hash_combine on its second component.
  size_t hash_value(const ThrowOnMarkerCopy& value) noexcept { return value.value; }

  using FaultKey = std::pair<uint64_t, ThrowOnMarkerCopy>;
  using FaultMap = SafeUnorderedMap<FaultKey, uint64_t>;
  using FaultRawMap = boost::unordered_flat_map<FaultKey, uint64_t, SafeHash>;

  template <typename Operation> void requireMarkerFailureRestoresEmpty(Operation&& operation) {
    FaultMap map;
    const FaultKey key{7, ThrowOnMarkerCopy(11)};
    bool reachedInsertedKey = false;
    ThrowOnMarkerCopy::atInsertedKey = [&] {
      const bool inserted = map.size() == 1 && map.contains(key);
      reachedInsertedKey |= inserted;
      return inserted;
    };
    bool caught = false;
    try {
      operation(map, key);
    } catch (const std::runtime_error&) {
      caught = true;
    } catch (...) {
      ThrowOnMarkerCopy::atInsertedKey = {};
      throw;
    }
    ThrowOnMarkerCopy::atInsertedKey = {};
    REQUIRE(caught);
    REQUIRE(reachedInsertedKey); // fault was after live insertion, during marker key copy
    REQUIRE(map.empty()); // iterator erase completed without another key copy
    map.revert();
    REQUIRE(map.empty());
  }

  template <typename Operation> void requireForwardedPairPrejournals(Operation&& operation) {
    static_assert(std::is_same_v<FaultRawMap::init_type, std::pair<FaultKey, uint64_t>>);
    FaultMap map;
    const FaultKey key{7, ThrowOnMarkerCopy(11)};
    bool copiedAfterInsertion = false;
    ThrowOnMarkerCopy::atInsertedKey = [&] {
      const bool inserted = map.size() == 1 && map.contains(key);
      copiedAfterInsertion |= inserted;
      return inserted;
    };
    try {
      operation(map, key);
    } catch (...) {
      ThrowOnMarkerCopy::atInsertedKey = {};
      throw;
    }
    ThrowOnMarkerCopy::atInsertedKey = {};
    REQUIRE_FALSE(copiedAfterInsertion);
    REQUIRE(map.contains(key));
    map.revert();
    REQUIRE(map.empty());
  }

  void requireMapEquals(
    const Map& actual, const std::unordered_map<std::string, uint64_t>& expected
  ) {
    REQUIRE(actual.size() == expected.size());
    for (const auto& [key, value] : expected) {
      const auto it = actual.find(key);
      REQUIRE(it != actual.cend());
      REQUIRE(it->second == value);
    }
  }

  TEST_CASE(
    "SafeUnorderedMap empty mutable begin returns end",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-empty-begin]"
  ) {
    Map map;
    REQUIRE(map.begin() == map.end());
    map.revert();
    REQUIRE(map.empty());
  }

  TEST_CASE(
    "SafeUnorderedMap insertion marker failures leave no unjournaled key",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-marker-fault]"
  ) {
    SECTION("lvalue insert") {
      requireMarkerFailureRestoresEmpty([](FaultMap& map, const FaultKey& key) {
        const FaultRawMap::value_type value{key, 1};
        map.insert(value);
      });
    }
    SECTION("rvalue insert") {
      requireMarkerFailureRestoresEmpty([](FaultMap& map, const FaultKey& key) {
        FaultRawMap::value_type value{key, 1};
        map.insert(std::move(value));
      });
    }
    SECTION("forwarded pair dispatches to prejournaled init_type") {
      requireForwardedPairPrejournals([](FaultMap& map, const FaultKey& key) {
        std::pair<FaultKey, uint64_t> value{key, 1};
        map.insert(std::move(value));
      });
    }
    SECTION("hinted lvalue insert") {
      requireMarkerFailureRestoresEmpty([](FaultMap& map, const FaultKey& key) {
        const FaultRawMap::value_type value{key, 1};
        map.insert(map.cbegin(), value);
      });
    }
    SECTION("hinted rvalue insert") {
      requireMarkerFailureRestoresEmpty([](FaultMap& map, const FaultKey& key) {
        FaultRawMap::value_type value{key, 1};
        map.insert(map.cbegin(), std::move(value));
      });
    }
    SECTION("hinted forwarded pair dispatches to prejournaled init_type") {
      requireForwardedPairPrejournals([](FaultMap& map, const FaultKey& key) {
        std::pair<FaultKey, uint64_t> value{key, 1};
        map.insert(map.cbegin(), std::move(value));
      });
    }
    SECTION("emplace") {
      requireMarkerFailureRestoresEmpty([](FaultMap& map, const FaultKey& key) {
        map.emplace(key, 1);
      });
    }
    SECTION("emplace hint") {
      requireMarkerFailureRestoresEmpty([](FaultMap& map, const FaultKey& key) {
        map.emplace_hint(map.cbegin(), key, 1);
      });
    }
    SECTION("lvalue try emplace") {
      requireMarkerFailureRestoresEmpty([](FaultMap& map, const FaultKey& key) {
        map.try_emplace(key, 1);
      });
    }
  }

  TEST_CASE(
    "SafeUnorderedMap registration failure erases a just-inserted key",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-registration-fault]"
  ) {
    DynamicContract owner(
      "SafeUnorderedMapFaultOwner", Address(Utils::randBytes(20)),
      Address(Utils::randBytes(20)), uint64_t(1)
    );
    Map map(&owner);
    map.enableRegister();
    const std::string key = "created";
    REQUIRE_THROWS_AS(map.try_emplace(key, 1), DynamicException);
    REQUIRE(map.empty());
    map.revert();
    REQUIRE(map.empty());
  }

  TEST_CASE(
    "SafeUnorderedMap mutable iteration snapshots progression",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-iterator-progression]"
  ) {
    Map map({{"alpha", 1}, {"beta", 2}, {"gamma", 3}});
    const auto before = map.get();

    for (auto it = map.begin(); it != map.end(); ++it) it->second += 100;
    map.revert();

    REQUIRE(map == before);
  }

  TEST_CASE(
    "SafeUnorderedMap mutable find snapshots iterator progression",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-find-progression]"
  ) {
    Map map({{"alpha", 1}, {"beta", 2}, {"gamma", 3}});
    const auto before = map.get();
    auto first = map.cbegin();
    REQUIRE(first != map.cend());
    const std::string firstKey = first->first;
    auto it = map.find(firstKey);
    REQUIRE(it != map.end());
    ++it;
    REQUIRE(it != map.end());
    it->second += 100;

    map.revert();
    REQUIRE(map == before);
  }

  TEST_CASE(
    "SafeUnorderedMap duplicate init_type insertion returns a rollback-safe iterator",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-init-existing-iterator]"
  ) {
    Map map({{"existing", 7}, {"other", 9}});
    const auto before = map.get();

    RawMap::init_type duplicate{"existing", 99};
    auto duplicateResult = map.insert(std::move(duplicate));
    REQUIRE_FALSE(duplicateResult.second);
    duplicateResult.first->second = 70;
    map.revert();
    REQUIRE(map == before);
  }

  TEST_CASE(
    "SafeUnorderedMap new init_type iterator progression is rollback-safe",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-init-new-progression]"
  ) {
    Map map({{"existing", 7}, {"other", 9}});
    bool progressedIntoExisting = false;

    for (size_t attempt = 0; attempt < 1024 && !progressedIntoExisting; ++attempt) {
      const auto before = map.get();
      RawMap::init_type inserted{"created-" + std::to_string(attempt), 11};
      auto insertedResult = map.insert(std::move(inserted));
      REQUIRE(insertedResult.second);
      insertedResult.first->second = 12;
      auto next = insertedResult.first;
      ++next;
      if (next != map.end()) {
        next->second += 200;
        progressedIntoExisting = true;
        map.revert();
        REQUIRE(map == before);
      } else {
        // Grow the table deterministically until Boost exposes a successor for
        // a newly inserted element; each terminal insertion is a completed
        // transaction and must not leave undo state behind.
        map.commit();
      }
    }
    REQUIRE(progressedIntoExisting);
  }

  TEST_CASE(
    "SafeUnorderedMap rvalue try_emplace journals before moving the key",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-move-key]"
  ) {
    Map map({{"existing", 7}});
    std::string key = "move-observable-key";
    const auto result = map.try_emplace(std::move(key), 42);
    REQUIRE(result.second);
    REQUIRE(map.contains("move-observable-key"));

    map.revert();
    REQUIRE_FALSE(map.contains("move-observable-key"));
    REQUIRE_FALSE(map.contains(""));
    REQUIRE(std::as_const(map).at("existing") == 7);
  }

  TEST_CASE(
    "SafeUnorderedMap hint insertions distinguish duplicates from new keys",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-hint-regression]"
  ) {
    SECTION("copy value hint") {
      Map map({{"existing", 7}});
      RawMap::value_type duplicate{"existing", 99};
      REQUIRE(map.insert(map.cbegin(), duplicate)->second == 7);
      map.revert();
      REQUIRE(std::as_const(map).at("existing") == 7);
    }

    SECTION("moved value hint") {
      Map map({{"existing", 7}});
      RawMap::value_type duplicate{"existing", 99};
      REQUIRE(map.insert(map.cbegin(), std::move(duplicate))->second == 7);
      map.revert();
      REQUIRE(std::as_const(map).at("existing") == 7);
    }

    SECTION("forwarded pair hint") {
      Map map({{"existing", 7}});
      std::pair<std::string, uint64_t> duplicate{"existing", 99};
      REQUIRE(map.insert(map.cbegin(), duplicate)->second == 7);
      map.revert();
      REQUIRE(std::as_const(map).at("existing") == 7);
    }

    SECTION("init_type hint") {
      Map map({{"existing", 7}});
      RawMap::init_type duplicate{"existing", 99};
      REQUIRE(map.insert(map.cbegin(), std::move(duplicate))->second == 7);
      map.revert();
      REQUIRE(std::as_const(map).at("existing") == 7);
    }

    SECTION("emplace hint") {
      Map map({{"existing", 7}});
      REQUIRE(map.emplace_hint(map.cbegin(), "existing", 99)->second == 7);
      map.revert();
      REQUIRE(std::as_const(map).at("existing") == 7);
    }

    SECTION("try_emplace copy and moved-key hints") {
      Map map({{"existing", 7}});
      REQUIRE(map.try_emplace(map.cbegin(), std::string("created-copy"), 8)->second == 8);
      std::string moved = "created-move";
      REQUIRE(map.try_emplace(map.cbegin(), std::move(moved), 9)->second == 9);
      map.revert();
      REQUIRE(map.size() == 1);
      REQUIRE(std::as_const(map).at("existing") == 7);
    }
  }

  TEST_CASE(
    "SafeUnorderedMap bounded sequences match a reference map",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-model-regression]"
  ) {
    Map map({{"key-0", 10}, {"key-1", 20}, {"key-2", 30}});
    std::unordered_map<std::string, uint64_t> reference{
      {"key-0", 10}, {"key-1", 20}, {"key-2", 30}
    };
    std::mt19937_64 random(0x534146454d4150ULL);

    for (size_t round = 0; round < 64; ++round) {
      auto nextReference = reference;
      const std::string key = "key-" + std::to_string(random() % 8);
      const uint64_t value = random();
      switch (random() % 5) {
        case 0:
          map.insert_or_assign(key, value);
          nextReference.insert_or_assign(key, value);
          break;
        case 1:
          map.try_emplace(map.cbegin(), key, value);
          nextReference.try_emplace(key, value);
          break;
        case 2: {
          std::pair<std::string, uint64_t> item{key, value};
          map.insert(map.cbegin(), item);
          nextReference.insert(item);
          break;
        }
        case 3:
          if (auto it = map.find(key); it != map.end()) {
            it->second ^= value;
            nextReference.at(key) ^= value;
          }
          break;
        case 4:
          for (auto it = map.begin(); it != map.end(); ++it) it->second += 1;
          for (auto& [unused, current] : nextReference) current += 1;
          break;
      }

      if ((random() & 1U) == 0) {
        map.revert();
      } else {
        map.commit();
        reference = std::move(nextReference);
      }
      requireMapEquals(map, reference);
    }
  }

  TEST_CASE(
    "SafeUnorderedMap mixed operations retain each transaction start state",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-multioperation]"
  ) {
    Map map({{"key-0", 10}, {"key-1", 20}, {"key-2", 30}});
    std::unordered_map<std::string, uint64_t> reference{
      {"key-0", 10}, {"key-1", 20}, {"key-2", 30}
    };
    std::mt19937_64 random(0x4d495845444d4150ULL);

    for (size_t round = 0; round < 64; ++round) {
      const auto start = reference;
      auto next = start;
      switch (round % 4) {
        case 0: {
          map.insert_or_assign("key-0", 100 + round);
          next.insert_or_assign("key-0", 100 + round);
          map.find("key-0")->second += 3;
          next.at("key-0") += 3;
          for (auto it = map.begin(); it != map.end(); ++it) ++it->second;
          for (auto& [key, value] : next) ++value;
          RawMap::init_type duplicate{"key-0", 999};
          auto result = map.insert(std::move(duplicate));
          REQUIRE_FALSE(result.second);
          result.first->second ^= 7;
          next.at("key-0") ^= 7;
          break;
        }
        case 1: {
          const std::string created = "created-" + std::to_string(round);
          REQUIRE(map.try_emplace(std::string(created), 40).second);
          next.try_emplace(created, 40);
          map.find(created)->second += 2;
          next.at(created) += 2;
          REQUIRE(map.erase(created) == 1);
          next.erase(created);
          map.insert_or_assign(created, 55);
          next.insert_or_assign(created, 55);
          map.at(created) += 4;
          next.at(created) += 4;
          RawMap::value_type duplicate{created, 999};
          REQUIRE(map.insert(map.cbegin(), duplicate)->second == next.at(created));
          REQUIRE(map.emplace_hint(map.cbegin(), created, 999)->second == next.at(created));
          REQUIRE(map.try_emplace(map.cbegin(), created, 999)->second == next.at(created));
          break;
        }
        case 2: {
          map.erase("key-1");
          next.erase("key-1");
          map.insert_or_assign("key-1", 70 + round);
          next.insert_or_assign("key-1", 70 + round);
          map.clear();
          next.clear();
          map.try_emplace("key-0", 5 + round);
          next.try_emplace("key-0", 5 + round);
          map["key-0"] += 3;
          next.at("key-0") += 3;
          map.at("key-0") += 2;
          next.at("key-0") += 2;
          break;
        }
        case 3: {
          for (size_t operation = 0; operation < 8; ++operation) {
            const auto key = "key-" + std::to_string(random() % 8);
            const uint64_t value = random() % 1000;
            switch (random() % 6) {
              case 0:
                map.insert_or_assign(key, value);
                next.insert_or_assign(key, value);
                break;
              case 1:
                map.try_emplace(map.cbegin(), key, value);
                next.try_emplace(key, value);
                break;
              case 2: {
                std::pair<std::string, uint64_t> item{key, value};
                map.insert(map.cbegin(), item);
                next.insert(item);
                break;
              }
              case 3:
                if (auto it = map.find(key); it != map.cend()) {
                  it->second ^= value;
                  next.at(key) ^= value;
                }
                break;
              case 4:
                map.erase(key);
                next.erase(key);
                break;
              case 5:
                if (!next.empty()) {
                  for (auto it = map.begin(); it != map.end(); ++it) ++it->second;
                  for (auto& [unused, current] : next) ++current;
                }
                break;
            }
          }
          break;
        }
      }

      requireMapEquals(map, next); // independently updated live state, before finalization
      if ((round / 4) % 2 == 0) {
        map.revert();
        requireMapEquals(map, start);
      } else {
        map.commit();
        reference = std::move(next);
        requireMapEquals(map, reference);
      }
    }
  }

  TEST_CASE(
    "SafeUnorderedMap starts a fresh iterator snapshot after commit and revert",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-snapshot-lifecycle]"
  ) {
    Map map({{"alpha", 1}, {"beta", 2}, {"gamma", 3}});
    const auto original = map.get();

    for (auto it = map.begin(); it != map.end(); ++it) it->second += 10;
    map.revert();
    REQUIRE(map == original);

    for (auto it = map.begin(); it != map.end(); ++it) it->second += 20;
    map.commit();
    const auto committed = map.get();
    REQUIRE(committed != original);

    for (auto it = map.begin(); it != map.end(); ++it) it->second += 30;
    map.revert();
    REQUIRE(map == committed);
  }

  TEST_CASE(
    "SafeUnorderedMap whole-map iterator snapshots stay within a bounded workload",
    "[unit][safevars][safeunorderedmap][undo-regression][undo-noncrash-regression][undo-resource-bound]"
  ) {
    constexpr size_t entryCount = 1024;
    constexpr size_t repeatedAliases = 32;
    SafeUnorderedMap<std::string, CountedValue> map;
    for (size_t i = 0; i < entryCount; ++i) {
      map.try_emplace("resource-key-" + std::to_string(i), CountedValue(i));
    }
    map.commit();
    CountedValue::copies = 0; // exclude fixture construction and reference setup

    auto first = map.find("resource-key-0");
    REQUIRE(first != map.cend());
    REQUIRE(CountedValue::copies == entryCount);
    CountedValue::copies = 0;

    for (size_t i = 0; i < repeatedAliases; ++i) {
      auto it = map.find("resource-key-" + std::to_string(i));
      REQUIRE(it != map.cend());
      it->second.value += entryCount;
    }
    for (auto it = map.begin(); it != map.end(); ++it) ++it->second.value;
    REQUIRE(CountedValue::copies == 0); // no recopy of retained first states

    map.revert();
    REQUIRE(CountedValue::copies <= entryCount); // at most one restore copy per entry
    for (size_t i = 0; i < entryCount; ++i) {
      REQUIRE(std::as_const(map).at("resource-key-" + std::to_string(i)).value == i);
    }
    // Mutable acquisition traverses O(N * A) entries; this bound measures
    // scalar value copies only, not lookup work or deep generic mapped values.
  }

  TEST_CASE(
    "SafeUnorderedMap mutable aliases enroll before escaping to a host",
    "[unit][safevars][safeunorderedmap][undo-edge]"
  ) {
    DynamicContract owner(
      "SafeUnorderedMapEdgeOwner", Address(Utils::randBytes(20)),
      Address(Utils::randBytes(20)), uint64_t(1)
    );
    RawMap initial{{"present", 4}, {"other", 9}};
    Map map(&owner, initial);
    map.enableRegister();

    // This owner has no host. Const reads are legal; obtaining a mutable alias
    // must attempt host enrollment, which throws before the alias escapes.
    REQUIRE(std::as_const(map).find("present") != map.cend());
    REQUIRE(std::as_const(map).find("absent") == map.cend());
    SECTION("mutable find") {
      REQUIRE_THROWS_AS(map.find("present"), DynamicException);
    }
    SECTION("duplicate init_type returns a mutable iterator") {
      RawMap::init_type duplicate{"present", 99};
      REQUIRE_THROWS_AS(map.insert(std::move(duplicate)), DynamicException);
    }
    REQUIRE(map == initial);
    map.revert();
    REQUIRE(map == initial);
  }

  TEST_CASE(
    "SafeUnorderedMap restores nested values after a mixed-operation failure",
    "[unit][safevars][safeunorderedmap][undo-edge]"
  ) {
    using DeepRawMap = boost::unordered_flat_map<std::string, std::vector<uint64_t>, SafeHash>;
    using DeepMap = SafeUnorderedMap<std::string, std::vector<uint64_t>>;
    DeepRawMap initial;
    initial.try_emplace("alpha", std::vector<uint64_t>{1, 2});
    initial.try_emplace("beta", std::vector<uint64_t>{3});
    initial.try_emplace("gamma", std::vector<uint64_t>{4, 5, 6});
    DeepMap map(initial);
    const auto before = map.get();
    bool failureInjected = false;

    try {
      map.insert_or_assign(std::string("alpha"), std::vector<uint64_t>{7, 8});
      for (auto it = map.begin(); it != map.end(); ++it) it->second.push_back(90);
      DeepRawMap::init_type duplicate{"beta", std::vector<uint64_t>{99}};
      const auto result = map.insert(std::move(duplicate));
      REQUIRE_FALSE(result.second);
      result.first->second.push_back(91);
      map.try_emplace(std::string("created"), std::vector<uint64_t>{10});
      REQUIRE(map.size() == 4);
      failureInjected = true;
      throw std::runtime_error("simulated transaction failure");
    } catch (const std::runtime_error&) {
      REQUIRE(failureInjected);
      map.revert();
    }

    REQUIRE(failureInjected);
    REQUIRE(map == before);
    REQUIRE_FALSE(map.contains("created"));
  }

  // Minimal single-pass pair source. Copies share one traversal position, so a
  // second pass over the same range observes only the end sentinel. This models
  // stream/socket-style sources whose entries cannot be replayed.
  class SinglePassPairSource {
   public:
    using value_type = std::pair<std::string, uint64_t>;
    using difference_type = std::ptrdiff_t;
    using pointer = const value_type*;
    using reference = const value_type&;
    using iterator_category = std::input_iterator_tag;

    struct State {
      std::vector<value_type> values;
      size_t index = 0;
      size_t dereferences = 0;
      size_t throwAtIndex = std::numeric_limits<size_t>::max();
    };

    class Iterator {
     public:
      Iterator() = default;
      explicit Iterator(std::shared_ptr<State> state) : state_(std::move(state)) {}

      reference operator*() const {
        if (held_) return *held_;
        if (state_->index >= state_->throwAtIndex) {
          throw std::runtime_error("injected single-pass iterator failure");
        }
        ++state_->dereferences;
        return state_->values[state_->index];
      }
      pointer operator->() const { return &**this; }
      Iterator& operator++() { ++state_->index; return *this; }
      Iterator operator++(int) {
        Iterator previous(*this);
        previous.held_ = **this;
        ++*this;
        return previous;
      }
      bool operator==(const Iterator& other) const {
        if (!state_ || !other.state_) return !state_ && !other.state_;
        return state_ == other.state_ && state_->index == state_->values.size();
      }
      bool operator!=(const Iterator& other) const { return !(*this == other); }

     private:
      std::shared_ptr<State> state_;
      std::optional<value_type> held_;
    };

    explicit SinglePassPairSource(
      std::vector<value_type> values,
      size_t throwAtIndex = std::numeric_limits<size_t>::max()
    ) : state_(std::make_shared<State>()) {
      state_->values = std::move(values);
      state_->throwAtIndex = throwAtIndex;
    }

    Iterator begin() const { return Iterator(state_); }
    Iterator end() const { return Iterator(state_); }
    size_t dereferences() const { return state_->dereferences; }

   private:
    std::shared_ptr<State> state_;
  };

  TEST_CASE(
    "SafeUnorderedMap consumes a single-pass pair range exactly once",
    "[safeunorderedmap-single-pass-range]"
  ) {
    Map map({{"existing", 7}, {"other", 9}});
    const auto before = map.get();
    std::unordered_map<std::string, uint64_t> beforeReference{
      {"existing", 7}, {"other", 9}
    };
    std::unordered_map<std::string, uint64_t> reference{
      {"existing", 7}, {"other", 9}, {"created-a", 1}, {"created-b", 2}
    };
    SinglePassPairSource source({
      {"created-a", 1}, {"existing", 99}, {"created-b", 2}
    });

    map.insert(source.begin(), source.end());

    requireMapEquals(map, reference); // independent live-state reference
    REQUIRE(source.dereferences() == 3); // one dereference per source entry
    map.revert();
    requireMapEquals(map, beforeReference);
    REQUIRE(map == before);
  }

  TEST_CASE(
    "SafeUnorderedMap range duplicates retain first values and journal absent aliases",
    "[safeunorderedmap-single-pass-range]"
  ) {
    Map map({{"existing", 7}});
    const auto before = map.get();
    SinglePassPairSource source({
      {"existing", 99}, {"existing", 98}, {"created", 1}, {"created", 2}
    });

    map.insert(source.begin(), source.end());

    REQUIRE(map.size() == 2);
    REQUIRE(std::as_const(map).at("existing") == 7); // duplicates keep current value
    REQUIRE(std::as_const(map).at("created") == 1); // first alias wins
    map.revert();
    REQUIRE(map == before);
    REQUIRE_FALSE(map.contains("created"));
  }

  TEST_CASE(
    "SafeUnorderedMap range iterator failure leaves only journaled keys",
    "[safeunorderedmap-single-pass-range]"
  ) {
    Map map({{"existing", 7}});
    const auto before = map.get();
    SinglePassPairSource source(
      {{"created-a", 1}, {"created-b", 2}, {"created-c", 3}}, 2
    );
    bool caught = false;
    try {
      map.insert(source.begin(), source.end());
    } catch (const std::runtime_error&) {
      caught = true;
    }
    REQUIRE(caught);
    REQUIRE(map.size() == 3); // existing plus the two staged entries
    REQUIRE(std::as_const(map).at("created-a") == 1);
    REQUIRE(std::as_const(map).at("created-b") == 2);
    REQUIRE_FALSE(map.contains("created-c"));
    map.revert();
    REQUIRE(map == before);
    REQUIRE_FALSE(map.contains("created-a"));
  }

  TEST_CASE(
    "SafeUnorderedMap range insertion still accepts multipass iterators",
    "[safeunorderedmap-single-pass-range]"
  ) {
    Map map({{"existing", 7}});
    const auto before = map.get();
    std::vector<RawMap::init_type> entries{
      {"multi-a", 1}, {"existing", 99}, {"multi-b", 2}
    };

    map.insert(entries.begin(), entries.end());

    REQUIRE(map.size() == 3);
    REQUIRE(std::as_const(map).at("existing") == 7);
    REQUIRE(std::as_const(map).at("multi-a") == 1);
    REQUIRE(std::as_const(map).at("multi-b") == 2);
    map.revert();
    REQUIRE(map == before);
  }

  TEST_CASE(
    "SafeUnorderedMap initializer-list insertion remains rollback-safe",
    "[safeunorderedmap-single-pass-range]"
  ) {
    Map map({{"existing", 7}});
    const auto before = map.get();

    map.insert({{"list-a", 1}, {"existing", 99}, {"list-b", 2}});

    REQUIRE(map.size() == 3);
    REQUIRE(std::as_const(map).at("existing") == 7);
    REQUIRE(std::as_const(map).at("list-a") == 1);
    REQUIRE(std::as_const(map).at("list-b") == 2);
    map.revert();
    REQUIRE(map == before);
  }

  TEST_CASE(
    "SafeUnorderedMap empty and committed range insertions stay consistent",
    "[safeunorderedmap-single-pass-range]"
  ) {
    SECTION("empty source is a no-op") {
      Map map({{"only", 1}});
      const auto before = map.get();
      SinglePassPairSource source({});
      map.insert(source.begin(), source.end());
      REQUIRE(map == before);
      map.revert();
      REQUIRE(map == before);
    }

    SECTION("empty map accepts three single-pass entries") {
      Map map;
      SinglePassPairSource source({{"one", 1}, {"two", 2}, {"three", 3}});
      map.insert(source.begin(), source.end());
      REQUIRE(map.size() == 3);
      REQUIRE(std::as_const(map).at("three") == 3);
      map.revert();
      REQUIRE(map.empty());
    }

    SECTION("commit makes a single-pass insertion durable") {
      Map map({{"existing", 7}});
      SinglePassPairSource source(
        {{"committed-a", 1}, {"existing", 99}, {"committed-b", 2}}
      );
      map.insert(source.begin(), source.end());
      REQUIRE(map.size() == 3);
      map.commit();
      const auto committed = map.get();
      map.revert();
      REQUIRE(map == committed);
      REQUIRE(std::as_const(map).at("committed-a") == 1);
      REQUIRE(std::as_const(map).at("committed-b") == 2);
      REQUIRE(std::as_const(map).at("existing") == 7);
    }
  }

  TEST_CASE(
    "SafeUnorderedMap retained references roll back to the latest commit",
    "[unit][safevars][safeunorderedmap][final-map-edge]"
  ) {
    constexpr uint64_t key = 47;
    SafeUnorderedMap<uint64_t, int> map({{key, 13}});
    SafeUnorderedMap<uint64_t, int> control({{key, 13}});
    int& retained = map.at(key);
    map.commit();
    control.commit();

    for (const int committed : {37, 61}) {
      CAPTURE(committed);
      retained = committed;
      control.at(key) = committed;
      map.commit();
      control.commit();
      REQUIRE(std::as_const(map).at(key) == committed);
      REQUIRE(std::as_const(control).at(key) == committed);

      const int pending = -committed;
      retained = pending;
      control.at(key) = pending;
      REQUIRE(std::as_const(map).at(key) == pending);
      REQUIRE(std::as_const(control).at(key) == pending);
      map.revert();
      control.revert();

      CHECK(std::as_const(control).at(key) == committed);
      CHECK(std::as_const(map).at(key) == committed);
    }
  }
}

