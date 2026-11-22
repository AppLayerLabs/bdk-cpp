/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/variables/safeint.h"
#include "contract/dynamiccontract.h"

#include "utils/intconv.h" // UnderlyingType

// Helper struct and templates for testing multiple types
template <int Size> struct UnderlyingType;

// C++ native types
template <> struct UnderlyingType<8> { using type = int8_t; };
template <> struct UnderlyingType<16> { using type = int16_t; };
template <> struct UnderlyingType<32> { using type = int32_t; };
template <> struct UnderlyingType<64> { using type = int64_t; };

// Boost types
template<> struct UnderlyingType<24> { using type = int24_t; };
template<> struct UnderlyingType<40> { using type = int40_t; };
template<> struct UnderlyingType<48> { using type = int48_t; };
template<> struct UnderlyingType<56> { using type = int56_t; };
template<> struct UnderlyingType<72> { using type = int72_t; };
template<> struct UnderlyingType<80> { using type = int80_t; };
template<> struct UnderlyingType<88> { using type = int88_t; };
template<> struct UnderlyingType<96> { using type = int96_t; };
template<> struct UnderlyingType<104> { using type = int104_t; };
template<> struct UnderlyingType<112> { using type = int112_t; };
template<> struct UnderlyingType<120> { using type = int120_t; };
template<> struct UnderlyingType<128> { using type = int128_t; };
template<> struct UnderlyingType<136> { using type = int136_t; };
template<> struct UnderlyingType<144> { using type = int144_t; };
template<> struct UnderlyingType<152> { using type = int152_t; };
template<> struct UnderlyingType<160> { using type = int160_t; };
template<> struct UnderlyingType<168> { using type = int168_t; };
template<> struct UnderlyingType<176> { using type = int176_t; };
template<> struct UnderlyingType<184> { using type = int184_t; };
template<> struct UnderlyingType<192> { using type = int192_t; };
template<> struct UnderlyingType<200> { using type = int200_t; };
template<> struct UnderlyingType<208> { using type = int208_t; };
template<> struct UnderlyingType<216> { using type = int216_t; };
template<> struct UnderlyingType<224> { using type = int224_t; };
template<> struct UnderlyingType<232> { using type = int232_t; };
template<> struct UnderlyingType<240> { using type = int240_t; };
template<> struct UnderlyingType<248> { using type = int248_t; };
template<> struct UnderlyingType<256> { using type = int256_t; };

