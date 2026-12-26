/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/variables/safebool.h"
#include "contract/dynamiccontract.h"

namespace TSafeBool {
  TEST_CASE("SafeBool class", "[unit][safevars][safebool]") {
    SECTION("Constructor") {
      SafeBool bT(true);
      SafeBool bTc(bT);
      SafeBool bF; // false by default
      SafeBool bF2(false);
      SafeBool bFc(bF);
      // operator bool()
      REQUIRE(bT);
      REQUIRE(bTc);
      REQUIRE(!bF);
      REQUIRE(!bF2);
      REQUIRE(!bFc);
      // operator==
      REQUIRE(bT == true);
      REQUIRE(bTc == true);
      REQUIRE(bF == false);
      REQUIRE(bF2 == false);
      REQUIRE(bFc == false);
      REQUIRE(bTc == bT);
      REQUIRE(bFc == bF);
    }

    SECTION("operator=") {
      SafeBool sb1;
      SafeBool sb2;
      SafeBool sb3;
      // Set a value and revert - result should be default value at construction (false)
      sb1 = true;
      sb1.revert();
      REQUIRE(!sb1);
      // Set a value and commit - result should be the set value
      sb1 = true;
      sb1.commit();
      REQUIRE(sb1);
      // Set another value and revert - result should be the previous value
      sb1 = false;
      sb1.revert();
      REQUIRE(sb1);
      // Copy a value and revert - result should be default value at construction (false)
      sb2 = sb1;
      sb2.revert();
      REQUIRE(!sb2);
      // Copy a value and commit - result should be the set value
      sb2 = sb1;
      sb2.commit();
      REQUIRE(sb2);
      // Copy another value and revert - result should be the previous value
      sb2 = sb3;
      sb2.revert();
      REQUIRE(sb2);
    }
  }
}

// Copy construction must create an independent, ownerless local value whose
// rollback baseline is the source's CURRENT value at copy time. The baseline
// bug copied the source's stale transaction-start snapshot instead, so a copy
// taken after an uncommitted mutation reverted to a value it never held.
TEST_CASE("SafeBool copy snapshots the copied current value", "[unit][safevars][safebool][safebool-copy-snapshot]") {
  SECTION("copy after an uncommitted mutation reverts to the copied current value") {
    SafeBool source(false);
    source = true; // value_ is true while the uncommitted baseline stays false
    SafeBool copy(source); // ownerless local copy
    copy = false;
    copy.revert();
    REQUIRE(copy == true); // baseline bug yields false here
    REQUIRE(source == true);
    source.revert();
    REQUIRE(source == false);
  }

  SECTION("pristine copy baseline") {
    SafeBool source(false);
    SafeBool copy(source);
    copy = true;
    copy.revert();
    REQUIRE(copy == false);
    REQUIRE(source == false);
  }

  SECTION("copy after source commit") {
    SafeBool source(false);
    source = true;
    source.commit();
    SafeBool copy(source);
    copy = false;
    copy.revert();
    REQUIRE(copy == true);
    REQUIRE(source == true);
  }

  SECTION("copy after source revert") {
    SafeBool source(false);
    source = true;
    source.revert();
    SafeBool copy(source);
    copy = true;
    copy.revert();
    REQUIRE(copy == false);
    REQUIRE(source == false);
  }

  SECTION("local copy commit and revert") {
    SafeBool source(false);
    source = true;
    SafeBool copy(source);
    copy = false;
    copy.commit();
    REQUIRE(copy == false);
    copy = true;
    copy.revert();
    REQUIRE(copy == false);
    REQUIRE(source == true);
  }

  SECTION("owner-backed original commit and revert") {
    DynamicContract owner(
      "SafeBoolCopySnapshotOwner", Address(Utils::randBytes(20)),
      Address(Utils::randBytes(20)), uint64_t(1)
    );
    SafeBool owned(&owner, false);
    owned = true;
    owned.commit();
    REQUIRE(owned == true);
    owned = false;
    owned.revert();
    REQUIRE(owned == true);
    // The copy of an owner-backed value is independent and ownerless.
    SafeBool copy(owned);
    REQUIRE(copy == true);
    copy = false;
    copy.commit();
    REQUIRE(copy == false);
    REQUIRE(owned == true);
  }
}
