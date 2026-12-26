/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/variables/safetuple.h"

namespace TSafeTuple {
  TEST_CASE("SafeTuple Class", "[unit][safevars][safetuple]") {
    SECTION("Constructor") {
      SafeTuple<int, double, std::string> emptyTup;
      SafeTuple<int, double, std::string> tup(std::make_tuple(10, 1.0, "aaa"));
      std::tuple<int, double, std::string> tupRaw(std::make_tuple(20, 2.0, "bbb"));
      SafeTuple<int, double, std::string> tup2(std::move(tupRaw));
      SafeTuple<int, double, std::string> copyTup(tup);
      SafeTuple<int, double, std::string> copyTup2(tup);
      SafeTuple<int, double, std::string> moveTup(std::move(copyTup2));
      SafeTuple<int, double> pairTup(std::make_pair(1000, 100.0));
      REQUIRE(copyTup == tup);
      REQUIRE(moveTup == tup);
      REQUIRE(get<0>(tup) == 10);
      REQUIRE(get<1>(tup) == 1.0);
      REQUIRE(get<2>(tup) == "aaa");
      REQUIRE(get<0>(tup2) == 20);
      REQUIRE(get<1>(tup2) == 2.0);
      REQUIRE(get<2>(tup2) == "bbb");
      REQUIRE(get<0>(pairTup) == 1000);
      REQUIRE(get<1>(pairTup) == 100.0);
    }

    SECTION("get") {
      SafeTuple<int, double, std::string> tup(std::make_tuple(10, 1.0, "aaa"));
      // non-member const get (get<i>(std::as_const(tup)))
      int i = get<0>(std::as_const(tup));
      REQUIRE((i == 10 && get<0>(std::as_const(tup)) == 10));
      // non-member non-const get (get<i>(tup))
      get<0>(tup) = 20;
      get<1>(tup) = 2.0;
      get<2>(tup) = "bbb";
      tup.revert();
      REQUIRE(get<0>(std::as_const(tup)) == 10);
      REQUIRE(get<1>(std::as_const(tup)) == 1.0);
      REQUIRE(get<2>(std::as_const(tup)) == "aaa");
      get<0>(tup) = 20;
      get<1>(tup) = 2.0;
      get<2>(tup) = "bbb";
      tup.commit();
      REQUIRE(get<0>(std::as_const(tup)) == 20);
      REQUIRE(get<1>(std::as_const(tup)) == 2.0);
      REQUIRE(get<2>(std::as_const(tup)) == "bbb");
      // member non-const get (tup.get<i>())
      tup.get<0>() = 30;
      tup.get<1>() = 3.0;
      tup.get<2>() = "ccc";
      tup.revert();
      REQUIRE(get<0>(std::as_const(tup)) == 20);
      REQUIRE(get<1>(std::as_const(tup)) == 2.0);
      REQUIRE(get<2>(std::as_const(tup)) == "bbb");
      tup.get<0>() = 30;
      tup.get<1>() = 3.0;
      tup.get<2>() = "ccc";
      tup.commit();
      REQUIRE(get<0>(std::as_const(tup)) == 30);
      REQUIRE(get<1>(std::as_const(tup)) == 3.0);
      REQUIRE(get<2>(std::as_const(tup)) == "ccc");
    }

    SECTION("raw") {
      SafeTuple<int, double, std::string> tup(std::make_tuple(10, 1.0, "aaa"));
      std::tuple<int, double, std::string> tupRaw = tup.raw();
      REQUIRE(std::get<0>(tupRaw) == 10);
      REQUIRE(std::get<1>(tupRaw) == 1.0);
      REQUIRE(std::get<2>(tupRaw) == "aaa");
    }

    SECTION("operator=") {
      SafeTuple<int, double, std::string> tup(std::make_tuple(10, 1.0, "aaa"));
      // assign by copy
      SafeTuple<int, double, std::string> tup2(std::make_tuple(20, 2.0, "bbb"));
      tup = tup2;
      tup.revert();
      REQUIRE(get<0>(std::as_const(tup)) == 10);
      REQUIRE(get<1>(std::as_const(tup)) == 1.0);
      REQUIRE(get<2>(std::as_const(tup)) == "aaa");
      tup = tup2;
      tup.commit();
      REQUIRE(get<0>(std::as_const(tup)) == 20);
      REQUIRE(get<1>(std::as_const(tup)) == 2.0);
      REQUIRE(get<2>(std::as_const(tup)) == "bbb");
      // assign by move
      SafeTuple<int, double, std::string> tup3A(std::make_tuple(30, 3.0, "ccc"));
      SafeTuple<int, double, std::string> tup3B(std::make_tuple(30, 3.0, "ccc"));
      tup = std::move(tup3A);
      tup.revert();
      REQUIRE(get<0>(std::as_const(tup)) == 20);
      REQUIRE(get<1>(std::as_const(tup)) == 2.0);
      REQUIRE(get<2>(std::as_const(tup)) == "bbb");
      tup = std::move(tup3B);
      tup.commit();
      REQUIRE(get<0>(std::as_const(tup)) == 30);
      REQUIRE(get<1>(std::as_const(tup)) == 3.0);
      REQUIRE(get<2>(std::as_const(tup)) == "ccc");
      // assign by implicit conversion
      SafeTuple<short, float, const char*> tup3(std::make_tuple(40, 4.0, "ddd"));
      tup = tup3;
      tup.revert();
      REQUIRE(get<0>(std::as_const(tup)) == 30);
      REQUIRE(get<1>(std::as_const(tup)) == 3.0);
      REQUIRE(get<2>(std::as_const(tup)) == "ccc");
      tup = tup3;
      tup.commit();
      REQUIRE(get<0>(std::as_const(tup)) == 40);
      REQUIRE(get<1>(std::as_const(tup)) == 4.0);
      REQUIRE(get<2>(std::as_const(tup)) == "ddd");
      // assign by pair
      SafeTuple<int, double> pairTup(std::make_pair(100, 100.0));
      std::pair<int, double> pair = std::make_pair(200, 200.0);
      pairTup = pair;
      pairTup.revert();
      REQUIRE(get<0>(std::as_const(pairTup)) == 100);
      REQUIRE(get<1>(std::as_const(pairTup)) == 100.0);
      pairTup = pair;
      pairTup.commit();
      REQUIRE(get<0>(std::as_const(pairTup)) == 200);
      REQUIRE(get<1>(std::as_const(pairTup)) == 200.0);
    }

    SECTION("swap") {
      SafeTuple<int, double, std::string> tupA1(std::make_tuple(10, 1.0, "aaa"));
      SafeTuple<int, double, std::string> tupA2(std::make_tuple(20, 2.0, "bbb"));
      SafeTuple<int, double, std::string> tupB1(std::make_tuple(30, 3.0, "ccc"));
      SafeTuple<int, double, std::string> tupB2(std::make_tuple(40, 4.0, "ddd"));
      // member func (tup.swap())
      tupA1.swap(tupA2);
      tupA1.revert();
      tupA2.revert();
      REQUIRE(get<0>(tupA1) == 10);
      REQUIRE(get<1>(tupA1) == 1.0);
      REQUIRE(get<2>(tupA1) == "aaa");
      REQUIRE(get<0>(tupA2) == 20);
      REQUIRE(get<1>(tupA2) == 2.0);
      REQUIRE(get<2>(tupA2) == "bbb");
      tupA1.swap(tupA2);
      tupA1.commit();
      tupA2.commit();
      REQUIRE(get<0>(tupA1) == 20);
      REQUIRE(get<1>(tupA1) == 2.0);
      REQUIRE(get<2>(tupA1) == "bbb");
      REQUIRE(get<0>(tupA2) == 10);
      REQUIRE(get<1>(tupA2) == 1.0);
      REQUIRE(get<2>(tupA2) == "aaa");
      // non-member func (swap(tup1, tup2))
      swap(tupB1, tupB2);
      tupB1.revert();
      tupB2.revert();
      REQUIRE(get<0>(tupB1) == 30);
      REQUIRE(get<1>(tupB1) == 3.0);
      REQUIRE(get<2>(tupB1) == "ccc");
      REQUIRE(get<0>(tupB2) == 40);
      REQUIRE(get<1>(tupB2) == 4.0);
      REQUIRE(get<2>(tupB2) == "ddd");
      swap(tupB1, tupB2);
      tupB1.commit();
      tupB2.commit();
      REQUIRE(get<0>(tupB1) == 40);
      REQUIRE(get<1>(tupB1) == 4.0);
      REQUIRE(get<2>(tupB1) == "ddd");
      REQUIRE(get<0>(tupB2) == 30);
      REQUIRE(get<1>(tupB2) == 3.0);
      REQUIRE(get<2>(tupB2) == "ccc");
    }

    SECTION("operator== and operator!=") {
      SafeTuple<int, double, std::string> tup1A(std::make_tuple(10, 1.0, "aaa"));
      SafeTuple<int, double, std::string> tup1B(std::make_tuple(10, 1.0, "aaa"));
      SafeTuple<int, double, std::string> tup2(std::make_tuple(20, 2.0, "aaa")); // "aaa" on purpose (not really but I decided to keep it that way)
      REQUIRE(tup1A == tup1B);
      REQUIRE(tup1A != tup2);
      REQUIRE(tup1B != tup2);
    }

    SECTION("operator< and operator>") {
      SafeTuple<int, double, std::string> tup(std::make_tuple(10, 1.0, "aaa"));
      SafeTuple<int, double, std::string> tupA(std::make_tuple(20, 1.0, "aaa"));
      SafeTuple<int, double, std::string> tupB(std::make_tuple(10, 2.0, "aaa"));
      SafeTuple<int, double, std::string> tupC(std::make_tuple(10, 1.0, "bbb"));
      SafeTuple<int, double, std::string> tupAB(std::make_tuple(20, 2.0, "aaa"));
      SafeTuple<int, double, std::string> tupBC(std::make_tuple(10, 2.0, "bbb"));
      SafeTuple<int, double, std::string> tupABC(std::make_tuple(20, 2.0, "bbb"));
      REQUIRE((tup < tupA && tup < tupB && tup < tupC && tup < tupAB && tup < tupBC && tup < tupABC));
      REQUIRE((tupA > tup && tupA > tupB && tupA > tupC && tupA < tupAB && tupA > tupBC && tupA < tupABC));
      REQUIRE((tupB > tup && tupB < tupA && tupB > tupC && tupB < tupAB && tupB < tupBC && tupB < tupABC));
      REQUIRE((tupC > tup && tupC < tupA && tupC < tupB && tupC < tupAB && tupC < tupBC && tupC < tupABC));
      REQUIRE((tupAB > tup && tupAB > tupA && tupAB > tupB && tupAB > tupC && tupAB > tupBC && tupAB < tupABC));
      REQUIRE((tupBC > tup && tupBC < tupA && tupBC > tupB && tupBC > tupC && tupBC < tupAB && tupBC < tupABC));
      REQUIRE((tupABC > tup && tupABC > tupA && tupABC > tupB && tupABC > tupC && tupABC > tupAB && tupABC > tupBC));
    }

    SECTION("operator<= and operator>=") {
      SafeTuple<int, double, std::string> tupA1(std::make_tuple(10, 1.0, "aaa"));
      SafeTuple<int, double, std::string> tupA2(std::make_tuple(10, 1.0, "aaa"));
      SafeTuple<int, double, std::string> tupB1(std::make_tuple(20, 1.0, "aaa"));
      SafeTuple<int, double, std::string> tupB2(std::make_tuple(20, 1.0, "aaa"));
      REQUIRE(tupA1 <= tupA2);
      REQUIRE(tupA2 <= tupB1);
      REQUIRE(tupB1 <= tupB2);
      REQUIRE(tupB2 >= tupB1);
      REQUIRE(tupB1 >= tupA2);
      REQUIRE(tupA2 >= tupA1);
    }
  }