// Helper template for testing all types
template <int Size> struct SafeIntTester {
  using SafeInt = SafeInt_t<Size>;
  using UnderlyingType = typename UnderlyingType<Size>::type;

  void operator()() const {
    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> underlying type") {
      SafeInt val;
      REQUIRE(std::is_same_v<std::decay_t<decltype(val.get())>, std::decay_t<UnderlyingType>>);
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> constructor") {
      SafeInt val(UnderlyingType(-42));
      SafeInt copyVal(val);
      REQUIRE(val == UnderlyingType(-42));
      REQUIRE(copyVal == val);
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator+") {
      SafeInt valPos(UnderlyingType(42));
      SafeInt valMin(UnderlyingType(-42));
      SafeInt valOver(std::numeric_limits<UnderlyingType>::max());
      SafeInt valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadUnder1 = false;
      bool hadUnder2 = false;
      // catch over/underflow
      try { valOver = valOver + valPos; } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver = valOver + UnderlyingType(1); } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valUnder = valUnder + valMin; } catch (std::underflow_error& e) { hadUnder1 = true; }
      try { valUnder = valUnder + UnderlyingType(-1); } catch (std::underflow_error& e) { hadUnder2 = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadUnder1);
      REQUIRE(hadUnder2);
      // operate with int
      SafeInt val(UnderlyingType(-42));
      val = val + UnderlyingType(5);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val = val + UnderlyingType(5);
      val.commit();
      REQUIRE(val == UnderlyingType(-37));
      // operate with SafeInt
      SafeInt sum(UnderlyingType(10));
      val = val + sum;
      val.revert();
      REQUIRE(val == UnderlyingType(-37));
      val = val + sum;
      val.commit();
      REQUIRE(val == UnderlyingType(-27));
      // For coverage (operate with 0)
      REQUIRE(val + UnderlyingType(0) == val);
      REQUIRE(val + SafeInt(UnderlyingType(0)) == val);
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator-") {
      SafeInt valPos(UnderlyingType(1));
      SafeInt valMin(UnderlyingType(-1));
      SafeInt valOver(std::numeric_limits<UnderlyingType>::max());
      SafeInt valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadUnder1 = false;
      bool hadUnder2 = false;
      // catch over/underflow
      try { valOver = valOver - valMin; } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver = valOver - UnderlyingType(-1); } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valUnder = valUnder - valPos; } catch (std::underflow_error& e) { hadUnder1 = true; }
      try { valUnder = valUnder - UnderlyingType(1); } catch (std::underflow_error& e) { hadUnder2 = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadUnder1);
      REQUIRE(hadUnder2);
      // operate with int
      SafeInt val(UnderlyingType(-42));
      val = val - UnderlyingType(5);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val = val - UnderlyingType(5);
      val.commit();
      REQUIRE(val == UnderlyingType(-47));
      // operate with SafeInt
      SafeInt sub(UnderlyingType(10));
      val = val - sub;
      val.revert();
      REQUIRE(val == UnderlyingType(-47));
      val = val - sub;
      val.commit();
      REQUIRE(val == UnderlyingType(-57));
      // For coverage (operate with 0)
      REQUIRE(val - UnderlyingType(0) == val);
      REQUIRE(val - SafeInt(UnderlyingType(0)) == val);
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator*") {
      SafeInt valPos(UnderlyingType(42));
      SafeInt valZero(UnderlyingType(0));
      SafeInt valOver(std::numeric_limits<UnderlyingType>::max());
      SafeInt valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadUnder1 = false;
      bool hadUnder2 = false;
      // multiplication by zero yields literal zero (both operand positions)
      REQUIRE((valPos * valZero) == UnderlyingType(0));
      REQUIRE((valPos * UnderlyingType(0)) == UnderlyingType(0));
      REQUIRE((valZero * valPos) == UnderlyingType(0));
      REQUIRE((valZero * UnderlyingType(42)) == UnderlyingType(0));
      // catch over/underflow
      try { valOver = valOver * valPos; } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver = valOver * UnderlyingType(2); } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valUnder = valUnder * valPos; } catch (std::underflow_error& e) { hadUnder1 = true; }
      try { valUnder = valUnder * UnderlyingType(2); } catch (std::underflow_error& e) { hadUnder2 = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadUnder1);
      REQUIRE(hadUnder2);
      // operate with int
      SafeInt val(UnderlyingType(-42));
      val = val * UnderlyingType(2);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val = val * UnderlyingType(2);
      val.commit();
      REQUIRE(val == UnderlyingType(-84));
      val = UnderlyingType(-42); val.commit(); // reset to ensure fit into minimum (SafeInt<8>)
      // operate with SafeInt
      SafeInt mul(UnderlyingType(2));
      val = val * mul;
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val = val * mul;
      val.commit();
      REQUIRE(val == UnderlyingType(-84));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator/") {
      SafeInt valPos(UnderlyingType(42));
      SafeInt valMin(UnderlyingType(-1));
      SafeInt valZero(UnderlyingType(0));
      SafeInt valOver(std::numeric_limits<UnderlyingType>::min());
      bool hadZero1 = false;
      bool hadZero2 = false;
      bool hadOver1 = false;
      bool hadOver2 = false;
      // catch overflow and div by zero
      try { valPos = valPos / valZero; } catch (std::domain_error& e) { hadZero1 = true; }
      try { valPos = valPos / UnderlyingType(0); } catch (std::domain_error& e) { hadZero2 = true; }
      try { valOver = valOver / valMin; } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver = valOver / UnderlyingType(-1); } catch (std::overflow_error& e) { hadOver2 = true; }
      REQUIRE(hadZero1);
      REQUIRE(hadZero2);
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      // operate with int
      SafeInt val(UnderlyingType(-42));
      val = val / UnderlyingType(2);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val = val / UnderlyingType(2);
      val.commit();
      REQUIRE(val == UnderlyingType(-21));
      // operate with SafeInt
      SafeInt div(UnderlyingType(3));
      val = val / div;
      val.revert();
      REQUIRE(val == UnderlyingType(-21));
      val = val / div;
      val.commit();
      REQUIRE(val == UnderlyingType(-7));
      // For coverage
      SafeInt valOne(UnderlyingType(1));
      REQUIRE(valOver / valOne == valOver);
      REQUIRE(valOver / UnderlyingType(1) == valOver);
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator%") {
      SafeInt val(UnderlyingType(-42));
      SafeInt valZero(UnderlyingType(0));
      bool hadZero1 = false;
      bool hadZero2 = false;
      // catch mod by zero
      try { val = val % valZero; } catch (std::domain_error& e) { hadZero1 = true; }
      try { val = val % UnderlyingType(0); } catch (std::domain_error& e) { hadZero2 = true; }
      REQUIRE(hadZero1);
      REQUIRE(hadZero2);
      // operate with int
      val = val % UnderlyingType(9);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val = val % UnderlyingType(9);
      val.commit();
      REQUIRE(val == UnderlyingType(-6));
      // operate with SafeInt
      SafeInt mod(UnderlyingType(4));
      val = val % mod;
      val.revert();
      REQUIRE(val == UnderlyingType(-6));
      val = val % mod;
      val.commit();
      REQUIRE(val == UnderlyingType(-2));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator&, | and ^ (int)") {
      SafeInt val1(UnderlyingType(0b10101010));
      SafeInt val2(UnderlyingType(0b10101010));
      SafeInt val3(UnderlyingType(0b10101010));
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

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator&, | and ^ (SafeInt)") {
      SafeInt val1(UnderlyingType(0b10101010));
      SafeInt val2(UnderlyingType(0b10101010));
      SafeInt val3(UnderlyingType(0b10101010));
      SafeInt val4(UnderlyingType(0b10101010));
      SafeInt val5(UnderlyingType(0b10101010));
      SafeInt valOp(UnderlyingType(0b11110000));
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

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator<< and >>") {
      SafeInt val4(UnderlyingType(0b10101010));
      SafeInt val5(UnderlyingType(0b10101010));
      // bitwise left shift
      val4 = val4 << 2;
      val4.revert();
      REQUIRE(val4 == UnderlyingType(0b10101010));
      val4 = val4 << 2;
      val4.commit();
      REQUIRE(val4 == UnderlyingType(0b1010101000));
      // bitwise right shift
      val5 = val5 >> 2;
      val5.revert();
      REQUIRE(val5 == UnderlyingType(0b10101010));
      val5 = val5 >> 2;
      val5.commit();
      REQUIRE(val5 == UnderlyingType((Size == 8) ? 0b11101010 : 0b00101010)); // https://stackoverflow.com/a/22734721
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator!, && and ||") {
      SafeInt val(UnderlyingType(0));
      // logical NOT
      val = !val;
      val.revert();
      REQUIRE(val == UnderlyingType(0));
      val = !val;
      val.commit();
      REQUIRE(val == UnderlyingType(1));
      // logical AND (int)
      val = val && UnderlyingType(0);
      val.revert();
      REQUIRE(val == UnderlyingType(1));
      val = val && UnderlyingType(0);
      val.commit();
      REQUIRE(val == UnderlyingType(0));
      // logical OR (int)
      val = val || UnderlyingType(1);
      val.revert();
      REQUIRE(val == UnderlyingType(0));
      val = val || UnderlyingType(1);
      val.commit();
      REQUIRE(val == UnderlyingType(1));
      // logical AND (SafeInt)
      val = val && SafeInt(UnderlyingType(0));
      val.revert();
      REQUIRE(val == UnderlyingType(1));
      val = val && SafeInt(UnderlyingType(0));
      val.commit();
      REQUIRE(val == UnderlyingType(0));
      // logical OR (SafeInt)
      val = val || SafeInt(UnderlyingType(1));
      val.revert();
      REQUIRE(val == UnderlyingType(0));
      val = val || SafeInt(UnderlyingType(1));
      val.commit();
      REQUIRE(val == UnderlyingType(1));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator== and !=") {
      SafeInt valA1(UnderlyingType(-42));
      SafeInt valA2(UnderlyingType(-42));
      SafeInt valB1(UnderlyingType(-24));
      SafeInt valB2(UnderlyingType(-24));
      // compare int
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
      // compare SafeInt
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

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator<, >, <= and >=") {
      SafeInt valA1(UnderlyingType(-42));
      SafeInt valA2(UnderlyingType(-42));
      SafeInt valB1(UnderlyingType(-41));
      SafeInt valB2(UnderlyingType(-41));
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
      // compare SafeInt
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

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator=") {
      SafeInt val(UnderlyingType(-42));
      // assign int
      val = UnderlyingType(-24);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val = UnderlyingType(-24);
      val.commit();
      REQUIRE(val == UnderlyingType(-24));
      // assign SafeInt
      SafeInt val2(UnderlyingType(-42));
      val = val2;
      val.revert();
      REQUIRE(val == UnderlyingType(-24));
      val = val2;
      val.commit();
      REQUIRE(val == UnderlyingType(-42));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator+=") {
      SafeInt valPos(UnderlyingType(42));
      SafeInt valMin(UnderlyingType(-42));
      SafeInt valOver(std::numeric_limits<UnderlyingType>::max());
      SafeInt valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadUnder1 = false;
      bool hadUnder2 = false;
      // catch over/underflow
      try { valOver += valPos; } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver += UnderlyingType(1); } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valUnder += valMin; } catch (std::underflow_error& e) { hadUnder1 = true; }
      try { valUnder += UnderlyingType(-1); } catch (std::underflow_error& e) { hadUnder2 = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadUnder1);
      REQUIRE(hadUnder2);
      // operate with int
      SafeInt val(UnderlyingType(-42));
      val += UnderlyingType(5);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val += UnderlyingType(5);
      val.commit();
      REQUIRE(val == UnderlyingType(-37));
      // operate with SafeInt
      SafeInt sum(UnderlyingType(10));
      val += sum;
      val.revert();
      REQUIRE(val == UnderlyingType(-37));
      val += sum;
      val.commit();
      REQUIRE(val == UnderlyingType(-27));
      // For coverage (operate with 0)
      val += UnderlyingType(0);
      REQUIRE(val == UnderlyingType(-27));
      val += SafeInt(UnderlyingType(0));
      REQUIRE(val == UnderlyingType(-27));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator-=") {
      SafeInt valPos(UnderlyingType(1));
      SafeInt valMin(UnderlyingType(-1));
      SafeInt valOver(std::numeric_limits<UnderlyingType>::max());
      SafeInt valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadUnder1 = false;
      bool hadUnder2 = false;
      // catch over/underflow
      try { valOver -= valMin; } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver -= UnderlyingType(-1); } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valUnder -= valPos; } catch (std::underflow_error& e) { hadUnder1 = true; }
      try { valUnder -= UnderlyingType(1); } catch (std::underflow_error& e) { hadUnder2 = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadUnder1);
      REQUIRE(hadUnder2);
      // operate with int
      SafeInt val(UnderlyingType(-42));
      val -= UnderlyingType(5);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val -= UnderlyingType(5);
      val.commit();
      REQUIRE(val == UnderlyingType(-47));
      // operate with SafeInt
      SafeInt sub(UnderlyingType(10));
      val -= sub;
      val.revert();
      REQUIRE(val == UnderlyingType(-47));
      val -= sub;
      val.commit();
      REQUIRE(val == UnderlyingType(-57));
      // For coverage (operate with 0)
      REQUIRE(val - UnderlyingType(0) == val);
      REQUIRE(val - SafeInt(UnderlyingType(0)) == val);
      val -= UnderlyingType(0);
      REQUIRE(val == UnderlyingType(-57));
      val -= SafeInt(UnderlyingType(0));
      REQUIRE(val == UnderlyingType(-57));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator*=") {
      SafeInt valPos(UnderlyingType(42));
      SafeInt valZero(UnderlyingType(0));
      SafeInt valOver(std::numeric_limits<UnderlyingType>::max());
      SafeInt valUnder(std::numeric_limits<UnderlyingType>::min());
      bool hadOver1 = false;
      bool hadOver2 = false;
      bool hadUnder1 = false;
      bool hadUnder2 = false;
      // multiplication assignment by zero yields literal zero (both operand positions)
      SafeInt zero1(UnderlyingType(42));
      zero1 *= valZero;
      REQUIRE(zero1 == UnderlyingType(0));
      SafeInt zero2(UnderlyingType(42));
      zero2 *= UnderlyingType(0);
      REQUIRE(zero2 == UnderlyingType(0));
      SafeInt zero3(UnderlyingType(0));
      zero3 *= valPos;
      REQUIRE(zero3 == UnderlyingType(0));
      SafeInt zero4(UnderlyingType(0));
      zero4 *= UnderlyingType(42);
      REQUIRE(zero4 == UnderlyingType(0));
      // catch over/underflow
      try { valOver *= valPos; } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver *= UnderlyingType(2); } catch (std::overflow_error& e) { hadOver2 = true; }
      try { valUnder *= valPos; } catch (std::underflow_error& e) { hadUnder1 = true; }
      try { valUnder *= UnderlyingType(2); } catch (std::underflow_error& e) { hadUnder2 = true; }
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      REQUIRE(hadUnder1);
      REQUIRE(hadUnder2);
      // operate with int
      SafeInt val(UnderlyingType(-42));
      val *= UnderlyingType(2);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val *= UnderlyingType(2);
      val.commit();
      REQUIRE(val == UnderlyingType(-84));
      val = UnderlyingType(-42); val.commit(); // reset to ensure fit into minimum (SafeInt<8>)
      // operate with SafeInt
      SafeInt mul(UnderlyingType(2));
      val *= mul;
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val *= mul;
      val.commit();
      REQUIRE(val == UnderlyingType(-84));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator/=") {
      SafeInt valPos(UnderlyingType(42));
      SafeInt valMin(UnderlyingType(-1));
      SafeInt valZero(UnderlyingType(0));
      SafeInt valOver(std::numeric_limits<UnderlyingType>::min());
      bool hadZero1 = false;
      bool hadZero2 = false;
      bool hadOver1 = false;
      bool hadOver2 = false;
      // catch overflow and div by zero
      try { valPos /= valZero; } catch (std::domain_error& e) { hadZero1 = true; }
      try { valPos /= UnderlyingType(0); } catch (std::domain_error& e) { hadZero2 = true; }
      try { valOver /= valMin; } catch (std::overflow_error& e) { hadOver1 = true; }
      try { valOver /= UnderlyingType(-1); } catch (std::overflow_error& e) { hadOver2 = true; }
      REQUIRE(hadZero1);
      REQUIRE(hadZero2);
      REQUIRE(hadOver1);
      REQUIRE(hadOver2);
      // operate with int
      SafeInt val(UnderlyingType(-42));
      val /= UnderlyingType(2);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val /= UnderlyingType(2);
      val.commit();
      REQUIRE(val == UnderlyingType(-21));
      // operate with SafeInt
      SafeInt div(UnderlyingType(3));
      val /= div;
      val.revert();
      REQUIRE(val == UnderlyingType(-21));
      val /= div;
      val.commit();
      REQUIRE(val == UnderlyingType(-7));
      // For coverage
      SafeInt valOne(UnderlyingType(1));
      val /= valOne;
      REQUIRE(val == UnderlyingType(-7));
      val /= UnderlyingType(1);
      REQUIRE(val == UnderlyingType(-7));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator%=") {
      SafeInt val(UnderlyingType(-42));
      SafeInt valZero(UnderlyingType(0));
      bool hadZero1 = false;
      bool hadZero2 = false;
      // catch mod by zero
      try { val %= valZero; } catch (std::domain_error& e) { hadZero1 = true; }
      try { val %= UnderlyingType(0); } catch (std::domain_error& e) { hadZero2 = true; }
      REQUIRE(hadZero1);
      REQUIRE(hadZero2);
      // operate with int
      val %= UnderlyingType(9);
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      val %= UnderlyingType(9);
      val.commit();
      REQUIRE(val == UnderlyingType(-6));
      // operate with SafeInt
      SafeInt mod(UnderlyingType(4));
      val %= mod;
      val.revert();
      REQUIRE(val == UnderlyingType(-6));
      val %= mod;
      val.commit();
      REQUIRE(val == UnderlyingType(-2));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator&=, |=, ^=, <<= and >>= (int)") {
      SafeInt val1(UnderlyingType(0b10101010));
      SafeInt val2(UnderlyingType(0b10101010));
      SafeInt val3(UnderlyingType(0b10101010));
      SafeInt val4(UnderlyingType(0b10101010));
      SafeInt val5(UnderlyingType(0b10101010));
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
      // bitwise left shift
      val4 <<= 2;
      val4.revert();
      REQUIRE(val4 == UnderlyingType(0b10101010));
      val4 <<= 2;
      val4.commit();
      REQUIRE(val4 == UnderlyingType(0b1010101000));
      // bitwise right shift
      val5 >>= 2;
      val5.revert();
      REQUIRE(val5 == UnderlyingType(0b10101010));
      val5 >>= 2;
      val5.commit();
      REQUIRE(val5 == UnderlyingType((Size == 8) ? 0b11101010 : 0b00101010)); // https://stackoverflow.com/a/22734721
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator&=, |=, ^=, <<= and >>= (SafeInt)") {
      SafeInt val1(UnderlyingType(0b10101010));
      SafeInt val2(UnderlyingType(0b10101010));
      SafeInt val3(UnderlyingType(0b10101010));
      SafeInt val4(UnderlyingType(0b10101010));
      SafeInt val5(UnderlyingType(0b10101010));
      SafeInt valOp1(UnderlyingType(0b11110000));
      SafeInt valOp2(UnderlyingType(2));
      // bitwise AND
      val1 &= valOp1;
      val1.revert();
      REQUIRE(val1 == UnderlyingType(0b10101010));
      val1 &= valOp1;
      val1.commit();
      REQUIRE(val1 == UnderlyingType(0b10100000));
      // bitwise OR
      val2 |= valOp1;
      val2.revert();
      REQUIRE(val2 == UnderlyingType(0b10101010));
      val2 |= valOp1;
      val2.commit();
      REQUIRE(val2 == UnderlyingType(0b11111010));
      // bitwise XOR
      val3 ^= valOp1;
      val3.revert();
      REQUIRE(val3 == UnderlyingType(0b10101010));
      val3 ^= valOp1;
      val3.commit();
      REQUIRE(val3 == UnderlyingType(0b01011010));
    }

    SECTION(std::string("SafeInt_t<") + std::to_string(Size) + "> operator++ and -- (pre and post)") {
      SafeInt val(UnderlyingType(-42));
      SafeInt valOver1(std::numeric_limits<UnderlyingType>::max());
      SafeInt valOver2(std::numeric_limits<UnderlyingType>::max());
      SafeInt valUnder1(std::numeric_limits<UnderlyingType>::min());
      SafeInt valUnder2(std::numeric_limits<UnderlyingType>::min());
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
      REQUIRE(++val == UnderlyingType(-41));
      val.revert();
      REQUIRE(val == UnderlyingType(-42));
      REQUIRE(++val == UnderlyingType(-41));
      val.commit();
      REQUIRE(val == UnderlyingType(-41));
      // increment postfix
      REQUIRE(val++ == UnderlyingType(-41));
      val.revert();
      REQUIRE(val == UnderlyingType(-41));
      REQUIRE(val++ == UnderlyingType(-41));
      val.commit();
      REQUIRE(val == UnderlyingType(-40));
      // decrement prefix
      REQUIRE(--val == UnderlyingType(-41));
      val.revert();
      REQUIRE(val == UnderlyingType(-40));
      REQUIRE(--val == UnderlyingType(-41));
      val.commit();
      REQUIRE(val == UnderlyingType(-41));
      // decrement postfix
      REQUIRE(val-- == UnderlyingType(-41));
      val.revert();
      REQUIRE(val == UnderlyingType(-41));
      REQUIRE(val-- == UnderlyingType(-41));
      val.commit();
      REQUIRE(val == UnderlyingType(-42));
    }
  }
};

