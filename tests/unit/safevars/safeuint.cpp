/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/variables/safeuint.h"
#include "contract/dynamiccontract.h"

#include "utils/uintconv.h" // UnderlyingType

// Helper struct and templates for testing multiple types
template <int Size> struct UnderlyingType;

// C++ native types
template <> struct UnderlyingType<8> { using type = uint8_t; };
template <> struct UnderlyingType<16> { using type = uint16_t; };
template <> struct UnderlyingType<32> { using type = uint32_t; };
template <> struct UnderlyingType<64> { using type = uint64_t; };

// Boost types
template<> struct UnderlyingType<24> { using type = uint24_t; };
template<> struct UnderlyingType<40> { using type = uint40_t; };
template<> struct UnderlyingType<48> { using type = uint48_t; };
template<> struct UnderlyingType<56> { using type = uint56_t; };
template<> struct UnderlyingType<72> { using type = uint72_t; };
template<> struct UnderlyingType<80> { using type = uint80_t; };
template<> struct UnderlyingType<88> { using type = uint88_t; };
template<> struct UnderlyingType<96> { using type = uint96_t; };
template<> struct UnderlyingType<104> { using type = uint104_t; };
template<> struct UnderlyingType<112> { using type = uint112_t; };
template<> struct UnderlyingType<120> { using type = uint120_t; };
template<> struct UnderlyingType<128> { using type = uint128_t; };
template<> struct UnderlyingType<136> { using type = uint136_t; };
template<> struct UnderlyingType<144> { using type = uint144_t; };
template<> struct UnderlyingType<152> { using type = uint152_t; };
template<> struct UnderlyingType<160> { using type = uint160_t; };
template<> struct UnderlyingType<168> { using type = uint168_t; };
template<> struct UnderlyingType<176> { using type = uint176_t; };
template<> struct UnderlyingType<184> { using type = uint184_t; };
template<> struct UnderlyingType<192> { using type = uint192_t; };
template<> struct UnderlyingType<200> { using type = uint200_t; };
template<> struct UnderlyingType<208> { using type = uint208_t; };
template<> struct UnderlyingType<216> { using type = uint216_t; };
template<> struct UnderlyingType<224> { using type = uint224_t; };
template<> struct UnderlyingType<232> { using type = uint232_t; };
template<> struct UnderlyingType<240> { using type = uint240_t; };
template<> struct UnderlyingType<248> { using type = uint248_t; };
template<> struct UnderlyingType<256> { using type = uint256_t; };

