/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef SAFEINT_T_H
#define SAFEINT_T_H

#include <boost/multiprecision/cpp_int.hpp>
#include "safebase.h"

/**
 * Template for the type of an int with the given size.
 * @tparam Size The size of the int.
 */
template <int Size> struct IntType {
  /// The type of the int.
  using type = boost::multiprecision::number<boost::multiprecision::cpp_int_backend<
    Size, Size, boost::multiprecision::signed_magnitude, boost::multiprecision::cpp_int_check_type::checked, void
  >>;
};

/// Template specialization for int8_t.
template <> struct IntType<8> {
  using type = int8_t; ///< int8_t type.
};

/// Template specialization for int16_t.
template <> struct IntType<16> {
  using type = int16_t;  ///< int16_t type.
};

/// Template specialization for int32_t.
template <> struct IntType<32> {
  using type = int32_t; ///< int32_t type.
};

/// Template specialization for int64_t.
template <> struct IntType<64> {
  using type = int64_t; ///< int64_t type.
};

/**
 * Safe wrapper for an int_t variable.
 * @tparam Size The size of the int.
 */
template <int Size> class SafeInt_t : public SafeBase {
  private:
    using int_t = typename IntType<Size>::type; ///< The type of the int.
    int_t value_; ///< Current ("original") value.
    int_t copy_; ///< Previous ("temporary") value.

    /**
     * Checked multiplication helper.
     * Returns the exact product, or throws when the mathematical product does
     * not fit in int_t. Zero is always a valid product and returns literal zero.
     * The guards are sign-aware and never evaluate min / -1 (or any other
     * undefined native intermediate).
     * @param lhs The left-hand operand.
     * @param rhs The right-hand operand.
     * @throw std::overflow_error if the product is above the maximum.
     * @throw std::underflow_error if the product is below the minimum.
     * @return The exact product.
     */
    inline static int_t checkedMultiply(const int_t& lhs, const int_t& rhs) {
      if (lhs == 0 || rhs == 0) return int_t(0);
      if (rhs > 0) {
        if (lhs > std::numeric_limits<int_t>::max() / rhs) {
          throw std::overflow_error("Overflow in multiplication operation.");
        }
        if (lhs < std::numeric_limits<int_t>::min() / rhs) {
          throw std::underflow_error("Underflow in multiplication operation.");
        }
      } else if (rhs == -1) {
        // Negating is the only possible overflow for a -1 factor, and it only
        // happens when the negated value is below the minimum. Comparing
        // against -max (instead of testing lhs == min) is correct for both
        // range shapes: asymmetric native types have -max == min + 1, while
        // Boost's signed-magnitude types have -max == min, where min * -1 is
        // representable. This also never evaluates native min / -1.
        if (lhs < -std::numeric_limits<int_t>::max()) {
          throw std::overflow_error("Overflow in multiplication operation.");
        }
      } else {
        // rhs < -1: dividing by a negative value flips both inequalities.
        if (lhs < std::numeric_limits<int_t>::max() / rhs) {
          throw std::overflow_error("Overflow in multiplication operation.");
        }
        if (lhs > std::numeric_limits<int_t>::min() / rhs) {
          throw std::underflow_error("Underflow in multiplication operation.");
        }
      }
      return lhs * rhs;
    }

    /**
     * Checked modulus helper.
     * Returns the exact truncation-toward-zero remainder. The divisor-zero
     * rejection stays at each call site so its existing messages and the
     * before-mutation ordering are preserved. The only native trap left is
     * min % -1, whose mathematical remainder is exactly zero; answering it
     * here avoids evaluating the undefined native quotient and gives the same
     * defined result for native and signed-magnitude Boost widths.
     * @param lhs The dividend.
     * @param rhs The divisor.
     * @throw std::domain_error if the divisor is zero.
     * @return The exact remainder.
     */
    inline static int_t checkedModulo(const int_t& lhs, const int_t& rhs) {
      if (rhs == 0) throw std::domain_error("Modulus by zero");
      if (rhs == -1) return int_t(0);
      return lhs % rhs;
    }

  public:
    static_assert(Size >= 8 && Size <= 256 && Size % 8 == 0, "Size must be between 8 and 256 and a multiple of 8.");

    /**
     * Constructor.
     * @param value The initial value of the variable. Defaults to 0.
     */
    explicit SafeInt_t(const int_t& value = 0) : SafeBase(nullptr), value_(value), copy_(value) {}

    /**
     * Constructor with owner.
     * @param owner The DynamicContract that owns this variable.
     * @param value The initial value of the variable. Defaults to 0.
     */
    explicit SafeInt_t(DynamicContract* owner, const int_t& value = 0) : SafeBase(owner), value_(value), copy_(value) {}

    /// Copy constructor. Only copies the CURRENT value.
    SafeInt_t(const SafeInt_t<Size>& other) : SafeBase(nullptr), value_(other.value_), copy_(other.value_) {}

    // Detached arithmetic results historically accept this call while staying
    // local. Preserve that public behavior; owned fields use strict admission.
    void enableRegister() {
      if (getOwner() == nullptr) enableLegacyOwnerlessRegistration();
      else SafeBase::enableRegister();
    }

    /// Getter for the value.
    inline const int_t& get() const { return this->value_; }

    ///@{
    /**
     * Addition operator.
     * @param other The integer to add.
     * @throw std::overflow_error if an overflow happens.
     * @throw std::underflow_error if an underflow happens.
     * @return A new SafeInt_t with the result of the addition.
     */
    inline SafeInt_t<Size> operator+(const int_t& other) const {
      if ((other > 0) && (this->value_ > std::numeric_limits<int_t>::max() - other)) {
        throw std::overflow_error("Overflow in addition operation.");
      }
      if ((other < 0) && (this->value_ < std::numeric_limits<int_t>::min() - other)) {
        throw std::underflow_error("Underflow in addition operation.");
      }
      return SafeInt_t<Size>(this->value_ + other);
    }
    inline SafeInt_t<Size> operator+(const SafeInt_t<Size>& other) const {
      if ((other.get() > 0) && (this->value_ > std::numeric_limits<int_t>::max() - other.get())) {
        throw std::overflow_error("Overflow in addition operation.");
      }
      if ((other.get() < 0) && (this->value_ < std::numeric_limits<int_t>::min() - other.get())) {
        throw std::underflow_error("Underflow in addition operation.");
      }
      return SafeInt_t<Size>(this->value_ + other.get());
    }
    ///@}

    ///@{
    /**
     * Subtraction operator.
     * @param other The integer to subtract.
     * @throw std::overflow_error if an overflow happens.
     * @throw std::underflow_error if an underflow happens.
     * @return A new SafeInt_t with the result of the subtraction.
     */
    inline SafeInt_t<Size> operator-(const int_t& other) const {
      if ((other < 0) && (this->value_ > std::numeric_limits<int_t>::max() + other)) {
        throw std::overflow_error("Overflow in subtraction operation.");
      }
      if ((other > 0) && (this->value_ < std::numeric_limits<int_t>::min() + other)) {
        throw std::underflow_error("Underflow in subtraction operation.");
      }
      return SafeInt_t<Size>(this->value_ - other);
    }
    inline SafeInt_t<Size> operator-(const SafeInt_t<Size>& other) const {
      if ((other.get() < 0) && (this->value_ > std::numeric_limits<int_t>::max() + other.get())) {
        throw std::overflow_error("Overflow in subtraction operation.");
      }
      if ((other.get() > 0) && (this->value_ < std::numeric_limits<int_t>::min() + other.get())) {
        throw std::underflow_error("Underflow in subtraction operation.");
      }
      return SafeInt_t<Size>(this->value_ - other.get());
    }
    ///@}

    ///@{
    /**
     * Multiplication operator.
     * @param other The integer to multiply.
     * @throw std::overflow_error if an overflow happens.
     * @throw std::underflow_error if an underflow happens.
     * @return A new SafeInt_t with the result of the multiplication.
     */
    inline SafeInt_t<Size> operator*(const int_t& other) const {
      return SafeInt_t<Size>(checkedMultiply(this->value_, other));
    }
    inline SafeInt_t<Size> operator*(const SafeInt_t<Size>& other) const {
      return SafeInt_t<Size>(checkedMultiply(this->value_, other.get()));
    }
    ///@}

    ///@{
    /**
     * Division operator.
     * @param other The integer to divide.
     * @throw std::domain_error if the other value is zero.
     * @throw std::overflow_error if division results in overflow.
     * @return A new SafeInt_t with the result of the division.
     */
    inline SafeInt_t<Size> operator/(const int_t& other) const {
      if (other == 0) throw std::domain_error("Division by zero");
      // Edge case - dividing the smallest negative number by -1 causes overflow
      if (this->value_ == std::numeric_limits<int_t>::min() && other == -1) {
        throw std::overflow_error("Overflow in division operation.");
      }
      return SafeInt_t<Size>(this->value_ / other);
    }
    inline SafeInt_t<Size> operator/(const SafeInt_t<Size>& other) const {
      if (other.get() == 0) throw std::domain_error("Division by zero");
      // Edge case - dividing the smallest negative number by -1 causes overflow
      if (this->value_ == std::numeric_limits<int_t>::min() && other.get() == -1) {
        throw std::overflow_error("Overflow in division operation.");
      }
      return SafeInt_t<Size>(this->value_ / other.get());
    }
    ///@}

    ///@{
    /**
     * Modulus operator.
     * @param other The integer to take the modulus of.
     * @throw std::domain_error if the other value is zero.
     * @return A new SafeInt_t with the result of the modulus.
     */
    inline SafeInt_t<Size> operator%(const int_t& other) const {
      if (other == 0) throw std::domain_error("Modulus by zero");
      return SafeInt_t<Size>(checkedModulo(this->value_, other));
    }
    inline SafeInt_t<Size> operator%(const SafeInt_t<Size>& other) const {
      if (other.get() == 0) throw std::domain_error("Modulus by zero");
      return SafeInt_t<Size>(checkedModulo(this->value_, other.get()));
    }
    ///@}

    ///@{
    /**
     * Bitwise AND operator.
     * @param other The integer to apply AND.
     * @return A new SafeInt_t with the result of the AND.
     */
    inline SafeInt_t<Size> operator&(const int_t& other) const {
      return SafeInt_t<Size>(this->value_ & other);
    }
    inline SafeInt_t<Size> operator&(const SafeInt_t<Size>& other) const {
      return SafeInt_t<Size>(this->value_ & other.get());
    }
    ///@}

    ///@{
    /**
     * Bitwise OR operator.
     * @param other The integer to apply OR.
     * @return A new SafeInt_t with the result of the OR.
     */
    inline SafeInt_t<Size> operator|(const int_t& other) const {
      return SafeInt_t<Size>(this->value_ | other);
    }
    inline SafeInt_t<Size> operator|(const SafeInt_t<Size>& other) const {
      return SafeInt_t<Size>(this->value_ | other.get());
    }
    ///@}

    ///@{
    /**
     * Bitwise XOR operator.
     * @param other The integer to apply XOR.
     * @return A new SafeInt_t with the result of the XOR.
     */
    inline SafeInt_t<Size> operator^(const int_t& other) const {
      return SafeInt_t<Size>(this->value_ ^ other);
    }
    inline SafeInt_t<Size> operator^(const SafeInt_t<Size>& other) const {
      return SafeInt_t<Size>(this->value_ ^ other.get());
    }
    ///@}

    // NOTE: Boost types (anything that's not 8, 16, 32 or 64) do not support
    // bit shifting with their own types (e.g. `i >> int256_t(2)`).
    // Because of that, uint8_t is forcibly used instead for all types, given
    // anything bigger than `i >> 31` yields a compiler warning (= "undefined behaviour").

    /**
     * Left shift operator.
     * @param other The integer indicating the number of positions to shift.
     * @return A new SafeInt_t with the result of the shift.
     */
    inline SafeInt_t<Size> operator<<(const uint8_t& other) const {
      return SafeInt_t<Size>(this->value_ << other);
    }

    /**
     * Right shift operator.
     * @param other The integer indicating the number of positions to shift.
     * @return A new SafeInt_t with the result of the shift.
     */
    inline SafeInt_t<Size> operator>>(const uint8_t& other) const {
      return SafeInt_t<Size>(this->value_ >> other);
    }

    /**
     * Boolean operator
     * @return `true` if the value is non-zero, `false` otherwise.
     */
    inline explicit operator bool() const { return bool(this->value_); }

    ///@{
    /**
     * Equality operator.
     * @param other The integer to compare.
     * @return `true` if the values are equal, `false` otherwise.
     */
    inline bool operator==(const int_t& other) const { return (this->value_ == other); }
    inline bool operator==(const SafeInt_t<Size>& other) const { return (this->value_ == other.get()); }
    ///@}

    ///@{
    /**
     * Inequality operator.
     * @param other The integer to compare.
     * @return `true` if the values are not equal, `false` otherwise.
     */
    inline bool operator!=(const int_t& other) const { return (this->value_ != other); }
    inline bool operator!=(const SafeInt_t<Size>& other) const { return (this->value_ != other.get()); }
    ///@}

    ///@{
    /**
     * Less than operator.
     * @param other The integer to compare.
     * @return `true` if the value is less than the other value, `false` otherwise.
     */
    inline bool operator<(const int_t& other) const { return (this->value_ < other); }
    inline bool operator<(const SafeInt_t<Size>& other) const { return (this->value_ < other.get()); }
    ///@}

    ///@{
    /**
     * Less than or equal to operator.
     * @param other The integer to compare.
     * @return `true` if the value is less than or equal to the other value, `false` otherwise.
     */
    inline bool operator<=(const int_t& other) const { return (this->value_ <= other); }
    inline bool operator<=(const SafeInt_t<Size>& other) const { return (this->value_ <= other.get()); }
    ///@}

    ///@{
    /**
     * Greater than operator.
     * @param other The integer to compare.
     * @return `true` if the value is greater than the other value, `false` otherwise.
     */
    inline bool operator>(const int_t& other) const { return (this->value_ > other); }
    inline bool operator>(const SafeInt_t<Size>& other) const { return (this->value_ > other.get()); }
    ///@}

    ///@{
    /**
     * Greater than or equal to operator.
     * @param other The integer to compare.
     * @return `true` if the value is greater than or equal to the other value, `false` otherwise.
     */
    inline bool operator>=(const int_t& other) const { return (this->value_ >= other); }
    inline bool operator>=(const SafeInt_t<Size>& other) const { return (this->value_ >= other.get()); }
    ///@}

    ///@{
    /**
     * Assignment operator.
     * @param other The integer to assign.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator=(const int_t& other) {
      markAsUsed(); this->value_ = other; return *this;
    }
    inline SafeInt_t<Size>& operator=(const SafeInt_t<Size>& other) {
      markAsUsed(); this->value_ = other.get(); return *this;
    }
    ///@}

    ///@{
    /**
     * Addition assignment operator.
     * @param other The integer to add.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator+=(const int_t& other) {
      if ((other > 0) && (this->value_ > std::numeric_limits<int_t>::max() - other)) {
        throw std::overflow_error("Overflow in addition assignment operation.");
      }
      if ((other < 0) && (this->value_ < std::numeric_limits<int_t>::min() - other)) {
        throw std::underflow_error("Underflow in addition assignment operation.");
      }
      markAsUsed(); this->value_ += other; return *this;
    }
    inline SafeInt_t<Size>& operator+=(const SafeInt_t<Size>& other) {
      if ((other.get() > 0) && (this->value_ > std::numeric_limits<int_t>::max() - other.get())) {
        throw std::overflow_error("Overflow in addition assignment operation.");
      }
      if ((other.get() < 0) && (this->value_ < std::numeric_limits<int_t>::min() - other.get())) {
        throw std::underflow_error("Underflow in addition assignment operation.");
      }
      markAsUsed(); this->value_ += other.get(); return *this;
    }
    ///@}

    ///@{
    /**
     * Subtraction assignment operator.
     * @param other The integer to subtract.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator-=(const int_t& other) {
      if ((other < 0) && (this->value_ > std::numeric_limits<int_t>::max() + other)) {
        throw std::overflow_error("Overflow in subtraction assignment operation.");
      }
      if ((other > 0) && (this->value_ < std::numeric_limits<int_t>::min() + other)) {
        throw std::underflow_error("Underflow in subtraction assignment operation.");
      }
      markAsUsed(); this->value_ -= other; return *this;
    }
    inline SafeInt_t<Size>& operator-=(const SafeInt_t<Size>& other) {
      if ((other.get() < 0) && (this->value_ > std::numeric_limits<int_t>::max() + other.get())) {
        throw std::overflow_error("Overflow in subtraction assignment operation.");
      }
      if ((other.get() > 0) && (this->value_ < std::numeric_limits<int_t>::min() + other.get())) {
        throw std::underflow_error("Underflow in subtraction assignment operation.");
      }
      markAsUsed(); this->value_ -= other.get(); return *this;
    }
    ///@}

    ///@{
    /**
     * Multiplication assignment operator.
     * @param other The integer to multiply.
     * @return A reference to this SafeInt_t.
     * @throw std::overflow_error if an overflow happens.
     * @throw std::underflow_error if an underflow happens.
     */
    inline SafeInt_t<Size>& operator*=(const int_t& other) {
      const int_t result = checkedMultiply(this->value_, other);
      markAsUsed(); this->value_ = result; return *this;
    }
    inline SafeInt_t<Size>& operator*=(const SafeInt_t<Size>& other) {
      const int_t result = checkedMultiply(this->value_, other.get());
      markAsUsed(); this->value_ = result; return *this;
    }
    ///@}

    ///@{
    /**
     * Division assignment operator.
     * @param other The integer to divide.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator/=(const int_t& other) {
      if (other == 0) throw std::domain_error("Division assignment by zero.");
      // Handling the edge case where dividing the smallest negative number by -1 causes overflow
      if (this->value_ == std::numeric_limits<int_t>::min() && other == -1) {
        throw std::overflow_error("Overflow in division assignment operation.");
      }
      markAsUsed(); this->value_ /= other; return *this;
    }
    inline SafeInt_t<Size>& operator/=(const SafeInt_t<Size>& other) {
      if (other.get() == 0) throw std::domain_error("Division assignment by zero.");
      // Handling the edge case where dividing the smallest negative number by -1 causes overflow
      if (this->value_ == std::numeric_limits<int_t>::min() && other.get() == -1) {
        throw std::overflow_error("Overflow in division assignment operation.");
      }
      markAsUsed(); this->value_ /= other.get(); return *this;
    }
    ///@}

    ///@{
    /**
     * Modulus assignment operator.
     * @param other The SafeInt_t to take the modulus by.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator%=(const int_t& other) {
      if (other == 0) throw std::domain_error("Modulus assignment by zero.");
      const int_t result = checkedModulo(this->value_, other);
      markAsUsed(); this->value_ = result; return *this;
    }
    inline SafeInt_t<Size>& operator%=(const SafeInt_t<Size>& other) {
      if (other.get() == 0) throw std::domain_error("Modulus assignment by zero.");
      const int_t result = checkedModulo(this->value_, other.get());
      markAsUsed(); this->value_ = result; return *this;
    }
    ///@}

    ///@{
    /**
     * Bitwise AND assignment operator.
     * @param other The integer to apply AND.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator&=(const int_t& other) {
      markAsUsed(); this->value_ &= other; return *this;
    }
    inline SafeInt_t<Size>& operator&=(const SafeInt_t<Size>& other) {
      markAsUsed(); this->value_ &= other.get(); return *this;
    }
    ///@}

    ///@{
    /**
     * Bitwise OR assignment operator.
     * @param other The integer to apply OR.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator|=(const int_t& other) {
      markAsUsed(); this->value_ |= other; return *this;
    }
    inline SafeInt_t<Size>& operator|=(const SafeInt_t<Size>& other) {
      markAsUsed(); this->value_ |= other.get(); return *this;
    }
    ///@}

    ///@{
    /**
     * Bitwise XOR assignment operator.
     * @param other The integer to apply XOR.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator^=(const int_t& other) {
      markAsUsed(); this->value_ ^= other; return *this;
    }
    inline SafeInt_t<Size>& operator^=(const SafeInt_t<Size>& other) {
      markAsUsed(); this->value_ ^= other.get(); return *this;
    }
    ///@}

    /**
     * Left shift assignment operator.
     * @param other The integer indicating the number of positions to shift.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator<<=(const uint8_t& other) {
      markAsUsed(); this->value_ <<= other; return *this;
    }

    /**
     * Right shift assignment operator.
     * @param other The integer indicating the number of positions to shift.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator>>=(const uint8_t& other) {
      markAsUsed(); this->value_ >>= other; return *this;
    }

    /**
     * Prefix increment operator.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator++() {
      if (this->value_ == std::numeric_limits<int_t>::max()) {
        throw std::overflow_error("Overflow in prefix increment operation.");
      }
      markAsUsed(); ++(this->value_); return *this;
    }

    /**
     * Postfix increment operator.
     * @return A new SafeInt_t with the value of this SafeInt_t before the increment.
     */
    inline SafeInt_t<Size> operator++(int) {
      if (this->value_ == std::numeric_limits<int_t>::max()) {
        throw std::overflow_error("Overflow in postfix increment operation.");
      }
      markAsUsed(); SafeInt_t<Size> temp(this->value_); ++(this->value_); return temp;
    }

    /**
     * Prefix decrement operator.
     * @return A reference to this SafeInt_t.
     */
    inline SafeInt_t<Size>& operator--() {
      if (this->value_ == std::numeric_limits<int_t>::min()) {
        throw std::underflow_error("Underflow in prefix decrement operation.");
      }
      markAsUsed(); --(this->value_); return *this;
    }

    /**
     * Postfix decrement operator.
     * @return A new SafeInt_t with the value of this SafeInt_t before the decrement.
     */
    inline SafeInt_t<Size> operator--(int) {
      if (this->value_ == std::numeric_limits<int_t>::min()) {
        throw std::underflow_error("Underflow in postfix decrement operation.");
      }
      markAsUsed(); SafeInt_t<Size> temp(this->value_); --(this->value_); return temp;
    }

    /// Commit the value.
  private:
    void applyCommit() noexcept override { this->copy_ = this->value_; this->registered_ = false; }

  public:
    /// Revert the value.
    inline void revert() override {
      this->requireMutableAccess();
      this->value_ = this->copy_;
      this->registered_ = false;
    }
};