TEST_CASE("SafeInt tests", "[unit][safevars][safeint]") {
  SafeIntTester<8>()();
  SafeIntTester<16>()();
  SafeIntTester<32>()();
  SafeIntTester<64>()();

  SafeIntTester<24>()();
  SafeIntTester<40>()();
  SafeIntTester<48>()();
  SafeIntTester<56>()();
  SafeIntTester<72>()();
  SafeIntTester<80>()();
  SafeIntTester<88>()();
  SafeIntTester<96>()();
  SafeIntTester<104>()();
  SafeIntTester<112>()();
  SafeIntTester<120>()();
  SafeIntTester<128>()();
  SafeIntTester<136>()();
  SafeIntTester<144>()();
  SafeIntTester<152>()();
  SafeIntTester<160>()();
  SafeIntTester<168>()();
  SafeIntTester<176>()();
  SafeIntTester<184>()();
  SafeIntTester<192>()();
  SafeIntTester<200>()();
  SafeIntTester<208>()();
  SafeIntTester<216>()();
  SafeIntTester<224>()();
  SafeIntTester<232>()();
  SafeIntTester<240>()();
  SafeIntTester<248>()();
  SafeIntTester<256>()();
}

namespace {

using boost::multiprecision::cpp_int;

enum class OracleKind { Zero, Exact, Overflow, Underflow };

// Independent unbounded oracle: the product is computed with cpp_int and
// classified against the exact numeric_limits range of T.
template <typename T>
OracleKind oracleMultiply(const T& lhs, const T& rhs, T& result) {
  const cpp_int product = cpp_int(lhs) * cpp_int(rhs);
  const cpp_int minimum = cpp_int(std::numeric_limits<T>::min());
  const cpp_int maximum = cpp_int(std::numeric_limits<T>::max());
  if (product > maximum) return OracleKind::Overflow;
  if (product < minimum) return OracleKind::Underflow;
  result = static_cast<T>(product);
  return product == 0 ? OracleKind::Zero : OracleKind::Exact;
}

template <int Size>
void checkSafeIntMultiplicationOracle() {
  using T = typename UnderlyingType<Size>::type;
  const T maximum = std::numeric_limits<T>::max();
  const T minimum = std::numeric_limits<T>::min();
  // Adjacent boundary probes are computed in T without overflowing, so an
  // off-by-one in the division guards is observable at every width. max*max
  // and min*min are covered by the maximum/minimum entries themselves.
  const T values[] = {
    T(0), T(1), T(-1), T(2), T(-2), T(3), T(-4),
    maximum, minimum,
    T(maximum / 2), T(minimum / 2), T(maximum / 2 + 1), T(minimum / 2 - 1),
    T(maximum / 3), T(minimum / 3), T(maximum / 3 + 1), T(minimum / 3 - 1)
  };
  for (const T& lhs : values) {
    for (const T& rhs : values) {
      T expected = T(0);
      const OracleKind kind = oracleMultiply<T>(lhs, rhs, expected);
      SafeInt_t<Size> safeLhs(lhs);
      SafeInt_t<Size> safeRhs(rhs);
      if (kind == OracleKind::Overflow) {
        REQUIRE_THROWS_AS(safeLhs * safeRhs, std::overflow_error);
        REQUIRE_THROWS_AS(safeLhs * rhs, std::overflow_error);
      } else if (kind == OracleKind::Underflow) {
        REQUIRE_THROWS_AS(safeLhs * safeRhs, std::underflow_error);
        REQUIRE_THROWS_AS(safeLhs * rhs, std::underflow_error);
      } else {
        REQUIRE((safeLhs * safeRhs) == expected);
        REQUIRE((safeLhs * rhs) == expected);
        if (kind == OracleKind::Zero) {
          REQUIRE((safeLhs * safeRhs).get() == T(0));
          REQUIRE((safeLhs * rhs).get() == T(0));
        }
      }

      // The compound overloads share the same sign-aware guards but must also
      // leave lhs untouched when validation fails.
      SafeInt_t<Size> compoundSafe(lhs);
      compoundSafe.commit();
      SafeInt_t<Size> compoundInt(lhs);
      compoundInt.commit();
      if (kind == OracleKind::Overflow) {
        REQUIRE_THROWS_AS(compoundSafe *= safeRhs, std::overflow_error);
        REQUIRE_THROWS_AS(compoundInt *= rhs, std::overflow_error);
        REQUIRE(compoundSafe == lhs);
        REQUIRE(compoundInt == lhs);
      } else if (kind == OracleKind::Underflow) {
        REQUIRE_THROWS_AS(compoundSafe *= safeRhs, std::underflow_error);
        REQUIRE_THROWS_AS(compoundInt *= rhs, std::underflow_error);
        REQUIRE(compoundSafe == lhs);
        REQUIRE(compoundInt == lhs);
      } else {
        compoundSafe *= safeRhs;
        compoundInt *= rhs;
        REQUIRE(compoundSafe == expected);
        REQUIRE(compoundInt == expected);
        if (kind == OracleKind::Zero) {
          REQUIRE(compoundSafe.get() == T(0));
          REQUIRE(compoundInt.get() == T(0));
        }
      }
    }
  }
}

} // namespace