// Helper template for testing all types
template <int Size> struct SafeUintTester {
  using SafeUint = SafeUint_t<Size>;
  using UnderlyingType = typename UnderlyingType<Size>::type;

  void operator()() const {
    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> underlying type") {
      SafeUint val;
      REQUIRE(std::is_same_v<std::decay_t<decltype(val.get())>, std::decay_t<UnderlyingType>>);
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> constructor") {
      SafeUint val(UnderlyingType(42));
      SafeUint copyVal(val);
      REQUIRE(val == UnderlyingType(42));
      REQUIRE(copyVal == val);
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator+") {
      SafeUint val(UnderlyingType(42));
      SafeUint valOver(std::numeric_limits<UnderlyingType>::max());
      SafeUint valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadOver3 = false;
      bool hadUnder = false;
      // catch over/underflow
      try { valOver = valOver + SafeUint(UnderlyingType(1)); } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver = valOver + UnderlyingType(1); } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valOver = valOver + int(1); } catch (std::overflow_error& e) { hadOver3 = true; }
      try { valUnder = valUnder + int(-1); } catch (std::underflow_error& e) { hadUnder = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadOver3);
      REQUIRE(hadUnder);
      // operate with uint
      val = val + UnderlyingType(5);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val + UnderlyingType(5);
      val.commit();
      REQUIRE(val == UnderlyingType(47));
      // operate with int
      val = val + int(-5);
      val.revert();
      REQUIRE(val == UnderlyingType(47));
      val = val + int(-5);
      val.commit();
      REQUIRE(val == UnderlyingType(42));
      // operate with SafeUint
      SafeUint sum(UnderlyingType(10));
      val = val + sum;
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val + sum;
      val.commit();
      REQUIRE(val == UnderlyingType(52));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator-") {
      SafeUint val(UnderlyingType(42));
      SafeUint valOver(std::numeric_limits<UnderlyingType>::max());
      SafeUint valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadUnder1 = false;
      bool hadUnder2 = false;
      bool hadUnder3 = false;
      bool hadOver = false;
      // catch over/underflow
      try { valUnder = valUnder - SafeUint(UnderlyingType(1)); } catch (std::underflow_error& e) { hadUnder1 = true; }
      try { valUnder = valUnder - UnderlyingType(1); } catch (std::underflow_error& e) { hadUnder2 = true; }
      try { valUnder = valUnder - int(1); } catch (std::underflow_error& e) { hadUnder3 = true; }
      try { valOver = valOver - int(-1); } catch (std::overflow_error& e) { hadOver = true; }
      REQUIRE(hadUnder1);
      REQUIRE(hadUnder2);
      REQUIRE(hadUnder3);
      REQUIRE(hadOver);
      // operate with uint
      val = val - UnderlyingType(5);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val - UnderlyingType(5);
      val.commit();
      REQUIRE(val == UnderlyingType(37));
      // operate with int
      val = val - int(-5);
      val.revert();
      REQUIRE(val == UnderlyingType(37));
      val = val - int(-5);
      val.commit();
      REQUIRE(val == UnderlyingType(42));
      // operate with SafeUint
      SafeUint sub(UnderlyingType(10));
      val = val - sub;
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val - sub;
      val.commit();
      REQUIRE(val == UnderlyingType(32));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator*") {
      SafeUint val(UnderlyingType(42));
      SafeUint valZero1(UnderlyingType(42));
      SafeUint valZero2(UnderlyingType(0));
      SafeUint valOver(std::numeric_limits<UnderlyingType>::max());
      SafeUint valUnder(1);
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadUnder = false;
      // multiplication by zero yields literal zero (all overloads, both positions)
      REQUIRE((valZero1 * UnderlyingType(0)) == UnderlyingType(0));
      REQUIRE((valZero2 * UnderlyingType(10)) == UnderlyingType(0));
      REQUIRE((valZero2 * UnderlyingType(0)) == UnderlyingType(0));
      REQUIRE((valZero2 * int(0)) == UnderlyingType(0));
      REQUIRE((val * UnderlyingType(0)) == UnderlyingType(0));
      REQUIRE((val * SafeUint(UnderlyingType(0))) == UnderlyingType(0));
      REQUIRE((SafeUint(UnderlyingType(0)) * val) == UnderlyingType(0));
      REQUIRE((SafeUint(UnderlyingType(0)) * int(-1)) == UnderlyingType(0));
      // catch over/underflow and negative int rejection
      try { valOver = valOver * UnderlyingType(2); } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver = valOver * valOver; } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valUnder = valUnder * int(-1); } catch (std::underflow_error& e) { hadUnder = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadUnder);
      // operate with uint
      val = val * UnderlyingType(2);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val * UnderlyingType(2);
      val.commit();
      REQUIRE(val == UnderlyingType(84));
      val = UnderlyingType(42); val.commit(); // reset to ensure fit into minimum (SafeUint<8>)
      // operate with int
      val = val * int(2);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val * int(2);
      val.commit();
      REQUIRE(val == UnderlyingType(84));
      val = UnderlyingType(42); val.commit(); // reset to ensure fit into minimum (SafeUint<8>)
      // operate with SafeUint
      SafeUint mul(UnderlyingType(2));
      val = val * mul;
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val * mul;
      val.commit();
      REQUIRE(val == UnderlyingType(84));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator/") {
      SafeUint val(UnderlyingType(42));
      SafeUint valZero1(UnderlyingType(42));
      SafeUint valZero2(UnderlyingType(0));
      SafeUint valUnder(1);
      bool hadZero1 = false;
      bool hadZero3 = false;
      bool hadZero5 = false;
      bool hadUnder = false;
      // Zero dividends are ordinary arithmetic; only invalid divisors reject.
      REQUIRE((valZero2 / UnderlyingType(2)) == UnderlyingType(0));
      REQUIRE((valZero2 / valZero1) == UnderlyingType(0));
      REQUIRE((valZero2 / int(2)) == UnderlyingType(0));
      // catch div by zero and negative int divisor
      try { valZero1 = valZero1 / UnderlyingType(0); } catch (std::domain_error& e) { hadZero1 = true; }
      try { valZero1 = valZero1 / valZero2; } catch (std::domain_error& e) { hadZero3 = true; }
      try { valZero1 = valZero1 / int(0); } catch (std::domain_error& e) { hadZero5 = true; }
      try { valUnder = valUnder / int(-1); } catch (std::domain_error& e) { hadUnder = true; }
      REQUIRE(hadZero1);
      REQUIRE(hadZero3);
      REQUIRE(hadZero5);
      REQUIRE(hadUnder);
      REQUIRE(valZero1 == UnderlyingType(42));
      // operate with uint
      val = val / UnderlyingType(2);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val / UnderlyingType(2);
      val.commit();
      REQUIRE(val == UnderlyingType(21));
      // operate with int
      val = val / int(3);
      val.revert();
      REQUIRE(val == UnderlyingType(21));
      val = val / int(3);
      val.commit();
      REQUIRE(val == UnderlyingType(7));
      // operate with SafeUint
      SafeUint div(UnderlyingType(3));
      val = val / div;
      val.revert();
      REQUIRE(val == UnderlyingType(7));
      val = val / div;
      val.commit();
      REQUIRE(val == UnderlyingType(2)); // % 1
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator%") {
      SafeUint val(UnderlyingType(42));
      SafeUint valZero1(UnderlyingType(42));
      SafeUint valZero2(UnderlyingType(0));
      bool hadZero1 = false;
      bool hadZero3 = false;
      bool hadZero5 = false;
      bool hadNeg = false;
      // Zero dividends are ordinary arithmetic; only invalid divisors reject.
      REQUIRE((valZero2 % UnderlyingType(2)) == UnderlyingType(0));
      REQUIRE((valZero2 % valZero1) == UnderlyingType(0));
      REQUIRE((valZero2 % int(2)) == UnderlyingType(0));
      // catch mod by zero and negative int divisor
      try { valZero1 = valZero1 % UnderlyingType(0); } catch (std::domain_error& e) { hadZero1 = true; }
      try { valZero1 = valZero1 % valZero2; } catch (std::domain_error& e) { hadZero3 = true; }
      try { valZero1 = valZero1 % int(0); } catch (std::domain_error& e) { hadZero5 = true; }
      try { valZero1 = valZero1 % int(-2); } catch (std::domain_error& e) { hadNeg = true; }
      REQUIRE(hadZero1);
      REQUIRE(hadZero3);
      REQUIRE(hadZero5);
      REQUIRE(hadNeg);
      REQUIRE(valZero1 == UnderlyingType(42));
      // operate with uint
      val = val % UnderlyingType(15);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val % UnderlyingType(15);
      val.commit();
      REQUIRE(val == UnderlyingType(12));
      // operate with int
      val = val % int(8);
      val.revert();
      REQUIRE(val == UnderlyingType(12));
      val = val % int(8);
      val.commit();
      REQUIRE(val == UnderlyingType(4));
      // operate with SafeUint
      SafeUint mod(UnderlyingType(3));
      val = val % mod;
      val.revert();
      REQUIRE(val == UnderlyingType(4));
      val = val % mod;
      val.commit();
      REQUIRE(val == UnderlyingType(1));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator&, | and ^ (uint)") {
      SafeUint val1(UnderlyingType(0b10101010));
      SafeUint val2(UnderlyingType(0b10101010));
      SafeUint val3(UnderlyingType(0b10101010));
      // bitwise AND
      val1 = val1 & UnderlyingType(0b11110000);
      val1.revert();
      REQUIRE(val1 == UnderlyingType(0b10101010));
      val1 = val1 & UnderlyingType(0b11110000);
      val1.commit();
      REQUIRE(val1 == UnderlyingType(0b10100000));
      // bitwise OR
      val2 = val2 | UnderlyingType(0b11110000);
      val2.revert();
      REQUIRE(val2 == UnderlyingType(0b10101010));
      val2 = val2 | UnderlyingType(0b11110000);
      val2.commit();
      REQUIRE(val2 == UnderlyingType(0b11111010));
      // bitwise XOR
      val3 = val3 ^ UnderlyingType(0b11110000);
      val3.revert();
      REQUIRE(val3 == UnderlyingType(0b10101010));
      val3 = val3 ^ UnderlyingType(0b11110000);
      val3.commit();
      REQUIRE(val3 == UnderlyingType(0b01011010));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator&, | and ^ (int)") {
      SafeUint val1(UnderlyingType(0b10101010));
      SafeUint val2(UnderlyingType(0b10101010));
      SafeUint val3(UnderlyingType(0b10101010));
      SafeUint valNeg1(UnderlyingType(0b10101010));
      SafeUint valNeg2(UnderlyingType(0b10101010));
      SafeUint valNeg3(UnderlyingType(0b10101010));
      bool hadNeg1 = false;
      bool hadNeg2 = false;
      bool hadNeg3 = false;
      // check for negative bitwise
      try { valNeg1 = valNeg1 & int(-1); } catch (std::domain_error& e) { hadNeg1 = true; }
      try { valNeg2 = valNeg2 | int(-1); } catch (std::domain_error& e) { hadNeg2 = true; }
      try { valNeg3 = valNeg3 ^ int(-1); } catch (std::domain_error& e) { hadNeg3 = true; }
      REQUIRE(hadNeg1);
      REQUIRE(hadNeg2);
      REQUIRE(hadNeg3);
      // bitwise AND
      val1 = val1 & int(0b11110000);
      val1.revert();
      REQUIRE(val1 == UnderlyingType(0b10101010));
      val1 = val1 & int(0b11110000);
      val1.commit();
      REQUIRE(val1 == UnderlyingType(0b10100000));
      // bitwise OR
      val2 = val2 | int(0b11110000);
      val2.revert();
      REQUIRE(val2 == UnderlyingType(0b10101010));
      val2 = val2 | int(0b11110000);
      val2.commit();
      REQUIRE(val2 == UnderlyingType(0b11111010));
      // bitwise XOR
      val3 = val3 ^ int(0b11110000);
      val3.revert();
      REQUIRE(val3 == UnderlyingType(0b10101010));
      val3 = val3 ^ int(0b11110000);
      val3.commit();
      REQUIRE(val3 == UnderlyingType(0b01011010));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator&, | and ^ (SafeUint)") {
      SafeUint val1(UnderlyingType(0b10101010));
      SafeUint val2(UnderlyingType(0b10101010));
      SafeUint val3(UnderlyingType(0b10101010));
      SafeUint val4(UnderlyingType(0b10101010));
      SafeUint val5(UnderlyingType(0b10101010));
      SafeUint valOp(UnderlyingType(0b11110000));
      // bitwise AND
      val1 = val1 & valOp;
      val1.revert();
      REQUIRE(val1 == UnderlyingType(0b10101010));
      val1 = val1 & valOp;
      val1.commit();
      REQUIRE(val1 == UnderlyingType(0b10100000));
      // bitwise OR
      val2 = val2 | valOp;
      val2.revert();
      REQUIRE(val2 == UnderlyingType(0b10101010));
      val2 = val2 | valOp;
      val2.commit();
      REQUIRE(val2 == UnderlyingType(0b11111010));
      // bitwise XOR
      val3 = val3 ^ valOp;
      val3.revert();
      REQUIRE(val3 == UnderlyingType(0b10101010));
      val3 = val3 ^ valOp;
      val3.commit();
      REQUIRE(val3 == UnderlyingType(0b01011010));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator<< and >>") {
      SafeUint val1(UnderlyingType(0b10101010));
      SafeUint val2(UnderlyingType(0b10101010));
      // bitwise left shift
      val1 = val1 << 2;
      val1.revert();
      REQUIRE(val1 == UnderlyingType(0b10101010));
      val1 = val1 << 2;
      val1.commit();
      REQUIRE(val1 == UnderlyingType(0b1010101000));
      // bitwise right shift
      val2 = val2 >> 2;
      val2.revert();
      REQUIRE(val2 == UnderlyingType(0b10101010));
      val2 = val2 >> 2;
      val2.commit();
      REQUIRE(val2 == UnderlyingType(0b00101010));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator!, && and ||") {
      SafeUint val(UnderlyingType(0));
      // logical NOT
      val = !val;
      val.revert();
      REQUIRE(val == UnderlyingType(0));
      val = !val;
      val.commit();
      REQUIRE(val == UnderlyingType(1));
      // logical AND (uint)
      val = val && UnderlyingType(0);
      val.revert();
      REQUIRE(val == UnderlyingType(1));
      val = val && UnderlyingType(0);
      val.commit();
      REQUIRE(val == UnderlyingType(0));
      // logical OR (uint)
      val = val || UnderlyingType(1);
      val.revert();
      REQUIRE(val == UnderlyingType(0));
      val = val || UnderlyingType(1);
      val.commit();
      REQUIRE(val == UnderlyingType(1));
      // logical AND (SafeUint)
      val = val && SafeUint(UnderlyingType(0));
      val.revert();
      REQUIRE(val == UnderlyingType(1));
      val = val && SafeUint(UnderlyingType(0));
      val.commit();
      REQUIRE(val == UnderlyingType(0));
      // logical OR (SafeUint)
      val = val || SafeUint(UnderlyingType(1));
      val.revert();
      REQUIRE(val == UnderlyingType(0));
      val = val || SafeUint(UnderlyingType(1));
      val.commit();
      REQUIRE(val == UnderlyingType(1));
      // For coverage
      SafeUint val0(UnderlyingType(0));
      SafeUint val1(UnderlyingType(1));
      REQUIRE_FALSE((val0 && val0));
      REQUIRE_FALSE((val0 && val1));
      REQUIRE_FALSE((val1 && val0));
      REQUIRE((val1 && val1));
      REQUIRE_FALSE((val0 && UnderlyingType(0)));
      REQUIRE_FALSE((val0 && UnderlyingType(1)));
      REQUIRE_FALSE((val1 && UnderlyingType(0)));
      REQUIRE((val1 && UnderlyingType(1)));
      REQUIRE_FALSE((val0 || val0));
      REQUIRE((val0 || val1));
      REQUIRE((val1 || val0));
      REQUIRE((val1 || val1));
      REQUIRE_FALSE((val0 || UnderlyingType(0)));
      REQUIRE((val0 || UnderlyingType(1)));
      REQUIRE((val1 || UnderlyingType(0)));
      REQUIRE((val1 || UnderlyingType(1)));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator== and !=") {
      SafeUint valA1(UnderlyingType(42));
      SafeUint valA2(UnderlyingType(42));
      SafeUint valB1(UnderlyingType(24));
      SafeUint valB2(UnderlyingType(24));
      int valIntA1(42);
      int valIntA2(-42);
      int valIntB1(24);
      int valIntB2(-24);
      // compare uint
      REQUIRE(valA1 == valA2.get());
      REQUIRE(valA1 != valB1.get());
      REQUIRE(valA1 != valB2.get());
      REQUIRE(valA2 == valA1.get());
      REQUIRE(valA2 != valB1.get());
      REQUIRE(valA2 != valB2.get());
      REQUIRE(valB1 != valA1.get());
      REQUIRE(valB1 != valA2.get());
      REQUIRE(valB1 == valB2.get());
      REQUIRE(valB2 != valA1.get());
      REQUIRE(valB2 != valA2.get());
      REQUIRE(valB2 == valB1.get());
      // compare int
      REQUIRE(valA1 == valIntA1);
      REQUIRE(!(valA1 == valIntA2));
      REQUIRE(valA1 != valB1);
      REQUIRE(valA1 != valB2);
      REQUIRE(valA2 == valIntA1);
      REQUIRE(!(valA2 == valIntA2));
      REQUIRE(valA2 != valB1);
      REQUIRE(valA2 != valB2);
      REQUIRE(valB1 != valA1);
      REQUIRE(valB1 != valA2);
      REQUIRE(valB1 == valIntB1);
      REQUIRE(!(valB1 == valIntB2));
      REQUIRE(valB2 != valA1);
      REQUIRE(valB2 != valA2);
      REQUIRE(valB2 == valIntB1);
      REQUIRE(!(valB2 == valIntB2));
      // compare SafeUint
      REQUIRE(valA1 == valA2);
      REQUIRE(valA1 != valB1);
      REQUIRE(valA1 != valB2);
      REQUIRE(valA2 == valA1);
      REQUIRE(valA2 != valB1);
      REQUIRE(valA2 != valB2);
      REQUIRE(valB1 != valA1);
      REQUIRE(valB1 != valA2);
      REQUIRE(valB1 == valB2);
      REQUIRE(valB2 != valA1);
      REQUIRE(valB2 != valA2);
      REQUIRE(valB2 == valB1);
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator<, >, <= and >=") {
      SafeUint valA1(UnderlyingType(42));
      SafeUint valA2(UnderlyingType(42));
      SafeUint valB1(UnderlyingType(43));
      SafeUint valB2(UnderlyingType(43));
      int valIntA1(42);
      int valIntA2(-42);
      int valIntB1(43);
      int valIntB2(-43);
      // compare int
      REQUIRE(!(valA1 < valA2.get()));
      REQUIRE(valA1 <= valA2.get());
      REQUIRE(valA1 >= valA2.get());
      REQUIRE(!(valA1 > valA2.get()));
      REQUIRE(valA1 < valB1.get());
      REQUIRE(valA1 <= valB1.get());
      REQUIRE(!(valA1 >= valB1.get()));
      REQUIRE(!(valA1 > valB1.get()));
      REQUIRE(!(valB1 < valA1.get()));
      REQUIRE(!(valB1 <= valA1.get()));
      REQUIRE(valB1 >= valA1.get());
      REQUIRE(valB1 > valA1.get());
      REQUIRE(!(valB1 < valB2.get()));
      REQUIRE(valB1 <= valB2.get());
      REQUIRE(valB1 >= valB2.get());
      REQUIRE(!(valB1 > valB2.get()));
      // compare int
      REQUIRE(!(valA1 < valIntA1));
      REQUIRE(valA1 <= valIntA1);
      REQUIRE(valA1 >= valIntA1);
      REQUIRE(!(valA1 > valIntA1));
      REQUIRE(!(valA1 < valIntA2));
      REQUIRE(!(valA1 <= valIntA2));
      REQUIRE(valA1 >= valIntA2);
      REQUIRE(valA1 > valIntA2);
      REQUIRE(!(valB1 < valIntB1));
      REQUIRE(valB1 <= valIntB1);
      REQUIRE(valB1 >= valIntB1);
      REQUIRE(!(valB1 > valIntB1));
      REQUIRE(!(valB1 < valIntB2));
      REQUIRE(!(valB1 <= valIntB2));
      REQUIRE(valB1 >= valIntB2);
      REQUIRE(valB1 > valIntB2);
      // compare SafeUint
      REQUIRE(!(valA1 < valA2));
      REQUIRE(valA1 <= valA2);
      REQUIRE(valA1 >= valA2);
      REQUIRE(!(valA1 > valA2));
      REQUIRE(valA1 < valB1);
      REQUIRE(valA1 <= valB1);
      REQUIRE(!(valA1 >= valB1));
      REQUIRE(!(valA1 > valB1));
      REQUIRE(!(valB1 < valA1));
      REQUIRE(!(valB1 <= valA1));
      REQUIRE(valB1 >= valA1);
      REQUIRE(valB1 > valA1);
      REQUIRE(!(valB1 < valB2));
      REQUIRE(valB1 <= valB2);
      REQUIRE(valB1 >= valB2);
      REQUIRE(!(valB1 > valB2));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator=") {
      SafeUint val(UnderlyingType(42));
      SafeUint valNeg(UnderlyingType(42));
      bool hadNeg = false;
      // check for negative assign
      try { valNeg = int(-1); } catch (std::domain_error& e) { hadNeg = true; }
      REQUIRE(hadNeg);
      // assign uint
      val = UnderlyingType(24);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = UnderlyingType(24);
      val.commit();
      REQUIRE(val == UnderlyingType(24));
      // assign int
      val = int(42);
      val.revert();
      REQUIRE(val == UnderlyingType(24));
      val = int(42);
      val.commit();
      REQUIRE(val == UnderlyingType(42));
      // assign SafeUint
      SafeUint val2(UnderlyingType(24));
      val = val2;
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val = val2;
      val.commit();
      REQUIRE(val == UnderlyingType(24));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator+=") {
      SafeUint val(UnderlyingType(42));
      SafeUint valOver(std::numeric_limits<UnderlyingType>::max());
      SafeUint valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadOver3 = false;
      bool hadUnder = false;
      // catch over/underflow
      try { valOver += SafeUint(UnderlyingType(1)); } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver += UnderlyingType(1); } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valOver += int(1); } catch (std::overflow_error& e) { hadOver3 = true; }
      try { valUnder += int(-1); } catch (std::underflow_error& e) { hadUnder = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadOver3);
      REQUIRE(hadUnder);
      // operate with uint
      val += UnderlyingType(5);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val += UnderlyingType(5);
      val.commit();
      REQUIRE(val == UnderlyingType(47));
      // operate with int
      val += int(-5);
      val.revert();
      REQUIRE(val == UnderlyingType(47));
      val += int(-5);
      val.commit();
      REQUIRE(val == UnderlyingType(42));
      // operate with SafeUint
      SafeUint sum(UnderlyingType(10));
      val += sum;
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val += sum;
      val.commit();
      REQUIRE(val == UnderlyingType(52));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator-=") {
      SafeUint val(UnderlyingType(42));
      SafeUint valOver(std::numeric_limits<UnderlyingType>::max());
      SafeUint valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadUnder1 = false;
      bool hadUnder2 = false;
      bool hadUnder3 = false;
      bool hadOver = false;
      // catch over/underflow
      try { valUnder -= SafeUint(UnderlyingType(1)); } catch (std::underflow_error& e) { hadUnder1 = true; }
      try { valUnder -= UnderlyingType(1); } catch (std::underflow_error& e) { hadUnder2 = true; }
      try { valUnder -= int(1); } catch (std::underflow_error& e) { hadUnder3 = true; }
      try { valOver -= int(-1); } catch (std::overflow_error& e) { hadOver = true; }
      REQUIRE(hadUnder1);
      REQUIRE(hadUnder2);
      REQUIRE(hadUnder3);
      REQUIRE(hadOver);
      // operate with uint
      val -= UnderlyingType(5);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val -= UnderlyingType(5);
      val.commit();
      REQUIRE(val == UnderlyingType(37));
      // operate with int
      val -= int(-5);
      val.revert();
      REQUIRE(val == UnderlyingType(37));
      val -= int(-5);
      val.commit();
      REQUIRE(val == UnderlyingType(42));
      // operate with SafeUint
      SafeUint sub(UnderlyingType(10));
      val -= sub;
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val -= sub;
      val.commit();
      REQUIRE(val == UnderlyingType(32));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator*=") {
      SafeUint val(UnderlyingType(42));
      SafeUint valZero1(UnderlyingType(42));
      SafeUint valZero2(UnderlyingType(0));
      SafeUint valOver(std::numeric_limits<UnderlyingType>::max());
      SafeUint valUnder(1);
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadUnder = false;
      // multiplication assignment by zero yields literal zero (all overloads, both positions)
      valZero1 *= UnderlyingType(0);
      REQUIRE(valZero1 == UnderlyingType(0));
      valZero2 *= UnderlyingType(10);
      REQUIRE(valZero2 == UnderlyingType(0));
      valZero2 *= UnderlyingType(0);
      REQUIRE(valZero2 == UnderlyingType(0));
      valZero2 *= int(0);
      REQUIRE(valZero2 == UnderlyingType(0));
      SafeUint zSelf(UnderlyingType(0));
      zSelf *= zSelf;
      REQUIRE(zSelf == UnderlyingType(0));
      SafeUint zNeg(UnderlyingType(0));
      zNeg *= int(-1);
      REQUIRE(zNeg == UnderlyingType(0));
      SafeUint zVal(UnderlyingType(42));
      zVal *= SafeUint(UnderlyingType(0));
      REQUIRE(zVal == UnderlyingType(0));
      SafeUint zUint(UnderlyingType(42));
      zUint *= UnderlyingType(0);
      REQUIRE(zUint == UnderlyingType(0));
      // catch over/underflow and negative int rejection
      try { valOver *= UnderlyingType(2); } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver *= valOver; } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valUnder *= int(-1); } catch (std::underflow_error& e) { hadUnder = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadUnder);
      // operate with uint
      val *= UnderlyingType(2);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val *= UnderlyingType(2);
      val.commit();
      REQUIRE(val == UnderlyingType(84));
      val = UnderlyingType(42); val.commit(); // reset to ensure fit into minimum (SafeUint<8>)
      // operate with int
      val *= int(2);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val *= int(2);
      val.commit();
      REQUIRE(val == UnderlyingType(84));
      val = UnderlyingType(42); val.commit(); // reset to ensure fit into minimum (SafeUint<8>)
      // operate with SafeUint
      SafeUint mul(UnderlyingType(2));
      val *= mul;
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val *= mul;
      val.commit();
      REQUIRE(val == UnderlyingType(84));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator/=") {
      SafeUint val(UnderlyingType(42));
      SafeUint valZero1(UnderlyingType(42));
      SafeUint valZero2(UnderlyingType(0));
      SafeUint valUnder(1);
      bool hadZero1 = false;
      bool hadZero3 = false;
      bool hadZero5 = false;
      bool hadUnder = false;
      // Zero dividend assignment is ordinary arithmetic.
      valZero2 /= UnderlyingType(2);
      REQUIRE(valZero2 == UnderlyingType(0));
      valZero2 /= valZero1;
      REQUIRE(valZero2 == UnderlyingType(0));
      // catch div by zero and negative int divisor before mutation
      try { valZero1 /= UnderlyingType(0); } catch (std::domain_error& e) { hadZero1 = true; }
      try { valZero1 /= valZero2; } catch (std::domain_error& e) { hadZero3 = true; }
      try { valZero1 /= int(0); } catch (std::domain_error& e) { hadZero5 = true; }
      try { valUnder /= int(-1); } catch (std::domain_error& e) { hadUnder = true; }
      REQUIRE(hadZero1);
      REQUIRE(hadZero3);
      REQUIRE(hadZero5);
      REQUIRE(hadUnder);
      REQUIRE(valZero1 == UnderlyingType(42));
      REQUIRE(valUnder == UnderlyingType(1));
      // operate with uint
      val /= UnderlyingType(2);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val /= UnderlyingType(2);
      val.commit();
      REQUIRE(val == UnderlyingType(21));
      // operate with int
      val /= int(3);
      val.revert();
      REQUIRE(val == UnderlyingType(21));
      val /= int(3);
      val.commit();
      REQUIRE(val == UnderlyingType(7));
      // operate with SafeUint
      SafeUint div(UnderlyingType(3));
      val /= div;
      val.revert();
      REQUIRE(val == UnderlyingType(7));
      val /= div;
      val.commit();
      REQUIRE(val == UnderlyingType(2)); // % 1
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator%=") {
      SafeUint val(UnderlyingType(42));
      SafeUint valZero1(UnderlyingType(42));
      SafeUint valZero2(UnderlyingType(0));
      bool hadZero1 = false;
      bool hadZero3 = false;
      bool hadZero5 = false;
      bool hadNegative1 = false;
      // Zero dividends are valid and yield zero; only the divisor is validated.
      valZero2 %= UnderlyingType(2);
      REQUIRE(valZero2 == UnderlyingType(0));
      valZero2 %= valZero1;
      REQUIRE(valZero2 == UnderlyingType(0));
      valZero2 %= int(2);
      REQUIRE(valZero2 == UnderlyingType(0));
      // catch mod by zero
      try { valZero1 %= UnderlyingType(0); } catch (std::domain_error& e) { hadZero1 = true; }
      try { valZero1 %= valZero2; } catch (std::domain_error& e) { hadZero3 = true; }
      try { valZero1 %= int(0); } catch (std::domain_error& e) { hadZero5 = true; }
      try { valZero1 %= int(-2); } catch (std::domain_error& e) { hadNegative1 = true; }
      REQUIRE(hadZero1);
      REQUIRE(hadZero3);
      REQUIRE(hadZero5);
      REQUIRE(hadNegative1);
      REQUIRE(valZero1 == UnderlyingType(42));
      // operate with uint
      val %= UnderlyingType(15);
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      val %= UnderlyingType(15);
      val.commit();
      REQUIRE(val == UnderlyingType(12));
      // operate with int
      val %= int(8);
      val.revert();
      REQUIRE(val == UnderlyingType(12));
      val %= int(8);
      val.commit();
      REQUIRE(val == UnderlyingType(4));
      // operate with SafeUint
      SafeUint mod(UnderlyingType(3));
      val %= mod;
      val.revert();
      REQUIRE(val == UnderlyingType(4));
      val %= mod;
      val.commit();
      REQUIRE(val == UnderlyingType(1));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator&=, |= and ^= (uint)") {
      SafeUint val1(UnderlyingType(0b10101010));
      SafeUint val2(UnderlyingType(0b10101010));
      SafeUint val3(UnderlyingType(0b10101010));
      // bitwise AND
      val1 &= UnderlyingType(0b11110000);
      val1.revert();
      REQUIRE(val1 == UnderlyingType(0b10101010));
      val1 &= UnderlyingType(0b11110000);
      val1.commit();
      REQUIRE(val1 == UnderlyingType(0b10100000));
      // bitwise OR
      val2 |= UnderlyingType(0b11110000);
      val2.revert();
      REQUIRE(val2 == UnderlyingType(0b10101010));
      val2 |= UnderlyingType(0b11110000);
      val2.commit();
      REQUIRE(val2 == UnderlyingType(0b11111010));
      // bitwise XOR
      val3 ^= UnderlyingType(0b11110000);
      val3.revert();
      REQUIRE(val3 == UnderlyingType(0b10101010));
      val3 ^= UnderlyingType(0b11110000);
      val3.commit();
      REQUIRE(val3 == UnderlyingType(0b01011010));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator&=, |= and ^= (int)") {
      SafeUint val1(UnderlyingType(0b10101010));
      SafeUint val2(UnderlyingType(0b10101010));
      SafeUint val3(UnderlyingType(0b10101010));
      SafeUint valNeg1(UnderlyingType(0b10101010));
      SafeUint valNeg2(UnderlyingType(0b10101010));
      SafeUint valNeg3(UnderlyingType(0b10101010));
      bool hadNeg1 = false;
      bool hadNeg2 = false;
      bool hadNeg3 = false;
      // check for negative bitwise
      try { valNeg1 &= int(-1); } catch (std::domain_error& e) { hadNeg1 = true; }
      try { valNeg2 |= int(-1); } catch (std::domain_error& e) { hadNeg2 = true; }
      try { valNeg3 ^= int(-1); } catch (std::domain_error& e) { hadNeg3 = true; }
      REQUIRE(hadNeg1);
      REQUIRE(hadNeg2);
      REQUIRE(hadNeg3);
      // bitwise AND
      val1 &= int(0b11110000);
      val1.revert();
      REQUIRE(val1 == UnderlyingType(0b10101010));
      val1 &= int(0b11110000);
      val1.commit();
      REQUIRE(val1 == UnderlyingType(0b10100000));
      // bitwise OR
      val2 |= int(0b11110000);
      val2.revert();
      REQUIRE(val2 == UnderlyingType(0b10101010));
      val2 |= int(0b11110000);
      val2.commit();
      REQUIRE(val2 == UnderlyingType(0b11111010));
      // bitwise XOR
      val3 ^= int(0b11110000);
      val3.revert();
      REQUIRE(val3 == UnderlyingType(0b10101010));
      val3 ^= int(0b11110000);
      val3.commit();
      REQUIRE(val3 == UnderlyingType(0b01011010));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator&=, |= and ^= (SafeUint)") {
      SafeUint val1(UnderlyingType(0b10101010));
      SafeUint val2(UnderlyingType(0b10101010));
      SafeUint val3(UnderlyingType(0b10101010));
      SafeUint val4(UnderlyingType(0b10101010));
      SafeUint val5(UnderlyingType(0b10101010));
      SafeUint valOp(UnderlyingType(0b11110000));
      // bitwise AND
      val1 &= valOp;
      val1.revert();
      REQUIRE(val1 == UnderlyingType(0b10101010));
      val1 &= valOp;
      val1.commit();
      REQUIRE(val1 == UnderlyingType(0b10100000));
      // bitwise OR
      val2 |= valOp;
      val2.revert();
      REQUIRE(val2 == UnderlyingType(0b10101010));
      val2 |= valOp;
      val2.commit();
      REQUIRE(val2 == UnderlyingType(0b11111010));
      // bitwise XOR
      val3 ^= valOp;
      val3.revert();
      REQUIRE(val3 == UnderlyingType(0b10101010));
      val3 ^= valOp;
      val3.commit();
      REQUIRE(val3 == UnderlyingType(0b01011010));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator<<= and >>=") {
      SafeUint val1(UnderlyingType(0b10101010));
      SafeUint val2(UnderlyingType(0b10101010));
      // bitwise left shift
      val1 <<= 2;
      val1.revert();
      REQUIRE(val1 == UnderlyingType(0b10101010));
      val1 <<= 2;
      val1.commit();
      REQUIRE(val1 == UnderlyingType(0b1010101000));
      // bitwise right shift
      val2 >>= 2;
      val2.revert();
      REQUIRE(val2 == UnderlyingType(0b10101010));
      val2 >>= 2;
      val2.commit();
      REQUIRE(val2 == UnderlyingType(0b00101010));
    }

    SECTION(std::string("SafeUint_t<") + std::to_string(Size) + "> operator++ and -- (pre and post)") {
      SafeUint val(UnderlyingType(42));
      SafeUint valOver1(std::numeric_limits<UnderlyingType>::max());
      SafeUint valOver2(std::numeric_limits<UnderlyingType>::max());
      SafeUint valUnder1(std::numeric_limits<UnderlyingType>::min());
      SafeUint valUnder2(std::numeric_limits<UnderlyingType>::min());
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadUnder1 = false;
      bool hadUnder2 = false;
      // catch over/underflow
      try { ++valOver1; } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver2++; } catch (std::overflow_error& e) { hadOver2 = true; }
      try { --valUnder1; } catch (std::underflow_error& e) { hadUnder1 = true; }
      try { valUnder2--; } catch (std::underflow_error& e) { hadUnder2 = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadUnder1);
      REQUIRE(hadUnder2);
      // increment prefix
      REQUIRE(++val == UnderlyingType(43));
      val.revert();
      REQUIRE(val == UnderlyingType(42));
      REQUIRE(++val == UnderlyingType(43));
      val.commit();
      REQUIRE(val == UnderlyingType(43));
      // increment postfix
      REQUIRE(val++ == UnderlyingType(43));
      val.revert();
      REQUIRE(val == UnderlyingType(43));
      REQUIRE(val++ == UnderlyingType(43));
      val.commit();
      REQUIRE(val == UnderlyingType(44));
      // decrement prefix
      REQUIRE(--val == UnderlyingType(43));
      val.revert();
      REQUIRE(val == UnderlyingType(44));
      REQUIRE(--val == UnderlyingType(43));
      val.commit();
      REQUIRE(val == UnderlyingType(43));
      // decrement postfix
      REQUIRE(val-- == UnderlyingType(43));
      val.revert();
      REQUIRE(val == UnderlyingType(43));
      REQUIRE(val-- == UnderlyingType(43));
      val.commit();
      REQUIRE(val == UnderlyingType(42));
    }
  }
};