  TEST_CASE("SafeTuple preserves the first snapshot of each element", "[unit][safevars][safetuple-first-snapshot]") {
    // Dense two-element fixture: every index is touched before the revert, so
    // the old code fails on a plain wrong-value assertion, not a crash.
    SECTION("assignment then non-const get of every element") {
      SafeTuple<int, int> tup(std::make_tuple(10, 20));
      tup = std::make_tuple(30, 40);
      REQUIRE(get<0>(tup) == 30);
      REQUIRE(get<1>(tup) == 40);
      tup.revert();
      REQUIRE(tup.raw() == std::make_tuple(10, 20));
    }

    SECTION("two same-index mutable accesses with a write between them") {
      SafeTuple<int, int> tup(std::make_tuple(10, 20));
      get<0>(tup) = 20;
      get<0>(tup) = 30;
      REQUIRE(get<1>(tup) == 20); // Capture index 1 too, avoiding a sparse revert.
      tup.revert();
      REQUIRE(tup.raw() == std::make_tuple(10, 20));
    }
  }

  TEST_CASE("SafeTuple const reads do not replace snapshots", "[unit][safevars][safetuple][safetuple-const-read]") {
    SafeTuple<int, double, std::string> tup(std::make_tuple(10, 1.0, std::string("aaa")));
    get<0>(tup) = 30;
    get<1>(tup) = 2.0;
    get<2>(tup) = std::string("ccc");
    // Const access observes the live value and must not touch copy_.
    REQUIRE(get<0>(std::as_const(tup)) == 30);
    REQUIRE(get<1>(std::as_const(tup)) == 2.0);
    REQUIRE(get<2>(std::as_const(tup)) == "ccc");
    REQUIRE(tup.raw() == std::make_tuple(30, 2.0, std::string("ccc")));
    get<0>(tup) = 99; // A later mutable access must not replace the first snapshot.
    tup.revert();
    REQUIRE(tup.raw() == std::make_tuple(10, 1.0, std::string("aaa")));
  }