TEST_CASE("SafeInt multiplication oracle across all widths", "[unit][safevars][safeint]") {
  checkSafeIntMultiplicationOracle<8>();
  checkSafeIntMultiplicationOracle<16>();
  checkSafeIntMultiplicationOracle<24>();
  checkSafeIntMultiplicationOracle<32>();
  checkSafeIntMultiplicationOracle<40>();
  checkSafeIntMultiplicationOracle<48>();
  checkSafeIntMultiplicationOracle<56>();
  checkSafeIntMultiplicationOracle<64>();
  checkSafeIntMultiplicationOracle<72>();
  checkSafeIntMultiplicationOracle<80>();
  checkSafeIntMultiplicationOracle<88>();
  checkSafeIntMultiplicationOracle<96>();
  checkSafeIntMultiplicationOracle<104>();
  checkSafeIntMultiplicationOracle<112>();
  checkSafeIntMultiplicationOracle<120>();
  checkSafeIntMultiplicationOracle<128>();
  checkSafeIntMultiplicationOracle<136>();
  checkSafeIntMultiplicationOracle<144>();
  checkSafeIntMultiplicationOracle<152>();
  checkSafeIntMultiplicationOracle<160>();
  checkSafeIntMultiplicationOracle<168>();
  checkSafeIntMultiplicationOracle<176>();
  checkSafeIntMultiplicationOracle<184>();
  checkSafeIntMultiplicationOracle<192>();
  checkSafeIntMultiplicationOracle<200>();
  checkSafeIntMultiplicationOracle<208>();
  checkSafeIntMultiplicationOracle<216>();
  checkSafeIntMultiplicationOracle<224>();
  checkSafeIntMultiplicationOracle<232>();
  checkSafeIntMultiplicationOracle<240>();
  checkSafeIntMultiplicationOracle<248>();
  checkSafeIntMultiplicationOracle<256>();
}