TEST_CASE("SafeUint tests", "[unit][safevars][safeuint]") {
  SafeUintTester<8>()();
  SafeUintTester<16>()();
  SafeUintTester<32>()();
  SafeUintTester<64>()();

  SafeUintTester<24>()();
  SafeUintTester<40>()();
  SafeUintTester<48>()();
  SafeUintTester<56>()();
  SafeUintTester<72>()();
  SafeUintTester<80>()();
  SafeUintTester<88>()();
  SafeUintTester<96>()();
  SafeUintTester<104>()();
  SafeUintTester<112>()();
  SafeUintTester<120>()();
  SafeUintTester<128>()();
  SafeUintTester<136>()();
  SafeUintTester<144>()();
  SafeUintTester<152>()();
  SafeUintTester<160>()();
  SafeUintTester<168>()();
  SafeUintTester<176>()();
  SafeUintTester<184>()();
  SafeUintTester<192>()();
  SafeUintTester<200>()();
  SafeUintTester<208>()();
  SafeUintTester<216>()();
  SafeUintTester<224>()();
  SafeUintTester<232>()();
  SafeUintTester<240>()();
  SafeUintTester<248>()();
  SafeUintTester<256>()();
}

namespace {

using boost::multiprecision::cpp_int;

enum class UintOracleKind { Zero, Exact, Overflow };

// Independent unbounded oracle: the product is computed with cpp_int and
// classified against the exact numeric_limits range of T.
template <typename T>
UintOracleKind oracleMultiplyUnsigned(const T& lhs, const T& rhs, T& result) {
  const cpp_int product = cpp_int(lhs) * cpp_int(rhs);
  const cpp_int maximum = cpp_int(std::numeric_limits<T>::max());
  if (product > maximum) return UintOracleKind::Overflow;
  result = static_cast<T>(product);
  return product == 0 ? UintOracleKind::Zero : UintOracleKind::Exact;
}

template <int Size>
void checkSafeUintMultiplicationOracle() {
  using T = typename UnderlyingType<Size>::type;
  const T zero = T(0);
  const T one = T(1);
  const T two = T(2);
  const T three = T(3);
  const T seven = T(7);
  const T maximum = std::numeric_limits<T>::max();

  // Zero is returned literally by every overload, including the signed one.
  REQUIRE((SafeUint_t<Size>(zero) * SafeUint_t<Size>(zero)) == zero);
  REQUIRE((SafeUint_t<Size>(maximum) * SafeUint_t<Size>(zero)) == zero);
  REQUIRE((SafeUint_t<Size>(zero) * SafeUint_t<Size>(maximum)) == zero);
  REQUIRE((SafeUint_t<Size>(maximum) * zero) == zero);
  REQUIRE((SafeUint_t<Size>(zero) * maximum) == zero);
  REQUIRE((SafeUint_t<Size>(maximum) * int(0)) == zero);
  REQUIRE((SafeUint_t<Size>(zero) * int(0)) == zero);
  REQUIRE((SafeUint_t<Size>(zero) * int(-1)) == zero);

  // Exact products match the unbounded oracle.
  T expected = zero;
  REQUIRE(oracleMultiplyUnsigned(three, seven, expected) == UintOracleKind::Exact);
  REQUIRE((SafeUint_t<Size>(three) * SafeUint_t<Size>(seven)) == expected);
  REQUIRE((SafeUint_t<Size>(three) * seven) == expected);
  REQUIRE((SafeUint_t<Size>(three) * int(7)) == expected);
  REQUIRE(oracleMultiplyUnsigned(one, maximum, expected) == UintOracleKind::Exact);
  REQUIRE((SafeUint_t<Size>(one) * SafeUint_t<Size>(maximum)) == expected);
  REQUIRE((SafeUint_t<Size>(maximum) * one) == expected);

  // Overflow matches the oracle.
  REQUIRE(oracleMultiplyUnsigned(maximum, two, expected) == UintOracleKind::Overflow);
  REQUIRE_THROWS_AS(SafeUint_t<Size>(maximum) * SafeUint_t<Size>(two), std::overflow_error);
  REQUIRE_THROWS_AS(SafeUint_t<Size>(maximum) * two, std::overflow_error);
  REQUIRE_THROWS_AS(SafeUint_t<Size>(maximum) * int(2), std::overflow_error);

  // Negative signed factors remain rejected for nonzero values.
  REQUIRE_THROWS_AS(SafeUint_t<Size>(one) * int(-1), std::underflow_error);
  REQUIRE_THROWS_AS(SafeUint_t<Size>(maximum) * int(-1), std::underflow_error);

  // All-width boundary matrix for the multiply and multiply-assign overloads,
  // including the probe adjacent to max/2 and max/3.
  const T half = T(maximum / 2);
  const T halfPlusOne = T(half + 1);
  const T third = T(maximum / 3);
  const T boundary[] = {zero, one, maximum, half, halfPlusOne, third};
  for (const T& lhs : boundary) {
    for (const T& rhs : boundary) {
      T expected = zero;
      const UintOracleKind kind = oracleMultiplyUnsigned(lhs, rhs, expected);
      SafeUint_t<Size> safeLhs(lhs);
      SafeUint_t<Size> safeRhs(rhs);
      SafeUint_t<Size> compoundSafe(lhs);
      compoundSafe.commit();
      SafeUint_t<Size> compoundUint(lhs);
      compoundUint.commit();
      if (kind == UintOracleKind::Overflow) {
        REQUIRE_THROWS_AS(safeLhs * safeRhs, std::overflow_error);
        REQUIRE_THROWS_AS(safeLhs * rhs, std::overflow_error);
        REQUIRE_THROWS_AS(compoundSafe *= safeRhs, std::overflow_error);
        REQUIRE_THROWS_AS(compoundUint *= rhs, std::overflow_error);
        REQUIRE(compoundSafe == lhs);
        REQUIRE(compoundUint == lhs);
      } else {
        REQUIRE((safeLhs * safeRhs) == expected);
        REQUIRE((safeLhs * rhs) == expected);
        compoundSafe *= safeRhs;
        compoundUint *= rhs;
        REQUIRE(compoundSafe == expected);
        REQUIRE(compoundUint == expected);
        if (kind == UintOracleKind::Zero) {
          REQUIRE((safeLhs * safeRhs).get() == zero);
          REQUIRE((safeLhs * rhs).get() == zero);
        }
      }
    }
  }

  // Signed overloads: zero in either operand position is literal zero, while a
  // nonzero value times int(-1) remains an underflow that leaves lhs untouched.
  for (const T& lhs : boundary) {
    SafeUint_t<Size> safeLhs(lhs);
    SafeUint_t<Size> compoundInt(lhs);
    compoundInt.commit();
    REQUIRE((safeLhs * int(0)) == zero);
    compoundInt *= int(0);
    REQUIRE(compoundInt == zero);
    if (lhs == zero) {
      REQUIRE((safeLhs * int(-1)) == zero);
    } else {
      REQUIRE_THROWS_AS(safeLhs * int(-1), std::underflow_error);
      SafeUint_t<Size> failing(lhs);
      failing.commit();
      REQUIRE_THROWS_AS(failing *= int(-1), std::underflow_error);
      REQUIRE(failing == lhs);
    }
  }

  // Compound lifecycle: validation before enrollment, revert, self-alias, reference.
  SafeUint_t<Size> failing(maximum);
  failing.commit();
  REQUIRE_THROWS_AS(failing *= two, std::overflow_error);
  failing.revert();
  REQUIRE(failing == maximum);

  SafeUint_t<Size> failingSigned(one);
  failingSigned.commit();
  REQUIRE_THROWS_AS(failingSigned *= int(-1), std::underflow_error);
  failingSigned.revert();
  REQUIRE(failingSigned == one);

  SafeUint_t<Size> zeroed(maximum);
  zeroed.commit();
  zeroed *= zero;
  REQUIRE(zeroed == zero);
  zeroed.revert();
  REQUIRE(zeroed == maximum);

  SafeUint_t<Size> zeroedSigned(one);
  zeroedSigned.commit();
  zeroedSigned *= int(0);
  REQUIRE(zeroedSigned == zero);
  zeroedSigned.revert();
  REQUIRE(zeroedSigned == one);

  SafeUint_t<Size> zeroedNegative(zero);
  zeroedNegative.commit();
  zeroedNegative *= int(-1);
  REQUIRE(zeroedNegative == zero);

  SafeUint_t<Size> self(two);
  self.commit();
  self *= self;
  REQUIRE(self == T(4));

  SafeUint_t<Size> referenced(three);
  referenced.commit();
  SafeUint_t<Size>& returned = (referenced *= two);
  REQUIRE(&returned == &referenced);
  REQUIRE(referenced == T(6));
}

} // namespace