// Aliases for SafeInt
using SafeInt8_t = SafeInt_t<8>;
using SafeInt16_t = SafeInt_t<16>;
using SafeInt24_t = SafeInt_t<24>;
using SafeInt32_t = SafeInt_t<32>;
using SafeInt40_t = SafeInt_t<40>;
using SafeInt48_t = SafeInt_t<48>;
using SafeInt56_t = SafeInt_t<56>;
using SafeInt64_t = SafeInt_t<64>;
using SafeInt72_t = SafeInt_t<72>;
using SafeInt80_t = SafeInt_t<80>;
using SafeInt88_t = SafeInt_t<88>;
using SafeInt96_t = SafeInt_t<96>;
using SafeInt104_t = SafeInt_t<104>;
using SafeInt112_t = SafeInt_t<112>;
using SafeInt120_t = SafeInt_t<120>;
using SafeInt128_t = SafeInt_t<128>;
using SafeInt136_t = SafeInt_t<136>;
using SafeInt144_t = SafeInt_t<144>;
using SafeInt152_t = SafeInt_t<152>;
using SafeInt160_t = SafeInt_t<160>;
using SafeInt168_t = SafeInt_t<168>;
using SafeInt176_t = SafeInt_t<176>;
using SafeInt184_t = SafeInt_t<184>;
using SafeInt192_t = SafeInt_t<192>;
using SafeInt200_t = SafeInt_t<200>;
using SafeInt208_t = SafeInt_t<208>;
using SafeInt216_t = SafeInt_t<216>;
using SafeInt224_t = SafeInt_t<224>;
using SafeInt232_t = SafeInt_t<232>;
using SafeInt240_t = SafeInt_t<240>;
using SafeInt248_t = SafeInt_t<248>;
using SafeInt256_t = SafeInt_t<256>;

#endif // SAFEINT_T_H