TEST_CASE("SafeInt8 exhaustive multiplication oracle", "[unit][safevars][safeint]") {
  using T = int8_t;
  for (int a = -128; a <= 127; ++a) {
    for (int b = -128; b <= 127; ++b) {
      const T lhs = static_cast<T>(a);
      const T rhs = static_cast<T>(b);
      T expected = T(0);
      const OracleKind kind = oracleMultiply<T>(lhs, rhs, expected);
      SafeInt8_t safeLhs(lhs);
      SafeInt8_t safeRhs(rhs);
      SafeInt8_t compoundSafe(lhs);
      compoundSafe.commit();
      SafeInt8_t compoundInt(lhs);
      compoundInt.commit();
      if (kind == OracleKind::Overflow) {
        REQUIRE_THROWS_AS(safeLhs * safeRhs, std::overflow_error);
        REQUIRE_THROWS_AS(safeLhs * rhs, std::overflow_error);
        REQUIRE_THROWS_AS(compoundSafe *= safeRhs, std::overflow_error);
        REQUIRE_THROWS_AS(compoundInt *= rhs, std::overflow_error);
      } else if (kind == OracleKind::Underflow) {
        REQUIRE_THROWS_AS(safeLhs * safeRhs, std::underflow_error);
        REQUIRE_THROWS_AS(safeLhs * rhs, std::underflow_error);
        REQUIRE_THROWS_AS(compoundSafe *= safeRhs, std::underflow_error);
        REQUIRE_THROWS_AS(compoundInt *= rhs, std::underflow_error);
      } else {
        REQUIRE((safeLhs * safeRhs) == expected);
        REQUIRE((safeLhs * rhs) == expected);
        compoundSafe *= safeRhs;
        compoundInt *= rhs;
        REQUIRE(compoundSafe == expected);
        REQUIRE(compoundInt == expected);
        if (kind == OracleKind::Zero) {
          REQUIRE((safeLhs * safeRhs).get() == T(0));
          REQUIRE((safeLhs * rhs).get() == T(0));
        }
      }
      if (kind == OracleKind::Overflow || kind == OracleKind::Underflow) {
        REQUIRE(compoundSafe == lhs);
        REQUIRE(compoundInt == lhs);
      }
    }
  }
}