TEST_CASE("SafeUint multiplication oracle across all widths", "[unit][safevars][safeuint]") {
  checkSafeUintMultiplicationOracle<8>();
  checkSafeUintMultiplicationOracle<16>();
  checkSafeUintMultiplicationOracle<24>();
  checkSafeUintMultiplicationOracle<32>();
  checkSafeUintMultiplicationOracle<40>();
  checkSafeUintMultiplicationOracle<48>();
  checkSafeUintMultiplicationOracle<56>();
  checkSafeUintMultiplicationOracle<64>();
  checkSafeUintMultiplicationOracle<72>();
  checkSafeUintMultiplicationOracle<80>();
  checkSafeUintMultiplicationOracle<88>();
  checkSafeUintMultiplicationOracle<96>();
  checkSafeUintMultiplicationOracle<104>();
  checkSafeUintMultiplicationOracle<112>();
  checkSafeUintMultiplicationOracle<120>();
  checkSafeUintMultiplicationOracle<128>();
  checkSafeUintMultiplicationOracle<136>();
  checkSafeUintMultiplicationOracle<144>();
  checkSafeUintMultiplicationOracle<152>();
  checkSafeUintMultiplicationOracle<160>();
  checkSafeUintMultiplicationOracle<168>();
  checkSafeUintMultiplicationOracle<176>();
  checkSafeUintMultiplicationOracle<184>();
  checkSafeUintMultiplicationOracle<192>();
  checkSafeUintMultiplicationOracle<200>();
  checkSafeUintMultiplicationOracle<208>();
  checkSafeUintMultiplicationOracle<216>();
  checkSafeUintMultiplicationOracle<224>();
  checkSafeUintMultiplicationOracle<232>();
  checkSafeUintMultiplicationOracle<240>();
  checkSafeUintMultiplicationOracle<248>();
  checkSafeUintMultiplicationOracle<256>();
}