  TEST_CASE("SafeTuple restores sparse mutations without touching other indices", "[unit][safevars][safetuple-sparse-restore]") {
    SECTION("touch only index 0 of a three-element tuple") {
      SafeTuple<int, double, std::string> tup(std::make_tuple(10, 1.0, std::string("aaa")));
      get<0>(tup) = 30;
      tup.revert();
      REQUIRE(tup.raw() == std::make_tuple(10, 1.0, std::string("aaa")));
    }

    SECTION("touch only index 1 of a three-element tuple") {
      SafeTuple<int, double, std::string> tup(std::make_tuple(10, 1.0, std::string("aaa")));
      get<1>(tup) = 2.5;
      tup.revert();
      REQUIRE(tup.raw() == std::make_tuple(10, 1.0, std::string("aaa")));
    }

    SECTION("revert with no snapshots leaves the value unchanged") {
      SafeTuple<int, double, std::string> tup(std::make_tuple(10, 1.0, std::string("aaa")));
      tup.revert();
      REQUIRE(tup.raw() == std::make_tuple(10, 1.0, std::string("aaa")));
    }
  }

  TEST_CASE("SafeTuple matches an independent tuple model", "[unit][safevars][safetuple-state-model]") {
    using Tup = std::tuple<int, double, std::string>;
    const Tup original = std::make_tuple(10, 1.0, std::string("aaa"));

    SECTION("mixed-index writes revert to the model") {
      SafeTuple<int, double, std::string> tup(original);
      get<2>(tup) = std::string("ccc");
      get<0>(tup) = 30;
      get<1>(tup) = 2.0;
      REQUIRE(tup.raw() == std::make_tuple(30, 2.0, std::string("ccc")));
      (void)get<0>(tup); // A second access must not replace the first snapshot.
      tup.revert();
      REQUIRE(tup.raw() == original);
    }

    SECTION("repeated revert and commit cycles") {
      SafeTuple<int, double, std::string> tup(original);
      Tup committed = original;
      for (int cycle = 0; cycle < 3; ++cycle) {
        const Tup next = std::make_tuple(cycle + 1, cycle + 1.0, std::string("r") + std::to_string(cycle));
        get<0>(tup) = std::get<0>(next);
        get<1>(tup) = std::get<1>(next);
        get<2>(tup) = std::get<2>(next);
        tup.revert();
        REQUIRE(tup.raw() == committed);
      }
      for (int cycle = 0; cycle < 3; ++cycle) {
        const Tup next = std::make_tuple(100 + cycle, 10.0 + cycle, std::string("c") + std::to_string(cycle));
        get<0>(tup) = std::get<0>(next);
        get<1>(tup) = std::get<1>(next);
        get<2>(tup) = std::get<2>(next);
        REQUIRE(tup.raw() == next);
        tup.commit();
        committed = next;
        REQUIRE(tup.raw() == committed);
      }
      tup.revert(); // No snapshots remain after commit; this must be a no-op.
      REQUIRE(tup.raw() == committed);
    }

    SECTION("copy and move assignment") {
      SafeTuple<int, double, std::string> tup(original);
      SafeTuple<int, double, std::string> other(std::make_tuple(20, 2.0, std::string("bbb")));
      tup = other;
      REQUIRE(tup.raw() == std::make_tuple(20, 2.0, std::string("bbb")));
      (void)get<0>(tup);
      tup.revert();
      REQUIRE(tup.raw() == original);

      SafeTuple<int, double, std::string> movable(std::make_tuple(40, 4.0, std::string("ddd")));
      tup = std::move(movable);
      REQUIRE(tup.raw() == std::make_tuple(40, 4.0, std::string("ddd")));
      (void)get<1>(tup);
      tup.revert();
      REQUIRE(tup.raw() == original);
    }

    SECTION("pair and cross-type assignment") {
      SafeTuple<int, double> pairTup(std::make_pair(100, 100.0));
      pairTup = std::make_pair(200, 200.0);
      REQUIRE(pairTup.raw() == std::make_tuple(200, 200.0));
      (void)get<0>(pairTup);
      pairTup.revert();
      REQUIRE(pairTup.raw() == std::make_tuple(100, 100.0));

      SafeTuple<int, double, std::string> tup(original);
      SafeTuple<short, float, const char*> other(std::make_tuple(short(40), 4.0f, "ddd"));
      tup = other;
      REQUIRE(tup.raw() == std::make_tuple(40, 4.0, std::string("ddd")));
      (void)get<2>(tup);
      tup.revert();
      REQUIRE(tup.raw() == original);
    }

    SECTION("member and nonmember swap") {
      SafeTuple<int, double, std::string> a(original);
      SafeTuple<int, double, std::string> b(std::make_tuple(20, 2.0, std::string("bbb")));
      a.swap(b);
      REQUIRE(a.raw() == std::make_tuple(20, 2.0, std::string("bbb")));
      REQUIRE(b.raw() == original);
      (void)get<0>(a);
      (void)get<1>(b);
      a.revert();
      b.revert();
      REQUIRE(a.raw() == original);
      REQUIRE(b.raw() == std::make_tuple(20, 2.0, std::string("bbb")));

      SafeTuple<int, double, std::string> c(original);
      SafeTuple<int, double, std::string> d(std::make_tuple(20, 2.0, std::string("bbb")));
      swap(c, d);
      REQUIRE(c.raw() == std::make_tuple(20, 2.0, std::string("bbb")));
      REQUIRE(d.raw() == original);
      (void)get<2>(c);
      (void)get<0>(d);
      c.revert();
      d.revert();
      REQUIRE(c.raw() == original);
      REQUIRE(d.raw() == std::make_tuple(20, 2.0, std::string("bbb")));
    }

    SECTION("const reads never enroll snapshots") {
      SafeTuple<int, double, std::string> tup(original);
      REQUIRE(get<0>(std::as_const(tup)) == 10);
      REQUIRE(get<1>(std::as_const(tup)) == 1.0);
      REQUIRE(get<2>(std::as_const(tup)) == "aaa");
      REQUIRE(tup.raw() == original);
      tup.revert();
      REQUIRE(tup.raw() == original);
    }
  }
}