TEST_CASE("SafeInt multiplication lifecycle and compound semantics", "[unit][safevars][safeint]") {
  using T = int32_t;
  const T minimum = std::numeric_limits<T>::min();
  const T maximum = std::numeric_limits<T>::max();

  // Ordinary inputs keep their exact mathematical result.
  SafeInt32_t value(T(-7));
  value.commit();
  REQUIRE((value * T(3)) == T(-21));
  REQUIRE((value * SafeInt32_t(T(3))) == T(-21));

  // Compound multiplication commits the validated result.
  value *= T(3);
  REQUIRE(value == T(-21));
  value.revert();
  REQUIRE(value == T(-7));

  // Validation happens before enrollment: a failing operation leaves the value
  // untouched and revert restores the last committed value.
  SafeInt32_t failing(maximum);
  failing.commit();
  REQUIRE_THROWS_AS(failing *= T(2), std::overflow_error);
  failing.revert();
  REQUIRE(failing == maximum);

  SafeInt32_t failingUnder(minimum);
  failingUnder.commit();
  REQUIRE_THROWS_AS(failingUnder *= T(2), std::underflow_error);
  failingUnder.revert();
  REQUIRE(failingUnder == minimum);

  // min * -1 is an overflow, never undefined native arithmetic.
  SafeInt32_t minNeg(minimum);
  minNeg.commit();
  REQUIRE_THROWS_AS(minNeg * T(-1), std::overflow_error);
  REQUIRE_THROWS_AS(minNeg *= T(-1), std::overflow_error);
  minNeg.revert();
  REQUIRE(minNeg == minimum);

  // max * -1 is representable (-max).
  SafeInt32_t maxNeg(maximum);
  REQUIRE((maxNeg * T(-1)) == T(-maximum));

  // Self-alias and return-reference semantics.
  SafeInt32_t self(T(2));
  self.commit();
  self *= self;
  REQUIRE(self == T(4));

  SafeInt32_t referenced(T(5));
  referenced.commit();
  SafeInt32_t& returned = (referenced *= T(2));
  REQUIRE(&returned == &referenced);
  REQUIRE(referenced == T(10));

  // Zero compound multiplication yields literal zero and is revertible.
  SafeInt32_t zeroed(T(123));
  zeroed.commit();
  zeroed *= T(0);
  REQUIRE(zeroed == T(0));
  zeroed.revert();
  REQUIRE(zeroed == T(123));
}