TEST_CASE("SafeUint multiplication results are owner-detached", "[unit][safevars][safeuint]") {
  DynamicContract owner(
    "SafeUintMultiplicationOwner", Address(Utils::randBytes(20)),
    Address(Utils::randBytes(20)), uint64_t(1)
  );
  SafeUint_t<32> owned(&owner, uint32_t(6));
  SafeUint_t<32> result = owned * SafeUint_t<32>(uint32_t(7));
  REQUIRE(result == uint32_t(42));
  // A detached result is a plain local value: enabling registration must not
  // consult the source contract's mutable-access state.
  REQUIRE_NOTHROW(result.enableRegister());
  result.commit();
  result.revert();
  REQUIRE(result == uint32_t(42));

  SafeUint_t<32> intResult = owned * int(7);
  REQUIRE(intResult == uint32_t(42));
  REQUIRE_NOTHROW(intResult.enableRegister());
}

namespace {

using boost::multiprecision::cpp_int;

// Independent unbounded oracle: quotient and remainder are computed with
// cpp_int and narrowed back to the exact underlying type of the wrapper.
template <typename T>
void oracleDivideUnsigned(const T& dividend, const T& divisor, T& quotient, T& remainder) {
  const cpp_int lhs = cpp_int(dividend);
  const cpp_int rhs = cpp_int(divisor);
  quotient = static_cast<T>(lhs / rhs);
  remainder = static_cast<T>(lhs % rhs);
}

template <int Size>
void checkSafeUintDivisionOracle() {
  using T = typename UnderlyingType<Size>::type;
  const T zero = T(0);
  const T one = T(1);
  const T two = T(2);
  const T three = T(3);
  const T seven = T(7);
  const T maximum = std::numeric_limits<T>::max();

  const T dividends[] = {
    zero, one, two, seven, maximum, T(maximum / T(2)),
    T(maximum / T(2) + T(1)), T(maximum - T(1))
  };
  const T divisors[] = {one, two, three, seven, T(maximum / T(3)), maximum};

  for (const T& dividend : dividends) {
    for (const T& divisor : divisors) {
      T expectedQuotient = zero;
      T expectedRemainder = zero;
      oracleDivideUnsigned(dividend, divisor, expectedQuotient, expectedRemainder);

      const SafeUint_t<Size> lhs(dividend);
      const SafeUint_t<Size> rhs(divisor);

      REQUIRE((lhs / rhs) == expectedQuotient);
      REQUIRE((lhs / divisor) == expectedQuotient);
      REQUIRE((lhs % rhs) == expectedRemainder);
      REQUIRE((lhs % divisor) == expectedRemainder);

      // A zero dividend is literal zero for every unsigned overload.
      if (dividend == zero) {
        REQUIRE((lhs / rhs).get() == zero);
        REQUIRE((lhs / divisor).get() == zero);
        REQUIRE((lhs % rhs).get() == zero);
        REQUIRE((lhs % divisor).get() == zero);
      }

      SafeUint_t<Size> compoundSafe(dividend);
      compoundSafe.commit();
      SafeUint_t<Size>& returnedQuotient = (compoundSafe /= rhs);
      REQUIRE(&returnedQuotient == &compoundSafe);
      REQUIRE(compoundSafe == expectedQuotient);
      compoundSafe.revert();
      REQUIRE(compoundSafe == dividend);

      SafeUint_t<Size> compoundUint(dividend);
      compoundUint.commit();
      compoundUint /= divisor;
      REQUIRE(compoundUint == expectedQuotient);
      compoundUint.revert();
      REQUIRE(compoundUint == dividend);

      SafeUint_t<Size> compoundModSafe(dividend);
      compoundModSafe.commit();
      SafeUint_t<Size>& returnedRemainder = (compoundModSafe %= rhs);
      REQUIRE(&returnedRemainder == &compoundModSafe);
      REQUIRE(compoundModSafe == expectedRemainder);
      compoundModSafe.revert();
      REQUIRE(compoundModSafe == dividend);

      SafeUint_t<Size> compoundModUint(dividend);
      compoundModUint.commit();
      compoundModUint %= divisor;
      REQUIRE(compoundModUint == expectedRemainder);
      compoundModUint.revert();
      REQUIRE(compoundModUint == dividend);
    }
  }

  // Signed overloads: positive divisors are supported.
  const int intDivisors[] = {1, 2, 3, 7};
  for (const T& dividend : dividends) {
    const SafeUint_t<Size> lhs(dividend);
    for (const int& divisor : intDivisors) {
      const T expectedQuotient = static_cast<T>(cpp_int(dividend) / cpp_int(divisor));
      const T expectedRemainder = static_cast<T>(cpp_int(dividend) % cpp_int(divisor));
      REQUIRE((lhs / divisor) == expectedQuotient);
      REQUIRE((lhs % divisor) == expectedRemainder);

      SafeUint_t<Size> compoundSafe(dividend);
      compoundSafe.commit();
      compoundSafe /= divisor;
      REQUIRE(compoundSafe == expectedQuotient);
      compoundSafe.revert();
      REQUIRE(compoundSafe == dividend);

      SafeUint_t<Size> compoundModSafe(dividend);
      compoundModSafe.commit();
      compoundModSafe %= divisor;
      REQUIRE(compoundModSafe == expectedRemainder);
      compoundModSafe.revert();
      REQUIRE(compoundModSafe == dividend);
    }
  }

  // Zero dividend with a positive signed divisor is zero, not an error.
  REQUIRE((SafeUint_t<Size>(zero) / int(7)) == zero);
  REQUIRE((SafeUint_t<Size>(zero) % int(7)) == zero);
  SafeUint_t<Size> zeroCompound(zero);
  zeroCompound.commit();
  zeroCompound /= int(7);
  REQUIRE(zeroCompound == zero);
  zeroCompound %= int(7);
  REQUIRE(zeroCompound == zero);

  // Zero divisors are rejected and leave committed state untouched.
  SafeUint_t<Size> failing(maximum);
  failing.commit();
  REQUIRE_THROWS_AS(failing / SafeUint_t<Size>(zero), std::domain_error);
  REQUIRE_THROWS_AS(failing / zero, std::domain_error);
  REQUIRE_THROWS_AS(failing % SafeUint_t<Size>(zero), std::domain_error);
  REQUIRE_THROWS_AS(failing % zero, std::domain_error);
  REQUIRE_THROWS_AS(failing / int(0), std::domain_error);
  REQUIRE_THROWS_AS(failing % int(0), std::domain_error);
  REQUIRE_THROWS_AS(failing /= SafeUint_t<Size>(zero), std::domain_error);
  REQUIRE_THROWS_AS(failing /= zero, std::domain_error);
  REQUIRE_THROWS_AS(failing %= SafeUint_t<Size>(zero), std::domain_error);
  REQUIRE_THROWS_AS(failing %= zero, std::domain_error);
  REQUIRE_THROWS_AS(failing /= int(0), std::domain_error);
  REQUIRE_THROWS_AS(failing %= int(0), std::domain_error);
  REQUIRE(failing == maximum);
  failing.revert();
  REQUIRE(failing == maximum);

  // Negative signed divisors are rejected consistently, including when the
  // dividend is zero, without an accidental unsigned conversion.
  REQUIRE_THROWS_AS(SafeUint_t<Size>(maximum) / int(-2), std::domain_error);
  REQUIRE_THROWS_AS(SafeUint_t<Size>(maximum) % int(-2), std::domain_error);
  REQUIRE_THROWS_AS(SafeUint_t<Size>(zero) / int(-2), std::domain_error);
  REQUIRE_THROWS_AS(SafeUint_t<Size>(zero) % int(-2), std::domain_error);

  SafeUint_t<Size> negativeCompound(maximum);
  negativeCompound.commit();
  REQUIRE_THROWS_AS(negativeCompound /= int(-2), std::domain_error);
  REQUIRE(negativeCompound == maximum);
  REQUIRE_THROWS_AS(negativeCompound %= int(-2), std::domain_error);
  REQUIRE(negativeCompound == maximum);
  negativeCompound.revert();
  REQUIRE(negativeCompound == maximum);

  SafeUint_t<Size> negativeZeroCompound(zero);
  negativeZeroCompound.commit();
  REQUIRE_THROWS_AS(negativeZeroCompound /= int(-2), std::domain_error);
  REQUIRE_THROWS_AS(negativeZeroCompound %= int(-2), std::domain_error);
  REQUIRE(negativeZeroCompound == zero);

  // Self-alias: x / x == 1 and x % x == 0 for a nonzero value.
  SafeUint_t<Size> self(maximum);
  self.commit();
  self /= self;
  REQUIRE(self == one);
  self.revert();
  REQUIRE(self == maximum);
  self %= self;
  REQUIRE(self == zero);
}

} // namespace