TEST_CASE("SafeInt min and -max times -1 are sign-aware", "[unit][safevars][safeint]") {
  // Native asymmetric ranges: min * -1 overflows, max * -1 is exactly -max.
  {
    using T = int32_t;
    const T minimum = std::numeric_limits<T>::min();
    const T maximum = std::numeric_limits<T>::max();
    SafeInt32_t minValue(minimum);
    minValue.commit();
    REQUIRE_THROWS_AS(minValue * T(-1), std::overflow_error);
    REQUIRE_THROWS_AS(minValue *= T(-1), std::overflow_error);
    REQUIRE(minValue == minimum);
    SafeInt32_t maxValue(maximum);
    maxValue.commit();
    REQUIRE((maxValue * T(-1)) == T(-maximum));
    maxValue *= T(-1);
    REQUIRE(maxValue == T(-maximum));
  }
  {
    using T = int64_t;
    const T minimum = std::numeric_limits<T>::min();
    const T maximum = std::numeric_limits<T>::max();
    SafeInt64_t minValue(minimum);
    minValue.commit();
    REQUIRE_THROWS_AS(minValue * T(-1), std::overflow_error);
    REQUIRE_THROWS_AS(minValue *= T(-1), std::overflow_error);
    REQUIRE(minValue == minimum);
    SafeInt64_t maxValue(maximum);
    maxValue.commit();
    REQUIRE((maxValue * T(-1)) == T(-maximum));
    maxValue *= T(-1);
    REQUIRE(maxValue == T(-maximum));
  }
  // Symmetric Boost widths have min == -max, so min * -1 is exactly max.
  {
    using T = int24_t;
    const T minimum = std::numeric_limits<T>::min();
    const T maximum = std::numeric_limits<T>::max();
    REQUIRE(minimum == -maximum);
    SafeInt_t<24> minValue(minimum);
    minValue.commit();
    REQUIRE((minValue * T(-1)) == maximum);
    minValue *= T(-1);
    REQUIRE(minValue == maximum);
  }
}

TEST_CASE("SafeInt multiplication results are owner-detached", "[unit][safevars][safeint]") {
  DynamicContract owner(
    "SafeIntMultiplicationOwner", Address(Utils::randBytes(20)),
    Address(Utils::randBytes(20)), uint64_t(1)
  );
  SafeInt32_t owned(&owner, int32_t(6));
  SafeInt32_t result = owned * SafeInt32_t(int32_t(7));
  REQUIRE(result == int32_t(42));
  // Detached results can be mutated locally, but cannot request host registration.
  REQUIRE_THROWS_AS(result.enableRegister(), std::logic_error);
  result.commit();
  result.revert();
  REQUIRE(result == int32_t(42));

  SafeInt32_t intResult = owned * int32_t(7);
  REQUIRE(intResult == int32_t(42));
  REQUIRE_THROWS_AS(intResult.enableRegister(), std::logic_error);
}

namespace {

// Independent arbitrary-precision remainder oracle: C++ integer division
// truncates toward zero, so the exact remainder is lhs - trunc(lhs / rhs) * rhs.
// Every intermediate is computed in cpp_int, never in the type under test, so
// the oracle cannot share a native signed-division trap.
template <typename T>
T oracleRemainder(const T& lhs, const T& rhs) {
  const cpp_int dividend(lhs);
  const cpp_int divisor(rhs);
  const cpp_int quotient = dividend / divisor;
  const cpp_int remainder = dividend - quotient * divisor;
  return static_cast<T>(remainder);
}

// Covers both operand overloads and both compound overloads for one width.
template <int Size>
void checkSafeIntModuloOracle() {
  using T = typename UnderlyingType<Size>::type;
  const T minimum = std::numeric_limits<T>::min();
  const T maximum = std::numeric_limits<T>::max();
  const T values[] = {
    T(0), T(1), T(-1), T(2), T(-2), T(3), T(-3), T(7), T(-7), T(9), T(-9),
    T(42), T(-42), maximum, minimum,
    T(maximum - 1), T(minimum + 1), T(maximum / 2), T(minimum / 2)
  };
  for (const T& lhs : values) {
    for (const T& rhs : values) {
      if (rhs == T(0)) continue;
      const T expected = oracleRemainder<T>(lhs, rhs);
      SafeInt_t<Size> safeLhs(lhs);
      SafeInt_t<Size> safeRhs(rhs);
      REQUIRE((safeLhs % rhs) == expected);
      REQUIRE((safeLhs % safeRhs) == expected);
      SafeInt_t<Size> compoundInt(lhs);
      compoundInt.commit();
      SafeInt_t<Size> compoundSafe(lhs);
      compoundSafe.commit();
      compoundInt %= rhs;
      compoundSafe %= safeRhs;
      REQUIRE(compoundInt == expected);
      REQUIRE(compoundSafe == expected);
    }
  }
}

// Native asymmetric widths keep their existing division overflow guard; the
// modulo checks must not change division semantics.
template <int Size>
void checkNativeDivisionMinNegOne() {
  using T = typename UnderlyingType<Size>::type;
  const T minimum = std::numeric_limits<T>::min();
  SafeInt_t<Size> value(minimum);
  value.commit();
  REQUIRE_THROWS_AS(value / T(-1), std::overflow_error);
  REQUIRE_THROWS_AS(value / SafeInt_t<Size>(T(-1)), std::overflow_error);
  REQUIRE_THROWS_AS(value /= T(-1), std::overflow_error);
  REQUIRE_THROWS_AS(value /= SafeInt_t<Size>(T(-1)), std::overflow_error);
  REQUIRE(value == minimum);
}

} // namespace