TEST_CASE("SafeUint division and modulus zero-dividend oracle", "[unit][safevars][safeuint][safeuint-zero-dividend]") {
  checkSafeUintDivisionOracle<8>();
  checkSafeUintDivisionOracle<16>();
  checkSafeUintDivisionOracle<24>();
  checkSafeUintDivisionOracle<32>();
  checkSafeUintDivisionOracle<40>();
  checkSafeUintDivisionOracle<48>();
  checkSafeUintDivisionOracle<56>();
  checkSafeUintDivisionOracle<64>();
  checkSafeUintDivisionOracle<72>();
  checkSafeUintDivisionOracle<80>();
  checkSafeUintDivisionOracle<88>();
  checkSafeUintDivisionOracle<96>();
  checkSafeUintDivisionOracle<104>();
  checkSafeUintDivisionOracle<112>();
  checkSafeUintDivisionOracle<120>();
  checkSafeUintDivisionOracle<128>();
  checkSafeUintDivisionOracle<136>();
  checkSafeUintDivisionOracle<144>();
  checkSafeUintDivisionOracle<152>();
  checkSafeUintDivisionOracle<160>();
  checkSafeUintDivisionOracle<168>();
  checkSafeUintDivisionOracle<176>();
  checkSafeUintDivisionOracle<184>();
  checkSafeUintDivisionOracle<192>();
  checkSafeUintDivisionOracle<200>();
  checkSafeUintDivisionOracle<208>();
  checkSafeUintDivisionOracle<216>();
  checkSafeUintDivisionOracle<224>();
  checkSafeUintDivisionOracle<232>();
  checkSafeUintDivisionOracle<240>();
  checkSafeUintDivisionOracle<248>();
  checkSafeUintDivisionOracle<256>();
}

TEST_CASE("SafeUint division results are owner-detached", "[unit][safevars][safeuint][safeuint-zero-dividend]") {
  DynamicContract owner(
    "SafeUintDivisionOwner", Address(Utils::randBytes(20)),
    Address(Utils::randBytes(20)), uint64_t(1)
  );
  SafeUint_t<32> owned(&owner, uint32_t(0));
  SafeUint_t<32> quotient = owned / SafeUint_t<32>(uint32_t(7));
  REQUIRE(quotient == uint32_t(0));
  // A detached result is a plain local value: enabling registration must not
  // consult the source contract's mutable-access state.
  REQUIRE_NOTHROW(quotient.enableRegister());
  quotient.commit();
  quotient.revert();
  REQUIRE(quotient == uint32_t(0));

  SafeUint_t<32> remainder = owned % SafeUint_t<32>(uint32_t(7));
  REQUIRE(remainder == uint32_t(0));
  REQUIRE_NOTHROW(remainder.enableRegister());

  SafeUint_t<32> compound(&owner, uint32_t(0));
  compound.commit();
  compound /= uint32_t(7);
  REQUIRE(compound == uint32_t(0));
  compound.revert();
  REQUIRE(compound == uint32_t(0));
}

namespace {

using boost::multiprecision::cpp_int;

// Exposes the protected enrollment flag so the oracle can prove that a rejected
// assignment never registers the field with its owner.
template <int Size> struct InspectableSafeUint : SafeUint_t<Size> {
  using SafeUint_t<Size>::SafeUint_t;
  using SafeUint_t<Size>::operator=;
  bool registeredForTest() const { return this->isRegistered(); }
};

// Independent unbounded oracle: representability is decided with cpp_int against
// the exact numeric_limits range of the underlying type instead of duplicating
// the assignment guard.
template <typename T>
bool oracleIntAssignmentFits(int value) {
  if (value < 0) return false;
  return cpp_int(value) <= cpp_int(std::numeric_limits<T>::max());
}

template <int Size>
void checkSafeUintIntAssignmentRange() {
  using T = typename UnderlyingType<Size>::type;
  const T zero = T(0);
  const T three = T(3);
  const T seven = T(7);
  const T maximum = std::numeric_limits<T>::max();

  // Detached fixture: every int candidate either stores its exact value or is
  // rejected before the current and prior values change.
  const int candidates[] = {0, 1, 3, 7, std::numeric_limits<int>::max()};
  for (const int candidate : candidates) {
    InspectableSafeUint<Size> val(seven);
    val.commit();
    if (oracleIntAssignmentFits<T>(candidate)) {
      SafeUint_t<Size>& returned = (val = candidate);
      REQUIRE(&returned == static_cast<SafeUint_t<Size>*>(&val));
      REQUIRE(val == static_cast<T>(candidate));
      val.commit();
      REQUIRE(val == static_cast<T>(candidate));
      val.revert();
      REQUIRE(val == static_cast<T>(candidate));
    } else {
      REQUIRE_THROWS_AS(val = candidate, std::overflow_error);
      REQUIRE(val == seven);
      REQUIRE_FALSE(val.registeredForTest());
      val.revert();
      REQUIRE(val == seven);
    }
  }

  // Zero and the exact maximum assign normally at every width where an int can
  // represent the maximum; one past the maximum rejects without truncation.
  if (cpp_int(maximum) <= cpp_int(std::numeric_limits<int>::max())) {
    const int exactMaximum = static_cast<int>(maximum);
    InspectableSafeUint<Size> exact(zero);
    exact.commit();
    exact = exactMaximum;
    REQUIRE(exact == maximum);
    exact.commit();
    REQUIRE(exact == maximum);

    if (cpp_int(exactMaximum) + 1 <= cpp_int(std::numeric_limits<int>::max())) {
      const int tooLarge = exactMaximum + 1;
      REQUIRE_FALSE(oracleIntAssignmentFits<T>(tooLarge));
      InspectableSafeUint<Size> rejected(maximum);
      rejected.commit();
      REQUIRE_THROWS_AS(rejected = tooLarge, std::overflow_error);
      REQUIRE(rejected == maximum);
      REQUIRE_FALSE(rejected.registeredForTest());
      rejected.revert();
      REQUIRE(rejected == maximum);
    }
  }

  // A failed assignment after a prior valid write leaves the committed value
  // intact and does not enroll the field.
  if (cpp_int(maximum) < cpp_int(std::numeric_limits<int>::max())) {
    const int tooLarge = static_cast<int>(maximum) + 1;
    InspectableSafeUint<Size> prior(zero);
    prior.commit();
    prior = int(3);
    prior.commit();
    REQUIRE(prior == three);
    REQUIRE_THROWS_AS(prior = tooLarge, std::overflow_error);
    REQUIRE(prior == three);
    REQUIRE_FALSE(prior.registeredForTest());
    prior.revert();
    REQUIRE(prior == three);
  }

  // Negative int remains rejected by the pre-existing sign guard.
  InspectableSafeUint<Size> negative(seven);
  negative.commit();
  REQUIRE_THROWS_AS(negative = int(-1), std::domain_error);
  REQUIRE(negative == seven);
  REQUIRE_FALSE(negative.registeredForTest());
  negative.revert();
  REQUIRE(negative == seven);

  // Full-width uint_t assignment stays exact for every width.
  InspectableSafeUint<Size> fullWidth(zero);
  fullWidth.commit();
  fullWidth = maximum;
  REQUIRE(fullWidth == maximum);
  fullWidth.commit();
  REQUIRE(fullWidth == maximum);
  fullWidth.revert();
  REQUIRE(fullWidth == maximum);
}

} // namespace