TEST_CASE("SafeInt native min modulo negative one is defined", "[safeint-modulo-min-neg1]") {
  // Exact public signatures: no ABI or return-type change.
  static_assert(std::is_same_v<decltype(std::declval<const SafeInt32_t&>() % std::declval<int32_t>()), SafeInt32_t>);
  static_assert(std::is_same_v<decltype(std::declval<const SafeInt32_t&>() % std::declval<const SafeInt32_t&>()), SafeInt32_t>);
  static_assert(std::is_same_v<decltype(std::declval<SafeInt32_t&>() %= std::declval<int32_t>()), SafeInt32_t&>);
  static_assert(std::is_same_v<decltype(std::declval<SafeInt32_t&>() %= std::declval<const SafeInt32_t&>()), SafeInt32_t&>);

  // Native 8/16-bit remainders are computed after integer promotion and are
  // covered for completeness; the 32/64-bit widths are where min % -1 is
  // undefined. Representative signed-magnitude Boost widths are included
  // without assuming they share the native trap.
  checkSafeIntModuloOracle<8>();
  checkSafeIntModuloOracle<16>();
  checkSafeIntModuloOracle<24>();
  checkSafeIntModuloOracle<32>();
  checkSafeIntModuloOracle<40>();
  checkSafeIntModuloOracle<64>();
  checkSafeIntModuloOracle<128>();
  checkSafeIntModuloOracle<256>();

  // min % -1 is the mathematical zero at every width and never evaluates the
  // overflowing native quotient.
  {
    using T = int32_t;
    const T minimum = std::numeric_limits<T>::min();
    SafeInt32_t value(minimum);
    value.commit();
    REQUIRE((value % T(-1)) == T(0));
    REQUIRE((value % SafeInt32_t(T(-1))) == T(0));
    REQUIRE((value % T(-1)).get() == T(0));
    value %= T(-1);
    REQUIRE(value == T(0));
    value.revert();
    REQUIRE(value == minimum);
  }
  {
    using T = int64_t;
    const T minimum = std::numeric_limits<T>::min();
    SafeInt64_t value(minimum);
    value.commit();
    REQUIRE((value % T(-1)) == T(0));
    REQUIRE((value % SafeInt64_t(T(-1))) == T(0));
    value %= T(-1);
    REQUIRE(value == T(0));
    value.revert();
    REQUIRE(value == minimum);
  }
  {
    using T = int256_t;
    const T minimum = std::numeric_limits<T>::min();
    SafeInt256_t value(minimum);
    value.commit();
    REQUIRE((value % T(-1)) == T(0));
    REQUIRE((value % SafeInt256_t(T(-1))) == T(0));
    value %= T(-1);
    REQUIRE(value == T(0));
    value.revert();
    REQUIRE(value == minimum);
  }

  // Truncation toward zero keeps the sign of the dividend.
  REQUIRE((SafeInt32_t(int32_t(-42)) % int32_t(9)) == int32_t(-6));
  REQUIRE((SafeInt32_t(int32_t(42)) % int32_t(-9)) == int32_t(6));
  REQUIRE((SafeInt32_t(int32_t(-42)) % int32_t(-9)) == int32_t(-6));

  // Zero divisor is rejected before any mutation, for both operand forms.
  {
    SafeInt32_t value(int32_t(-42));
    value.commit();
    REQUIRE_THROWS_AS(value % int32_t(0), std::domain_error);
    REQUIRE_THROWS_AS(value % SafeInt32_t(int32_t(0)), std::domain_error);
    REQUIRE_THROWS_AS(value %= int32_t(0), std::domain_error);
    REQUIRE_THROWS_AS(value %= SafeInt32_t(int32_t(0)), std::domain_error);
    REQUIRE(value == int32_t(-42));
    value.revert();
    REQUIRE(value == int32_t(-42));
  }

  // Validation precedes enrollment: an owned variable rejects a zero divisor
  // with domain_error (not the contract mutability check that markAsUsed
  // performs) and keeps its original value.
  {
    DynamicContract owner(
      "SafeIntModuloOwner", Address(Utils::randBytes(20)),
      Address(Utils::randBytes(20)), uint64_t(1)
    );
    SafeInt32_t owned(&owner, int32_t(-42));
    REQUIRE_THROWS_AS(owned %= int32_t(0), std::domain_error);
    REQUIRE(owned == int32_t(-42));
  }

  // Self-alias is safe and revertible; a detached result stays detached.
  {
    SafeInt32_t self(int32_t(-9));
    self.commit();
    self %= self;
    REQUIRE(self == int32_t(0));
    self.revert();
    REQUIRE(self == int32_t(-9));
    SafeInt32_t detached = self % int32_t(2);
    REQUIRE_THROWS_AS(detached.enableRegister(), std::logic_error);
  }

  // Division keeps its separate native overflow guard.
  checkNativeDivisionMinNegOne<8>();
  checkNativeDivisionMinNegOne<16>();
  checkNativeDivisionMinNegOne<32>();
  checkNativeDivisionMinNegOne<64>();
}