TEST_CASE("SafeUint int assignment range is rejected before enrollment", "[unit][safevars][safeuint][safeuint-int-assign-range]") {
  checkSafeUintIntAssignmentRange<8>();
  checkSafeUintIntAssignmentRange<16>();
  checkSafeUintIntAssignmentRange<24>();
  checkSafeUintIntAssignmentRange<32>();
  checkSafeUintIntAssignmentRange<40>();
  checkSafeUintIntAssignmentRange<48>();
  checkSafeUintIntAssignmentRange<56>();
  checkSafeUintIntAssignmentRange<64>();
  checkSafeUintIntAssignmentRange<72>();
  checkSafeUintIntAssignmentRange<80>();
  checkSafeUintIntAssignmentRange<88>();
  checkSafeUintIntAssignmentRange<96>();
  checkSafeUintIntAssignmentRange<104>();
  checkSafeUintIntAssignmentRange<112>();
  checkSafeUintIntAssignmentRange<120>();
  checkSafeUintIntAssignmentRange<128>();
  checkSafeUintIntAssignmentRange<136>();
  checkSafeUintIntAssignmentRange<144>();
  checkSafeUintIntAssignmentRange<152>();
  checkSafeUintIntAssignmentRange<160>();
  checkSafeUintIntAssignmentRange<168>();
  checkSafeUintIntAssignmentRange<176>();
  checkSafeUintIntAssignmentRange<184>();
  checkSafeUintIntAssignmentRange<192>();
  checkSafeUintIntAssignmentRange<200>();
  checkSafeUintIntAssignmentRange<208>();
  checkSafeUintIntAssignmentRange<216>();
  checkSafeUintIntAssignmentRange<224>();
  checkSafeUintIntAssignmentRange<232>();
  checkSafeUintIntAssignmentRange<240>();
  checkSafeUintIntAssignmentRange<248>();
  checkSafeUintIntAssignmentRange<256>();

  // Owner-backed fixture: rejection must not consult or enroll the field.
  DynamicContract owner8(
    "SafeUintIntAssignOwner8", Address(Utils::randBytes(20)),
    Address(Utils::randBytes(20)), uint64_t(1)
  );
  InspectableSafeUint<8> owned8(&owner8, uint8_t(7));
  REQUIRE(owned8 == uint8_t(7));
  REQUIRE_FALSE(owned8.registeredForTest());
  REQUIRE_THROWS_AS(owned8 = int(256), std::overflow_error);
  REQUIRE(owned8 == uint8_t(7));
  REQUIRE_FALSE(owned8.registeredForTest());

  DynamicContract owner16(
    "SafeUintIntAssignOwner16", Address(Utils::randBytes(20)),
    Address(Utils::randBytes(20)), uint64_t(1)
  );
  InspectableSafeUint<16> owned16(&owner16, uint16_t(9));
  REQUIRE(owned16 == uint16_t(9));
  REQUIRE_FALSE(owned16.registeredForTest());
  REQUIRE_THROWS_AS(owned16 = int(65536), std::overflow_error);
  REQUIRE(owned16 == uint16_t(9));
  REQUIRE_FALSE(owned16.registeredForTest());

  DynamicContract owner32(
    "SafeUintIntAssignOwner32", Address(Utils::randBytes(20)),
    Address(Utils::randBytes(20)), uint64_t(1)
  );
  InspectableSafeUint<32> owned32(&owner32, uint32_t(5));
  REQUIRE_THROWS_AS(owned32 = int(-1), std::domain_error);
  REQUIRE(owned32 == uint32_t(5));
  REQUIRE_FALSE(owned32.registeredForTest());
}

