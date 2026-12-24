/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef ABI_H
#define ABI_H

/**
 * Feature marker: the explicit Solidity fixed-size ABI array T[N]
 * representation (ABI::FixedArray) is available in this header. Test oracles
 * use it to distinguish a baseline that predates the explicit representation.
 */
#define BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY 1

#include "activation.h"
#include "../utils/intconv.h"
#include "../utils/uintconv.h"
#include "../utils/strconv.h"
#include "../utils/utils.h" // FunctionTypes, libs/json.hpp -> string
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

/// Namespace for Solidity ABI-related operations.
namespace ABI {
  /**
   * Struct that contains the data for a contract method.
   * Inputs and outputs are encoded with ABI::FunctorEncoder::listArgumentTypesV.
   * For inputs, if the arg name is missing it will be replaced with an empty string.
   * Tuples are encoded as (type1,type2,...,typeN), runtime splitting is required.
   */
  struct MethodDescription {
    std::string name; ///< Name of the method.
    std::vector<std::pair<std::string,std::string>> inputs; ///< List of pairs of method input types and names.
    std::vector<std::string> outputs; ///< Vector of method output types (no names).
    FunctionTypes stateMutability; ///< State mutability of the method.
    std::string type; ///< Type of the method.
  };

  /**
   * Struct that contains the data for a contract event.
   * Args are encoded with ABI::FunctorEncoder::listArgumentTypesV.
   * Follows the same rules as MethodDescription, but has an extra bool for indexed args.
   */
  struct EventDescription {
    std::string name; ///< Name of the event.
    std::vector<std::tuple<std::string, std::string, bool>> args; ///< List of tuples of event arg types, names and indexed flag.
    bool anonymous; ///< Whether the event is anonymous or not.
  };

  /// Common struct for functions used by both encoder and decoder.
  template<typename T> struct isTupleOfDynamicTypes;

  /// Forward declaration for std::tuple<Ts...>.
  template<typename... Ts> struct isTupleOfDynamicTypes<std::tuple<Ts...>>;

  /// Forward declaration for std::vector<T>.
  template<typename T> struct isTupleOfDynamicTypes<std::vector<T>>;

  /// Forward delcaration for std::array<T>
  template<typename T, size_t N> struct isTupleOfDynamicTypes<std::array<T, N>>;

  /// Type trait to check if T is a std::vector (defaults to false for types without args).
  template <typename T> struct isVector : std::false_type {};

  /// Type trait to check if T is a std::vector (defaults to true for types with args).
  template <typename... Args> struct isVector<std::vector<Args...>> : std::true_type {};

  /// Helper variable template for is_vector.
  template <typename T> inline constexpr bool isVectorV = isVector<T>::value;

  /// Type trait to check if T is a std::array (defaults to false for types without args).
  template <typename T> struct isArray : std::false_type {};

  /// Type trait to check if T is a std::array (defaults to true for types with args).
  template <typename... Args, size_t N> struct isArray<std::array<Args..., N>> : std::true_type {};

  /// Helper variable template for is_array.
  template <typename T> inline constexpr bool isArrayV = isArray<T>::value;

  // Decoder-only recognition. The historical isArrayV result participates in
  // encoder classification and must remain unchanged for the existing wire.
  template <typename T> struct isDecodedArray : std::false_type {};
  template <typename T, size_t N> struct isDecodedArray<std::array<T, N>> : std::true_type {};

  /**
   * Explicitly tagged Solidity fixed-size ABI array T[N].
   *
   * This is deliberately separate from the historical std::array<T, N>
   * mapping, which keeps its dynamic T[] wire (length word and selector).
   * A FixedArray has no array-length word: static elements are inline and
   * dynamic elements are addressed by N offsets relative to the array body.
   * @tparam T The element type.
   * @tparam N The compile-time extent.
   */
  template <typename T, size_t N>
  struct FixedArray {
    std::array<T, N> values{}; ///< The fixed number of elements.

    /// Default constructor, used by decoding and empty extents.
    FixedArray() = default;

    /**
     * Construct from exactly N element values.
     * @tparam Us The supplied element types.
     */
    template <typename... Us>
    requires (sizeof...(Us) == N && sizeof...(Us) > 0 &&
              (std::is_constructible_v<T, Us&&> && ...))
    explicit FixedArray(Us&&... us) : values{static_cast<T>(std::forward<Us>(us))...} {}

    /// Value equality, element by element.
    bool operator==(const FixedArray&) const = default;
  };

  /// Type trait to check if T is an explicit ABI::FixedArray (defaults to false).
  template <typename T> struct isFixedArray : std::false_type {};

  /// Type trait to check if T is an explicit ABI::FixedArray (true with arguments).
  template <typename T, size_t N> struct isFixedArray<FixedArray<T, N>> : std::true_type {};

  /// Helper variable template for isFixedArray.
  template <typename T> inline constexpr bool isFixedArrayV = isFixedArray<T>::value;

  /// fixedArrayElementType trait to get the element type of an ABI::FixedArray.
  template <typename T> struct fixedArrayElementType {};

  /// Getter for the element type of an ABI::FixedArray.
  template <typename T, size_t N> struct fixedArrayElementType<FixedArray<T, N>> {
    using type = T; ///< The element type.
  };

  /// Helper alias template for fixedArrayElementType.
  template <typename T> using fixedArrayElementTypeT = typename fixedArrayElementType<T>::type;

  /// fixedArrayExtent trait to get the compile-time extent of an ABI::FixedArray.
  template <typename T> struct fixedArrayExtent;

  /// Getter for the extent of an ABI::FixedArray.
  template <typename T, size_t N> struct fixedArrayExtent<FixedArray<T, N>> {
    static constexpr size_t value = N; ///< The compile-time extent.
  };

  /// vectorElementType trait to get the element type of a vector.
  template <typename T> struct vectorElementType {};

  /// Getter for the element type of a vector.
  template <typename... Args> struct vectorElementType<std::vector<Args...>> {
    using type = typename std::vector<Args...>::value_type; ///< The element type of the vector.
  };

  /// Helper alias template for vector_element_type.
  template <typename T> using vectorElementTypeT = typename vectorElementType<T>::type;

  /// arrayElementType trait to get the element type of a arrayu.
  template <typename T> struct arrayElementType {};

  /// Getter for the element type of a array.
  template <typename... Args, size_t N> struct arrayElementType<std::array<Args..., N>> {
    using type = typename std::array<Args..., N>::value_type; ///< The element type of the aray.
  };

  /// Helper alias template for array_element_type.
  template <typename T> using arrayElementTypeT = typename arrayElementType<T>::type;

  /// Helper to check if a type is a std::tuple (defaults to false for types without args).
  template <typename T> struct isTuple : std::false_type {};

  /// Helper to check if a type is a std::tuple (defaults to true for types with args).
  template<typename... Ts> struct isTuple<std::tuple<Ts...>> : std::true_type {};

  /// Helper to check if a type is a EventParam (defaults to false for types without args).
  template <typename T> struct isEventParam : std::false_type {};

  /// Helper to check if a type is a EventParam (defaults to true for types with args).
  template<typename... Ts> struct isEventParam<EventParam<Ts...>> : std::true_type {};

  namespace FixedArrayDetail {
    // Distinct from vector<uint8_t> (the public Bytes alias), so uint8[]
    // elements keep word encoding rather than becoming packed byte strings.
    template <typename T, size_t N> struct DynamicArray : FixedArray<T, N> {};
    template <typename T> struct isDynamicArray : std::false_type {};
    template <typename T, size_t N>
    struct isDynamicArray<DynamicArray<T, N>> : std::true_type {};

    // Within the additive FixedArray path, legacy std::array's advertised T[]
    // type needs canonical dynamic-array heads even though its historical
    // top-level encoder stays inline. Normalize only this new element tree;
    // the ordinary std::array traits and wire paths remain untouched.
    template <typename T> struct CanonicalElement {
      using Type = T;
      static const T& normalize(const T& value) { return value; }
      static T restore(T&& value) { return std::move(value); }
    };

    template <typename T, size_t N> struct CanonicalElement<std::array<T, N>> {
      using Element = CanonicalElement<std::remove_cvref_t<T>>;
      using Type = DynamicArray<typename Element::Type, N>;
      static Type normalize(const std::array<T, N>& value) {
        Type result;
        for (size_t i = 0; i < N; ++i) result.values[i] = Element::normalize(value[i]);
        return result;
      }
      static std::array<T, N> restore(Type&& value) {
        std::array<T, N> result{};
        for (size_t i = 0; i < N; ++i) result[i] = Element::restore(std::move(value.values[i]));
        return result;
      }
    };

    template <typename T> struct CanonicalElement<std::vector<T>> {
      using Element = CanonicalElement<std::remove_cvref_t<T>>;
      using Type = std::vector<typename Element::Type>;
      static Type normalize(const std::vector<T>& value) {
        Type result;
        result.reserve(value.size());
        for (const auto& item : value) result.emplace_back(Element::normalize(item));
        return result;
      }
      static std::vector<T> restore(Type&& value) {
        std::vector<T> result;
        result.reserve(value.size());
        for (auto&& item : value) result.emplace_back(Element::restore(std::move(item)));
        return result;
      }
    };

    template <typename... Ts> struct CanonicalElement<std::tuple<Ts...>> {
      using Type = std::tuple<typename CanonicalElement<std::remove_cvref_t<Ts>>::Type...>;
      static Type normalize(const std::tuple<Ts...>& value) {
        return std::apply([](const auto&... items) {
          return Type(CanonicalElement<std::remove_cvref_t<Ts>>::normalize(items)...);
        }, value);
      }
      static std::tuple<Ts...> restore(Type&& value) {
        return std::apply([](auto&&... items) {
          return std::tuple<Ts...>(CanonicalElement<std::remove_cvref_t<Ts>>::restore(std::move(items))...);
        }, std::move(value));
      }
    };

    template <typename T, size_t N> struct CanonicalElement<FixedArray<T, N>> {
      using Element = CanonicalElement<std::remove_cvref_t<T>>;
      using Type = FixedArray<typename Element::Type, N>;
      static Type normalize(const FixedArray<T, N>& value) {
        Type result;
        for (size_t i = 0; i < N; ++i) result.values[i] = Element::normalize(value.values[i]);
        return result;
      }
      static FixedArray<T, N> restore(Type&& value) {
        FixedArray<T, N> result;
        for (size_t i = 0; i < N; ++i) result.values[i] = Element::restore(std::move(value.values[i]));
        return result;
      }
    };

    template <typename T>
    using CanonicalType = typename CanonicalElement<std::remove_cvref_t<T>>::Type;
  }

  /**
   * Check if a type is dynamic.
   * @tparam T Any supported ABI type.
   * @return `true` if type is dymanic, `false` otherwise.
   */
  template<typename T> constexpr bool isDynamic() {
    if constexpr (
      std::is_same_v<T, Bytes> || std::is_same_v<T, View<Bytes>> ||
      std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view> || false
    ) return true;
    if constexpr (isVectorV<T> || FixedArrayDetail::isDynamicArray<T>::value) return true;
    // ABI T[N] is dynamic whenever T is dynamic, including N == 0.
    // Legacy arrays nested inside the new wrapper use their canonical T[]
    // classification, without changing legacy arrays outside that wrapper.
    if constexpr (isFixedArrayV<T>)
      return isDynamic<FixedArrayDetail::CanonicalType<fixedArrayElementTypeT<T>>>();
    if constexpr(isArrayV<T>) return true;
    if constexpr (isTupleOfDynamicTypes<T>::value) return true;
    return false;
  }

  /**
   * Check if a type is a tuple of dynamic types.
   * Default declaration for non tuple types.
   * @tparam T Any type.
   */
  template<typename T> struct isTupleOfDynamicTypes {
    static constexpr bool value = false; ///< Default value is false.
  };

  /**
   * Check if a type is a tuple of dynamic types.
   * Default declaration for std::tuple<Ts...>.
   * @tparam Ts Any list of types.
   */
  template<typename... Ts> struct isTupleOfDynamicTypes<std::tuple<Ts...>> {
    static constexpr bool value = (... || isDynamic<Ts>()); ///< For every type in Ts, check if it is dynamic. If it is, return true.
  };

  /**
   * Check if a std::vector contain a tuple of dynamic types.
   * @tparam T Any type.
   */
  template<typename T> struct isTupleOfDynamicTypes<std::vector<T>> {
    static constexpr bool value = isTupleOfDynamicTypes<T>::value; ///< For every type in T, check if it is dynamic. If it is, return true.
  };

  /**
   * Check if a std::array contain a tuple of dynamic types.
   * @tparam T Any type.
   */
  template<typename T, size_t N> struct isTupleOfDynamicTypes<std::array<T, N>> {
    static constexpr bool value = isTupleOfDynamicTypes<T>::value; ///< For every type in T, check if it is dynamic. If it is, return true.
  };

  /**
   * Calculate the total next offset of a given tuple type.
   * @tparam T The tuple type to calculate from.
   * @return The total next offset.
   */
  template<typename T> constexpr uint64_t calculateOffsetForType() {
    if constexpr (isEventParam<T>::value) {
      if constexpr (T::isIndexed) return 0; /// Indexed types are skipped from encoding.
      return calculateOffsetForType<typename T::type>();
    }
    if constexpr (isDynamic<T>()) return 32;
    if constexpr (isFixedArrayV<T>) {
      // A static fixed array occupies its complete inline body in the head.
      // Dynamic fixed arrays were handled by the isDynamic branch above.
      constexpr uint64_t elementWidth = calculateOffsetForType<FixedArrayDetail::CanonicalType<fixedArrayElementTypeT<T>>>();
      constexpr uint64_t extent = static_cast<uint64_t>(fixedArrayExtent<T>::value);
      if (elementWidth != 0 && extent > std::numeric_limits<uint64_t>::max() / elementWidth)
        throw std::length_error("ABI fixed array head size overflow");
      return extent * elementWidth;
    }
    if constexpr (isTuple<T>::value) {
      // A static tuple occupies its complete inline body in the head. Recurse
      // so a nested static tuple contributes every member word instead of its
      // immediate arity; a dynamic member contributes exactly one head word.
      return []<typename... Ts>(const std::tuple<Ts...>*) constexpr {
        return (calculateOffsetForType<Ts>() + ... + uint64_t{0});
      }(static_cast<const T*>(nullptr));
    }
    return 32;
  }

  /**
   * Calculate the total ABI offset start for dynamic types for a list of types.
   * @tparam Ts The types to calculate the offset for.
   * @return The total offset.
   */
  template <typename... Ts> constexpr uint64_t calculateTotalOffset() {
    return (calculateOffsetForType<Ts>() + ...);
  }

  /**
   * Whether a head member is a historical std::array that is classified
   * static (isArrayV never matches, so std::array<T, N> is static unless T is
   * a dynamic tuple), directly or inside a static tuple. The historical
   * encoder writes such an array's count word and complete body inline, so
   * calculateOffsetForType (one word) undercounts the actual head. Only
   * layouts for which this is true size their head from the actual inline
   * encodings; every other layout keeps the constexpr width and its bytes.
   * @tparam T Any supported ABI type or a reference to one.
   */
  template <typename T> constexpr bool hasInlineLegacyArray() {
    using U = std::remove_cvref_t<T>;
    if constexpr (isDynamic<U>()) {
      return false;
    } else if constexpr (isTuple<U>::value) {
      return []<typename... Ts>(const std::tuple<Ts...>*) constexpr {
        return (false || ... || hasInlineLegacyArray<Ts>());
      }(static_cast<const U*>(nullptr));
    } else {
      // isDecodedArray recognizes every std::array<T, N>. Arrays inside an
      // explicit FixedArray are canonical dynamic elements, so they never
      // reach this branch through a static FixedArray.
      return isDecodedArray<U>::value;
    }
  }

  /**
   * Inline event-data head width contributed by one native event parameter.
   * The indexing flag is taken from the wrapper's actual bool non-type
   * parameter instead of being inferred from a type-only parameter pack, so an
   * indexed parameter contributes zero data bytes and a nonindexed parameter
   * contributes its ordinary ABI head width.
   * @tparam T The EventParam wrapper type.
   */
  template <typename T> struct EventParamHeadWidth;

  template <typename T, bool Index>
  struct EventParamHeadWidth<EventParam<T, Index>> {
    static constexpr uint64_t value = Index ? uint64_t{0} : calculateOffsetForType<T>();
  };

  /**
   * Complete inline event-data head width for a tuple of event parameters.
   * Indexed parameters are omitted from the emitted head, so their type, count,
   * placement, value and dynamic payload length add no bytes. The fold has an
   * explicit identity so a zero-parameter event is valid.
   * @tparam Tuple The std::tuple<EventParam<...>...> type.
   */
  template <typename Tuple> struct EventDataHeadWidth;

  template <typename... Params>
  struct EventDataHeadWidth<std::tuple<Params...>> {
    static constexpr uint64_t value =
      (EventParamHeadWidth<Params>::value + ... + uint64_t{0});
  };

  /**
   * Append a Bytes piece to another Bytes piece.
   * @param dest The Bytes piece to append to.
   * @param src The Bytes piece to be appended.
   */
  template <typename T> void append(Bytes &dest, const T &src) {
    dest.insert(dest.end(), std::cbegin(src), std::cend(src));
  }

  /**
   * Always false constexpr function.
   * @tparam T Any type.
   * @return false
   */
  template<typename T>
  constexpr bool always_false() { return false; }

  /// Namespace for Functor encoding functions.
  namespace FunctorEncoder {
    /// @cond
    // General template for type to string conversion
    template<typename T, typename Enable = void>
    struct TypeName {
      static std::string get() {
        static_assert(std::is_same_v<T, void>, "TypeName specialization for this type is not defined");
        return "";
      }
    };

    // Specialization for all types
    template<> struct TypeName<uint8_t> { static std::string get() { return "uint8"; }};
    template<> struct TypeName<uint16_t> { static std::string get() { return "uint16"; }};
    template<> struct TypeName<uint24_t> { static std::string get() { return "uint24"; }};
    template<> struct TypeName<uint32_t> { static std::string get() { return "uint32"; }};
    template<> struct TypeName<uint40_t> { static std::string get() { return "uint40"; }};
    template<> struct TypeName<uint48_t> { static std::string get() { return "uint48"; }};
    template<> struct TypeName<uint56_t> { static std::string get() { return "uint56"; }};
    template<> struct TypeName<uint64_t> { static std::string get() { return "uint64"; }};
    template<> struct TypeName<uint72_t> { static std::string get() { return "uint72"; }};
    template<> struct TypeName<uint80_t> { static std::string get() { return "uint80"; }};
    template<> struct TypeName<uint88_t> { static std::string get() { return "uint88"; }};
    template<> struct TypeName<uint96_t> { static std::string get() { return "uint96"; }};
    template<> struct TypeName<uint104_t> { static std::string get() { return "uint104"; }};
    template<> struct TypeName<uint112_t> { static std::string get() { return "uint112"; }};
    template<> struct TypeName<uint120_t> { static std::string get() { return "uint120"; }};
    template<> struct TypeName<uint128_t> { static std::string get() { return "uint128"; }};
    template<> struct TypeName<uint136_t> { static std::string get() { return "uint136"; }};
    template<> struct TypeName<uint144_t> { static std::string get() { return "uint144"; }};
    template<> struct TypeName<uint152_t> { static std::string get() { return "uint152"; }};
    template<> struct TypeName<uint160_t> { static std::string get() { return "uint160"; }};
    template<> struct TypeName<uint168_t> { static std::string get() { return "uint168"; }};
    template<> struct TypeName<uint176_t> { static std::string get() { return "uint176"; }};
    template<> struct TypeName<uint184_t> { static std::string get() { return "uint184"; }};
    template<> struct TypeName<uint192_t> { static std::string get() { return "uint192"; }};
    template<> struct TypeName<uint200_t> { static std::string get() { return "uint200"; }};
    template<> struct TypeName<uint208_t> { static std::string get() { return "uint208"; }};
    template<> struct TypeName<uint216_t> { static std::string get() { return "uint216"; }};
    template<> struct TypeName<uint224_t> { static std::string get() { return "uint224"; }};
    template<> struct TypeName<uint232_t> { static std::string get() { return "uint232"; }};
    template<> struct TypeName<uint240_t> { static std::string get() { return "uint240"; }};
    template<> struct TypeName<uint248_t> { static std::string get() { return "uint248"; }};
    template<> struct TypeName<uint256_t> { static std::string get() { return "uint256"; }};

    template<> struct TypeName<int8_t> { static std::string get() { return "int8"; }};
    template<> struct TypeName<int16_t> { static std::string get() { return "int16"; }};
    template<> struct TypeName<int24_t> { static std::string get() { return "int24"; }};
    template<> struct TypeName<int32_t> { static std::string get() { return "int32"; }};
    template<> struct TypeName<int40_t> { static std::string get() { return "int40"; }};
    template<> struct TypeName<int48_t> { static std::string get() { return "int48"; }};
    template<> struct TypeName<int56_t> { static std::string get() { return "int56"; }};
    template<> struct TypeName<int64_t> { static std::string get() { return "int64"; }};
    template<> struct TypeName<int72_t> { static std::string get() { return "int72"; }};
    template<> struct TypeName<int80_t> { static std::string get() { return "int80"; }};
    template<> struct TypeName<int88_t> { static std::string get() { return "int88"; }};
    template<> struct TypeName<int96_t> { static std::string get() { return "int96"; }};
    template<> struct TypeName<int104_t> { static std::string get() { return "int104"; }};
    template<> struct TypeName<int112_t> { static std::string get() { return "int112"; }};
    template<> struct TypeName<int120_t> { static std::string get() { return "int120"; }};
    template<> struct TypeName<int128_t> { static std::string get() { return "int128"; }};
    template<> struct TypeName<int136_t> { static std::string get() { return "int136"; }};
    template<> struct TypeName<int144_t> { static std::string get() { return "int144"; }};
    template<> struct TypeName<int152_t> { static std::string get() { return "int152"; }};
    template<> struct TypeName<int160_t> { static std::string get() { return "int160"; }};
    template<> struct TypeName<int168_t> { static std::string get() { return "int168"; }};
    template<> struct TypeName<int176_t> { static std::string get() { return "int176"; }};
    template<> struct TypeName<int184_t> { static std::string get() { return "int184"; }};
    template<> struct TypeName<int192_t> { static std::string get() { return "int192"; }};
    template<> struct TypeName<int200_t> { static std::string get() { return "int200"; }};
    template<> struct TypeName<int208_t> { static std::string get() { return "int208"; }};
    template<> struct TypeName<int216_t> { static std::string get() { return "int216"; }};
    template<> struct TypeName<int224_t> { static std::string get() { return "int224"; }};
    template<> struct TypeName<int232_t> { static std::string get() { return "int232"; }};
    template<> struct TypeName<int240_t> { static std::string get() { return "int240"; }};
    template<> struct TypeName<int248_t> { static std::string get() { return "int248"; }};
    template<> struct TypeName<int256_t> { static std::string get() { return "int256"; }};

    template<> struct TypeName<Address> { static std::string get() { return "address"; }};
    template<> struct TypeName<bool> { static std::string get() { return "bool"; }};
    template<> struct TypeName<Bytes> { static std::string get() { return "bytes"; }};
    template<> struct TypeName<std::string> { static std::string get() { return "string"; }};
    template<> struct TypeName<Hash> { static std::string get() { return "bytes32"; }};

    template<size_t N> struct TypeName<FixedBytes<N>> { static std::string get() { return "bytes" + std::to_string(N); } };

    /// Enum types are encoded as uint8_t
    template<typename T>
    requires std::is_enum_v<T> struct TypeName<T> {
      static std::string get() {
        return TypeName<uint8_t>::get();
      }
    };
    /// @endcond

    /// Helper for tuple types
    template <typename Tuple, typename IndexSequence> struct TupleTypeNameHelper;

    /**
     * Helper that expands the tuple and calls TypeName for each element.
     * @tparam Tuple The tuple type
     * @tparam Is The index sequence
     */
    template <typename Tuple, std::size_t... Is>
    struct TupleTypeNameHelper<Tuple, std::index_sequence<Is...>> {
      /// Get the type name.
      static std::string get() {
        std::string result;
        ((result += TypeName<std::decay_t<std::tuple_element_t<Is, Tuple>>>::get() + ","), ...);
        if (!result.empty()) result.pop_back(); // Remove the last comma ","
        return result;
      }
    };

    /**
     * TypeName specialization for std::tuple.
     * @tparam Args The tuple types.
     */
    template<typename... Args> struct TypeName<std::tuple<Args...>> {
      /// Get the type name.
      static std::string get() {
        return "(" + TupleTypeNameHelper<std::tuple<Args...>, std::index_sequence_for<Args...>>::get() + ")";
      }
    };

    /**
     * TypeName specialization for std::vector.
     * @tparam T The vector type.
     */
    template<typename T> struct TypeName<std::vector<T>> {
      /// Get the type name.
      static std::string get() { return TypeName<T>::get() + "[]"; }
    };

    /**
     * TypeName specialization for std::array.
     * @tparam T The vector type.
     */
    template<typename T, size_t N> struct TypeName<std::array<T, N>> {
      /// Get the type name.
      static std::string get() { return TypeName<T>::get() + "[]"; }
    };

    /**
     * TypeName specialization for the explicit ABI::FixedArray.
     * Emits the Solidity fixed-array spelling T[N], distinct from T[].
     * @tparam T The element type.
     * @tparam N The compile-time extent.
     */
    template<typename T, size_t N> struct TypeName<FixedArray<T, N>> {
      /// Get the type name.
      static std::string get() { return TypeName<T>::get() + "[" + std::to_string(N) + "]"; }
    };

    /**
     * List the argument types in a string, comma separated. Uses () for tuples and [] for arrays.
     * Example: listArgumentTypes<int, std::string, std::tuple<int, int>, std::vector<std::string>>() will result in "int,string,(int,int),string[]".
     * @tparam Args The argument types.
     * @return The string with the argument types.
     */
    template <typename... Args> static std::string listArgumentTypes() {
      std::string result;
      ((result += TypeName<std::decay_t<Args>>::get() + ","), ...);
      if (!result.empty()) result.pop_back(); // Remove the last comma ","
      return result;
    }

    /**
     * List the argument types in a vector of strings. Uses () for tuples and [] for arrays.
     * Example: listArgumentTypesV<int, std::string, std::tuple<int, int>, std::vector<std::string>>() will result in "{"int","string","(int,int)","string[]"}".
     * @tparam Args The argument types.
     * @return The vector with the argument types.
     */
    template<typename... Args>
    static std::vector<std::string> listArgumentTypesV() {
      std::vector<std::string> result;
      ((result.emplace_back(TypeName<std::decay_t<Args>>::get())), ...);
      return result;
    }

    /// Forward declaration.
    template <typename... Args> struct listEventTypesV;

    /**
     * Same as listArgumentTypesV(), but specializes for event functions,
     * since we need to add the indexed flag to the type.
     * Needs to take EventParam<Args, isIndexed>...
     */
    template <typename... Args, bool... Flags>
    struct listEventTypesV<EventParam<Args, Flags>...> {
      /// Get the underlying event param data.
      static std::vector<std::pair<std::string, bool>> get() {
        std::vector<std::pair<std::string, bool>> result;
        ((result.emplace_back(TypeName<std::decay_t<Args>>::get(), Flags)), ...);
        return result;
      }
    };

    /**
     * Helper function for listArgumentTypesVFromTuple.
     * @tparam Tuple The tuple type
     * @tparam I The index sequence
     * @return The vector with the argument types
     */
    template<typename Tuple, std::size_t... I>
    static std::vector<std::string> unpackTupleAndListTypesV(std::index_sequence<I...>) {
      return listArgumentTypesV<std::tuple_element_t<I, Tuple>...>();
    }

    /**
     * Same as listArgumentTypesV, but takes a tuple as template parameter.
     * @tparam Tuple The tuple type
     * @return The vector with the argument types
     */
    template<typename Tuple> static std::vector<std::string> listArgumentTypesVFromTuple() {
      return unpackTupleAndListTypesV<Tuple>(std::make_index_sequence<std::tuple_size_v<Tuple>>{});
    }

    /**
     * Encode a function signature following Solidity rules.
     * @tparam Args The argument types.
     * @param funcSig The function signature (name).
     */
    template <typename... Args> static Functor encode(const std::string& funcSig) {
      Functor ret;
      std::string fullSig = funcSig + "(" + listArgumentTypes<Args...>() + ")";
      auto hash = Utils::sha3(Utils::create_view_span(fullSig));
      ret.value = UintConv::bytesToUint32(hash.view(0,4));
      return ret;
    }
  }; // namespace FunctorEncoder

  /**
   * Number of data bytes a dynamic Bytes/string payload occupies in ABI wire
   * form. An empty payload contributes no data word; a non-empty payload is
   * rounded up to whole 32-byte words. The result is checked against the width
   * accepted by StrConv::padRightBytes so no size_t value is silently truncated.
   * @param size The payload length in bytes.
   * @return The zero-padded data width.
   */
  constexpr unsigned int paddedDynamicBytes(size_t size) {
    if (size == 0) return 0;
    if (size > static_cast<size_t>(std::numeric_limits<unsigned int>::max()) - 31) {
      throw std::length_error("ABI dynamic payload too large to pad");
    }
    return static_cast<unsigned int>(((size + 31) / 32) * 32);
  }

  // The ordinary dynamic encoder uses a minimal empty payload. Existing
  // std::array codecs historically included one zero data word for empty
  // string/Bytes elements. This explicit policy is entered only by an array
  // encoder and follows nested elements without changing standalone values.
  template <bool Event, typename T> struct LegacyArrayElementEncoder;
  inline uint64_t checkedLegacyArrayOffset(uint64_t base, size_t amount);

  /// Namespace for ABI-encoding functions.
  namespace Encoder {
    /**
     * Encode a uint256.
     * @param num The input to encode.
     * @return The encoded input.
     */
    Bytes encodeUint(const uint256_t& num);

    /**
     * Encode an int256.
     * @param num The input to encode.
     * @return The encoded input.
     */
    Bytes encodeInt(const int256_t& num);

    // The fixed Boost aliases have M magnitude bits plus a sign; native
    // signed integers have M-1 value bits. Both advertise the ABI intM domain.
    template<typename T> void requireIntRange(const T& num) {
      constexpr unsigned width = std::numeric_limits<T>::digits +
        (std::is_integral_v<T> ? 1 : 0);
      static_assert(width >= 8 && width <= 256 && width % 8 == 0);
      const int256_t limit = int256_t(1) << (width-1);
      const int256_t value(num);
      if (value < -limit || value >= limit) {
        throw std::out_of_range("ABI: signed value outside declared int range");
      }
    }

    ///@cond
    // General template for encoding type to bytes
    template<typename T, typename Enable = void>
    struct TypeEncoder {
      static Bytes encode(const T&) {
        static_assert(std::is_same_v<T, void>, "TypeName specialization for this type is not defined");
        return Bytes();
      }
    };

    // Specialization for default solidity types
    template <> struct TypeEncoder<Address> { static Bytes encode(const Address& add) { return StrConv::padLeftBytes(add, 32); }};
    template <> struct TypeEncoder<bool> { static Bytes encode(const bool& b) { return StrConv::padLeftBytes((b ? Bytes{0x01} : Bytes{0x00}), 32); }};
    template <> struct TypeEncoder<Hash> { static Bytes encode(const Hash& hash) { return hash.asBytes(); }; };
    template <> struct TypeEncoder<Bytes> {
      static Bytes encode(const Bytes& bytes) {
        unsigned int pad = paddedDynamicBytes(bytes.size());
        Bytes len = StrConv::padLeftBytes(Utils::uintToBytes(bytes.size()), 32);
        Bytes data = StrConv::padRightBytes(bytes, pad);
        len.reserve(len.size() + data.size());
        len.insert(len.end(), std::make_move_iterator(data.begin()), std::make_move_iterator(data.end()));
        return len;
      }
    };

    template <size_t N> struct TypeEncoder<FixedBytes<N>> {
      static_assert(N <= 32);

      static Bytes encode(const FixedBytes<N>& bytes) {
        Bytes result(32);
        std::ranges::copy(bytes, result.begin());
        return result;
      }
    };

    template <> struct TypeEncoder<std::string> {
      static Bytes encode(const std::string& str) {
        View<Bytes> bytes = Utils::create_view_span(str);
        unsigned int pad = paddedDynamicBytes(bytes.size());
        Bytes len = StrConv::padLeftBytes(Utils::uintToBytes(bytes.size()), 32);
        Bytes data = StrConv::padRightBytes(bytes, pad);
        len.reserve(len.size() + data.size());
        len.insert(len.end(), std::make_move_iterator(data.begin()), std::make_move_iterator(data.end()));
        return len;
      }
    };

    template <> struct TypeEncoder<std::string_view> {
      static Bytes encode(std::string_view str) {
        View<Bytes> bytes = Utils::create_view_span(str);
        unsigned int pad = paddedDynamicBytes(bytes.size());
        Bytes len = StrConv::padLeftBytes(Utils::uintToBytes(bytes.size()), 32);
        Bytes data = StrConv::padRightBytes(bytes, pad);
        len.reserve(len.size() + data.size());
        len.insert(len.end(), std::make_move_iterator(data.begin()), std::make_move_iterator(data.end()));
        return len;
      }
    };

    // Specializations for int types (int8_t, int16_t, int24_t, ..., int256_t)
    // Takes advantage of requires to check if the type is a or int.
    template<typename T>
    requires std::is_same_v<T, int8_t> || std::is_same_v<T, int16_t> || std::is_same_v<T, int24_t> ||
      std::is_same_v<T, int32_t> || std::is_same_v<T, int40_t> || std::is_same_v<T, int48_t> ||
      std::is_same_v<T, int56_t> || std::is_same_v<T, int64_t> || std::is_same_v<T, int72_t> ||
      std::is_same_v<T, int80_t> || std::is_same_v<T, int88_t> || std::is_same_v<T, int96_t> ||
      std::is_same_v<T, int104_t> || std::is_same_v<T, int112_t> || std::is_same_v<T, int120_t> ||
      std::is_same_v<T, int128_t> || std::is_same_v<T, int136_t> || std::is_same_v<T, int144_t> ||
      std::is_same_v<T, int152_t> || std::is_same_v<T, int160_t> || std::is_same_v<T, int168_t> ||
      std::is_same_v<T, int176_t> || std::is_same_v<T, int184_t> || std::is_same_v<T, int192_t> ||
      std::is_same_v<T, int200_t> || std::is_same_v<T, int208_t> || std::is_same_v<T, int216_t> ||
      std::is_same_v<T, int224_t> || std::is_same_v<T, int232_t> || std::is_same_v<T, int240_t> ||
      std::is_same_v<T, int248_t> || std::is_same_v<T, int256_t>
    struct TypeEncoder<T> {
      static Bytes encode(const T& i) {
        requireIntRange(i);
        return encodeInt(i);
      }
    };

    // Specialization for uint types (uint8_t, uint16_t, uint24_t, ..., uint256_t)
    // Takes advantage of requires to check if the type is a or uint.
    template<typename T>
    requires std::is_same_v<T, uint8_t> || std::is_same_v<T, uint16_t> || std::is_same_v<T, uint24_t> ||
      std::is_same_v<T, uint32_t> || std::is_same_v<T, uint40_t> || std::is_same_v<T, uint48_t> ||
      std::is_same_v<T, uint56_t> || std::is_same_v<T, uint64_t> || std::is_same_v<T, uint72_t> ||
      std::is_same_v<T, uint80_t> || std::is_same_v<T, uint88_t> || std::is_same_v<T, uint96_t> ||
      std::is_same_v<T, uint104_t> || std::is_same_v<T, uint112_t> || std::is_same_v<T, uint120_t> ||
      std::is_same_v<T, uint128_t> || std::is_same_v<T, uint136_t> || std::is_same_v<T, uint144_t> ||
      std::is_same_v<T, uint152_t> || std::is_same_v<T, uint160_t> || std::is_same_v<T, uint168_t> ||
      std::is_same_v<T, uint176_t> || std::is_same_v<T, uint184_t> || std::is_same_v<T, uint192_t> ||
      std::is_same_v<T, uint200_t> || std::is_same_v<T, uint208_t> || std::is_same_v<T, uint216_t> ||
      std::is_same_v<T, uint224_t> || std::is_same_v<T, uint232_t> || std::is_same_v<T, uint240_t> ||
      std::is_same_v<T, uint248_t> || std::is_same_v<T, uint256_t>
    struct TypeEncoder<T> {
      static Bytes encode(const T& i) {
        return encodeUint(i);
      }
    };

    // Specialization for enum types
    template <typename T>
    requires std::is_enum_v<T>
    struct TypeEncoder<T> {
      static Bytes encode(const T& i) {
        return encodeUint(static_cast<uint8_t>(i));
      }
    };

    // Forward declaration of TypeEncode<std::vector<T>> so TypeEncoder<std::tuple<Ts...>> can see it.
    template <typename T> struct TypeEncoder<std::vector<T>> {
      static Bytes encode(const std::vector<T>& v);
    };

    // Forward declaration of TypeEncode<std::array<T>> so TypeEncoder<std::tuple<Ts...>> can see it.
    template <typename T, size_t N> struct TypeEncoder<std::array<T, N>> {
      static Bytes encode(const std::array<T, N>& v);
    };

    // Forward declaration of TypeEncoder<FixedArray<T, N>> for recursive use.
    template <typename T, size_t N> struct TypeEncoder<FixedArray<T, N>> {
      static Bytes encode(const FixedArray<T, N>& v);
    };

    /**
     * Actual head width of an argument list or tuple body: one offset word per
     * dynamic item and the complete inline encoding of every static item.
     * Used only when hasInlineLegacyArray holds for some item; for
     * every other layout it equals calculateTotalOffset.
     * @param items The items in head order.
     * @return The head width in bytes.
     */
    template <typename... Items> uint64_t actualHeadBytes(const Items&... items) {
      uint64_t total = 0;
      auto add = [&total]<typename Item>(const Item& item) {
        if constexpr (isDynamic<Item>()) total = checkedLegacyArrayOffset(total, 32);
        else total = checkedLegacyArrayOffset(total, TypeEncoder<Item>::encode(item).size());
      };
      (add(items), ...);
      return total;
    }

    // Specialization for std::tuple<T>
    template <typename... Ts> struct TypeEncoder<std::tuple<Ts...>> {
      static Bytes encode(const std::tuple<Ts...>& t) {
        Bytes result;
        Bytes dynamicBytes;
        uint64_t nextOffset = calculateTotalOffset<Ts...>();
        if constexpr ((false || ... || hasInlineLegacyArray<Ts>())) {
          nextOffset = std::apply([](const auto&... items) { return actualHeadBytes(items...); }, t);
        }
        std::apply([&result, &dynamicBytes, &nextOffset](const auto&... args) {
          auto encodeItem = [&]<typename ItemType>(const ItemType& item) {
            if (isDynamic<ItemType>()) {
              Bytes packed = TypeEncoder<ItemType>::encode(item);
              append(result, StrConv::padLeftBytes(Utils::uintToBytes(nextOffset), 32));
              nextOffset += packed.size();
              dynamicBytes.insert(dynamicBytes.end(), packed.begin(), packed.end());
            } else {
              append(result, TypeEncoder<ItemType>::encode(item));
            }
          };
          (encodeItem(args), ...);
        }, t);
        result.insert(result.end(), dynamicBytes.begin(), dynamicBytes.end());
        return result;
      }
    };

    // Specialization for std::pair<T, U>
    template<typename T, typename U>
    struct TypeEncoder<std::pair<T, U>> {
      static Bytes encode(const std::pair<T, U>& p) {
        using Tuple = std::tuple<const T&, const U&>;
        return TypeEncoder<Tuple>::encode(Tuple(p.first, p.second));
      }
    };

    // Specialization for std::vector<T>
    template <typename T>
    Bytes TypeEncoder<std::vector<T>>::encode(const std::vector<T>& v) {
      Bytes result;
      uint64_t nextOffset = 32 * v.size();  // First 32 bytes are the length of the dynamic array
      if constexpr (isDynamic<T>()) {
        // If the vector is dynamic, we need to account the offsets of each tuple
        Bytes dynamicData;
        Bytes dynamicOffSets;

        // Encode each item within the vector
        for (const auto& t : v) {
          append(dynamicOffSets, UintConv::uint256ToBytes(nextOffset));
          Bytes dynamicBytes = TypeEncoder<T>::encode(t);  // We're calling the encode function specialized for the T type.
          nextOffset += dynamicBytes.size();
          dynamicData.insert(dynamicData.end(), dynamicBytes.begin(), dynamicBytes.end());
        }

        // Add the array length, dynamic offsets and dynamic data
        append(result, StrConv::padLeftBytes(Utils::uintToBytes(v.size()), 32));
        append(result, dynamicOffSets);
        result.insert(result.end(), dynamicData.begin(), dynamicData.end());
        return result;
      } else {
        // Add array length and append
        append(result, StrConv::padLeftBytes(Utils::uintToBytes(v.size()), 32));
        for (const auto& t : v) append(result, TypeEncoder<T>::encode(t));
        return result;
      }
    };

    // Specialization for std::array<T, N>
    template <typename T, size_t N>
    Bytes TypeEncoder<std::array<T, N>>::encode(const std::array<T, N>& v) {
      Bytes result;
      if (v.size() > std::numeric_limits<uint64_t>::max() / 32)
        throw std::length_error("ABI legacy array element head size overflow");
      uint64_t nextOffset = static_cast<uint64_t>(v.size()) * 32;
      if constexpr (isDynamic<T>()) {
        // If the array is dynamic, we need to account the offsets of each tuple
        Bytes dynamicData;
        Bytes dynamicOffSets;

        // Encode each item within the array
        for (const auto& t : v) {
          append(dynamicOffSets, UintConv::uint256ToBytes(nextOffset));
          Bytes dynamicBytes = LegacyArrayElementEncoder<false, T>::encode(t);
          nextOffset = checkedLegacyArrayOffset(nextOffset, dynamicBytes.size());
          dynamicData.insert(dynamicData.end(), dynamicBytes.begin(), dynamicBytes.end());
        }

        // Add the array length, dynamic offsets and dynamic data
        append(result, StrConv::padLeftBytes(Utils::uintToBytes(v.size()), 32));
        append(result, dynamicOffSets);
        result.insert(result.end(), dynamicData.begin(), dynamicData.end());
        return result;
      } else {
        // Add array length and append
        append(result, StrConv::padLeftBytes(Utils::uintToBytes(v.size()), 32));
        for (const auto& t : v) append(result, LegacyArrayElementEncoder<false, T>::encode(t));
        return result;
      }
    };

    // A legacy T[] element used inside the additive FixedArray tree. The
    // runtime length and historical empty-element padding still belong to
    // the std::array codec, even when an explicit outer array contains it.
    template <typename T, size_t N>
    struct TypeEncoder<FixedArrayDetail::DynamicArray<T, N>> {
      static Bytes encode(const FixedArrayDetail::DynamicArray<T, N>& value) {
        return TypeEncoder<std::array<T, N>>::encode(value.values);
      }
    };

    // Specialization for the explicit ABI::FixedArray<T, N> (Solidity T[N]).
    // There is no length word. Static elements are inline; dynamic elements
    // occupy N head offsets relative to the start of this array body.
    template <typename T, size_t N>
    Bytes TypeEncoder<FixedArray<T, N>>::encode(const FixedArray<T, N>& v) {
      using Element = FixedArrayDetail::CanonicalElement<std::remove_cvref_t<T>>;
      using Canonical = typename Element::Type;
      Bytes result;
      if constexpr (isDynamic<Canonical>()) {
        Bytes dynamicData;
        Bytes dynamicOffsets;
        if (N > std::numeric_limits<uint64_t>::max() / 32)
          throw std::length_error("ABI fixed array head size overflow");
        uint64_t nextOffset = static_cast<uint64_t>(N) * 32;
        for (const T& item : v.values) {
          append(dynamicOffsets, StrConv::padLeftBytes(Utils::uintToBytes(nextOffset), 32));
          Bytes packed = TypeEncoder<Canonical>::encode(Element::normalize(item));
          if (packed.size() > std::numeric_limits<uint64_t>::max() - nextOffset)
            throw std::length_error("ABI fixed array tail size overflow");
          nextOffset += packed.size();
          dynamicData.insert(dynamicData.end(), packed.begin(), packed.end());
        }
        result.insert(result.end(), dynamicOffsets.begin(), dynamicOffsets.end());
        result.insert(result.end(), dynamicData.begin(), dynamicData.end());
      } else {
        for (const T& item : v.values)
          append(result, TypeEncoder<Canonical>::encode(Element::normalize(item)));
      }
      return result;
    };

    ///@endcond

    /**
     * The main encode function. Use this one.
     * @tparam T Any supported ABI type (first one).
     * @tparam Ts Any supported ABI type (any other).
     * @param first First type to encode.
     * @param rest The rest of the types to encode, if any.
     * @return The encoded data.
     */
    template<typename T, typename... Ts> Bytes encodeData(const T& first, const Ts&... rest) {
      Bytes result;
      // Explicit template arguments from packed messages may be const references.
      // Match encodeItem's value-type deduction when sizing the actual head.
      uint64_t nextOffset = calculateTotalOffset<std::remove_cvref_t<T>, std::remove_cvref_t<Ts>...>();
      if constexpr (hasInlineLegacyArray<T>() || (false || ... || hasInlineLegacyArray<Ts>())) {
        nextOffset = actualHeadBytes(first, rest...);
      }
      Bytes dynamicBytes;
      auto encodeItem = [&]<typename ItemType>(const ItemType& item) {
        if constexpr (isDynamic<ItemType>()) {
          Bytes packed = TypeEncoder<ItemType>::encode(item);
          append(result, StrConv::padLeftBytes(Utils::uintToBytes(nextOffset), 32));
          nextOffset += packed.size();
          dynamicBytes.insert(dynamicBytes.end(), packed.begin(), packed.end());
        } else append(result, TypeEncoder<ItemType>::encode(item));
      };
      encodeItem(first);
      (encodeItem(rest), ...);
      result.insert(result.end(), dynamicBytes.begin(), dynamicBytes.end());
      return result;
    }

    // Template overload for empty tuples or no arguments
    template <typename... Ts>
    requires (sizeof...(Ts) == 0)
    Bytes encodeData(const std::tuple<Ts...>& tup) {
      return {};
    }
    Bytes encodeError(std::string_view reason);
  }; // namespace Encoder

  /**
   * EventEncoder works similarly to FunctionEncoder and the ABI Encoder itself,
   * but with different data structures and rules.
   */
  namespace EventEncoder {
    /**
     * Encode a event signature following Solidity rules.
     * @tparam Args The argument types.
     * @param funcSig The event signature (name).
     */
    template <typename... Args> static Hash encodeSignature(const std::string& funcSig) {
      std::string fullSig = funcSig + "(" + FunctorEncoder::listArgumentTypes<Args...>() + ")";
      return Utils::sha3(Utils::create_view_span(fullSig));
    }

    ///@cond
    template<typename T, typename Enable = void>
    struct TypeEncoder {
      static Bytes encode(const T&) {
        static_assert(std::is_same_v<T, void>, "TypeName specialization for this type is not defined");
        return Bytes();
      }
    };

    // Specialization for default solidity types
    template <> struct TypeEncoder<Address> { static Bytes encode(const Address& add) { return Encoder::TypeEncoder<Address>::encode(add); }};
    template <> struct TypeEncoder<bool> { static Bytes encode(const bool& b) { return Encoder::TypeEncoder<bool>::encode(b); }};
    template <> struct TypeEncoder<Bytes> {
      static Bytes encode(const Bytes& bytes) {
        // Almost the same as ABI::Encoder::encode, but without the padding.
        unsigned int pad = paddedDynamicBytes(bytes.size());
        return StrConv::padRightBytes(bytes, pad);
      }
    };

    template <> struct TypeEncoder<std::string> {
      static Bytes encode(const std::string& str) {
        View<Bytes> bytes = Utils::create_view_span(str);
        unsigned int pad = paddedDynamicBytes(bytes.size());
        return StrConv::padRightBytes(bytes, pad);
      }
    };

    // Specializations for int types (int8_t, int16_t, int24_t, ..., int256_t)
    // Takes advantage of requires to check if the type is a or int.
    template<typename T>
    requires std::is_same_v<T, int8_t> || std::is_same_v<T, int16_t> || std::is_same_v<T, int24_t> ||
      std::is_same_v<T, int32_t> || std::is_same_v<T, int40_t> || std::is_same_v<T, int48_t> ||
      std::is_same_v<T, int56_t> || std::is_same_v<T, int64_t> || std::is_same_v<T, int72_t> ||
      std::is_same_v<T, int80_t> || std::is_same_v<T, int88_t> || std::is_same_v<T, int96_t> ||
      std::is_same_v<T, int104_t> || std::is_same_v<T, int112_t> || std::is_same_v<T, int120_t> ||
      std::is_same_v<T, int128_t> || std::is_same_v<T, int136_t> || std::is_same_v<T, int144_t> ||
      std::is_same_v<T, int152_t> || std::is_same_v<T, int160_t> || std::is_same_v<T, int168_t> ||
      std::is_same_v<T, int176_t> || std::is_same_v<T, int184_t> || std::is_same_v<T, int192_t> ||
      std::is_same_v<T, int200_t> || std::is_same_v<T, int208_t> || std::is_same_v<T, int216_t> ||
      std::is_same_v<T, int224_t> || std::is_same_v<T, int232_t> || std::is_same_v<T, int240_t> ||
      std::is_same_v<T, int248_t> || std::is_same_v<T, int256_t>
    struct TypeEncoder<T> {
      static Bytes encode(const T& i) {
        ABI::Encoder::requireIntRange(i);
        return ABI::Encoder::encodeInt(i);
      }
    };

    // Specialization for uint types (uint8_t, uint16_t, uint24_t, ..., uint256_t)
    // Takes advantage of requires to check if the type is a or uint.
    template<typename T>
    requires std::is_same_v<T, uint8_t> || std::is_same_v<T, uint16_t> || std::is_same_v<T, uint24_t> ||
      std::is_same_v<T, uint32_t> || std::is_same_v<T, uint40_t> || std::is_same_v<T, uint48_t> ||
      std::is_same_v<T, uint56_t> || std::is_same_v<T, uint64_t> || std::is_same_v<T, uint72_t> ||
      std::is_same_v<T, uint80_t> || std::is_same_v<T, uint88_t> || std::is_same_v<T, uint96_t> ||
      std::is_same_v<T, uint104_t> || std::is_same_v<T, uint112_t> || std::is_same_v<T, uint120_t> ||
      std::is_same_v<T, uint128_t> || std::is_same_v<T, uint136_t> || std::is_same_v<T, uint144_t> ||
      std::is_same_v<T, uint152_t> || std::is_same_v<T, uint160_t> || std::is_same_v<T, uint168_t> ||
      std::is_same_v<T, uint176_t> || std::is_same_v<T, uint184_t> || std::is_same_v<T, uint192_t> ||
      std::is_same_v<T, uint200_t> || std::is_same_v<T, uint208_t> || std::is_same_v<T, uint216_t> ||
      std::is_same_v<T, uint224_t> || std::is_same_v<T, uint232_t> || std::is_same_v<T, uint240_t> ||
      std::is_same_v<T, uint248_t> || std::is_same_v<T, uint256_t>
    struct TypeEncoder<T> {
      static Bytes encode(const T& i) {
        return ABI::Encoder::encodeUint(i);
      }
    };

    // Specialization for enum types
    template <typename T> requires std::is_enum_v<T> struct TypeEncoder<T> {
      static Bytes encode(const T& i) { return ABI::Encoder::encodeUint(static_cast<uint8_t>(i)); }
    };

    // Forward declaration of TypeEncode<std::vector<T>> so TypeEncoder<std::tuple<Ts...>> can see it.
    template <typename T> struct TypeEncoder<std::vector<T>> {
      static Bytes encode(const std::vector<T>& v);
    };

    // Forward declaration of TypeEncode<std::array<T, N>> so TypeEncoder<std::tuple<Ts...>> can see it.
    template <typename T, size_t N> struct TypeEncoder<std::array<T, N>> {
      static Bytes encode(const std::array<T,N>& v);
    };

    /// Specialization for std::tuple<T>
    template <typename... Ts> struct TypeEncoder<std::tuple<Ts...>> {
      static Bytes encode(const std::tuple<Ts...>& t) {
        Bytes result;
        std::apply([&result](const auto&... args) {
          auto encodeItem = [&]<typename ItemType>(const ItemType& item) {
            append(result, TypeEncoder<ItemType>::encode(item));
          };
          (encodeItem(args), ...);
        }, t);
        return result;
      }
    };

    // Specialization for std::vector<T>
    template <typename T> Bytes TypeEncoder<std::vector<T>>::encode(const std::vector<T>& v) {
      Bytes result;
      for (const T& item : v) append(result, TypeEncoder<T>::encode(item));
      return result;
    };
    // Specialization for std::array<T,N>
    template <typename T, size_t N> Bytes TypeEncoder<std::array<T,N>>::encode(const std::array<T,N>& v) {
      Bytes result;
      for (const T& item : v) append(result, LegacyArrayElementEncoder<true, T>::encode(item));
      return result;
    };

    // Indexed fixed arrays use the in-place event preimage: the concatenation
    // of each element's in-place encoding, with no relative offsets and no
    // array-length word. This mirrors the std::array/std::vector event
    // encoders above and Solidity's indexed event encoding rules; it must not
    // reuse Encoder::TypeEncoder<FixedArray>, which emits an offset head for
    // dynamic elements.
    template <typename T, size_t N> struct TypeEncoder<FixedArray<T,N>> {
      static Bytes encode(const FixedArray<T,N>& v) {
        Bytes result;
        for (const T& item : v.values) append(result, TypeEncoder<T>::encode(item));
        return result;
      }
    };

    ///@endcond

    // Recognize legacy arrays only for topic hashing. The historical isArray
    // trait also affects ordinary ABI layout and must retain its old behavior.
    template <typename T> struct isLegacyTopicArray : std::false_type {};
    template <typename T, size_t N>
    struct isLegacyTopicArray<std::array<T, N>> : std::true_type {};

    /**
     * Encode an indexed parameter for topic storage, as specified here:
     * https://docs.soliditylang.org/en/develop/abi-spec.html#events
     * https://docs.soliditylang.org/en/develop/abi-spec.html#indexed-event-encoding
     * @tparam T Any supported ABI type (first one, it is either a single type a struct)
     * @param item The parameter to encode.
     * @return The encoded data.
     */
    template<typename T> Hash encodeTopicSignature(const T& item) {
      // If it is a string or Bytes, hash the string itself without encoding.
      if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, Bytes>) {
        return Utils::sha3(Utils::create_view_span(item));
      }
      Bytes result = TypeEncoder<T>::encode(item);
      if constexpr (isTuple<T>::value || isVector<T>::value || isLegacyTopicArray<T>::value || isFixedArrayV<T>) {
        return Utils::sha3(result); // If it is a dynamic type, hash the encoded result.
      }
      return Hash(result);
    }

    /// Similar to ABI::Encoder::Encode, but instead takes std::tuple<EventParam...> as input.
    template <typename... Args, bool... Flags>
    Bytes encodeEventData(const std::tuple<EventParam<Args, Flags>...>& params) {
      Bytes result;
      // Only nonindexed parameters appear in event data, so the starting
      // dynamic offset must count the filtered head width rather than every
      // raw Args type.
      uint64_t nextOffset =
        EventDataHeadWidth<std::tuple<EventParam<Args, Flags>...>>::value;
      if constexpr ((false || ... || (!Flags && hasInlineLegacyArray<Args>()))) {
        // Size the filtered head from the actual inline encodings.
        nextOffset = 0;
        auto addWidth = [&nextOffset]<typename EventParamType>(const EventParamType& item) {
          if constexpr (!EventParamType::isIndexed) {
            using ItemType = std::decay_t<decltype(item.value)>;
            if constexpr (isDynamic<ItemType>()) nextOffset = checkedLegacyArrayOffset(nextOffset, 32);
            else nextOffset = checkedLegacyArrayOffset(
              nextOffset, ABI::Encoder::TypeEncoder<ItemType>::encode(item.value).size());
          }
        };
        std::apply([&addWidth](const auto&... args) { (addWidth(args), ...); }, params);
      }
      Bytes dynamicBytes;
      auto encodeItem = [&]<typename EventParamType>(const EventParamType& item) {
        if constexpr (EventParamType::isIndexed) return;
        using ItemType = std::decay_t<decltype(item.value)>;
        if constexpr (isDynamic<ItemType>()) {
          Bytes packed = ABI::Encoder::TypeEncoder<ItemType>::encode(item.value);
          append(result, StrConv::padLeftBytes(Utils::uintToBytes(nextOffset), 32));
          nextOffset += packed.size();
          dynamicBytes.insert(dynamicBytes.end(), packed.begin(), packed.end());
        } else append(result, ABI::Encoder::TypeEncoder<ItemType>::encode(item.value));
      };
      std::apply([&encodeItem](const auto&... args) {
        (encodeItem(args), ...);
      }, params);

      result.insert(result.end(), dynamicBytes.begin(), dynamicBytes.end());
      return result;
    }

  }; // namespace EventEncoder

  inline uint64_t checkedLegacyArrayOffset(uint64_t base, size_t amount) {
    if (amount > std::numeric_limits<uint64_t>::max() - base)
      throw std::length_error("ABI legacy array tail offset overflow");
    return base + static_cast<uint64_t>(amount);
  }

  // Propagate historical empty-element padding only while an existing
  // std::array is encoded. The policy is an explicit template argument rather
  // than mutable thread-local state, so nested encoding and exceptions cannot
  // change an unrelated ordinary call's wire bytes.
  template <bool Event, typename T> struct LegacyArrayElementEncoder {
    static Bytes encode(const T& value) {
      Bytes result;
      if constexpr (Event) result = EventEncoder::TypeEncoder<T>::encode(value);
      else result = Encoder::TypeEncoder<T>::encode(value);
      if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view>) {
        if (value.empty()) result.insert(result.end(), 32, uint8_t{0});
      }
      return result;
    }
  };

  template <bool Event, typename T> struct LegacyArrayElementEncoder<Event, std::vector<T>> {
    static Bytes encode(const std::vector<T>& value) {
      if constexpr (std::is_same_v<std::vector<T>, Bytes>) {
        Bytes result;
        if constexpr (Event) result = EventEncoder::TypeEncoder<Bytes>::encode(value);
        else result = Encoder::TypeEncoder<Bytes>::encode(value);
        if (value.empty()) result.insert(result.end(), 32, uint8_t{0});
        return result;
      } else if constexpr (Event) {
        Bytes result;
        for (const T& item : value)
          append(result, LegacyArrayElementEncoder<Event, T>::encode(item));
        return result;
      } else {
        Bytes result;
        if (value.size() > std::numeric_limits<uint64_t>::max() / 32)
          throw std::length_error("ABI legacy array element head size overflow");
        const uint64_t headBytes = static_cast<uint64_t>(value.size()) * 32;
        if constexpr (isDynamic<T>()) {
          Bytes tails;
          for (const T& item : value) {
            const uint64_t offset = checkedLegacyArrayOffset(headBytes, tails.size());
            append(result, UintConv::uint256ToBytes(offset));
            append(tails, LegacyArrayElementEncoder<Event, T>::encode(item));
          }
          Bytes encoded = StrConv::padLeftBytes(Utils::uintToBytes(value.size()), 32);
          append(encoded, result);
          append(encoded, tails);
          return encoded;
        } else {
          append(result, StrConv::padLeftBytes(Utils::uintToBytes(value.size()), 32));
          for (const T& item : value)
            append(result, LegacyArrayElementEncoder<Event, T>::encode(item));
          return result;
        }
      }
    }
  };

  template <bool Event, typename... Ts>
  struct LegacyArrayElementEncoder<Event, std::tuple<Ts...>> {
    static Bytes encode(const std::tuple<Ts...>& value) {
      Bytes result;
      if constexpr (Event) {
        std::apply([&](const auto&... items) {
          (append(result, LegacyArrayElementEncoder<Event,
            std::remove_cvref_t<decltype(items)>>::encode(items)), ...);
        }, value);
      } else {
        Bytes tails;
        uint64_t nextOffset = calculateTotalOffset<Ts...>();
        if constexpr ((false || ... || hasInlineLegacyArray<Ts>())) {
          // Size the element head from the actual inline encodings.
          nextOffset = 0;
          std::apply([&](const auto&... items) {
            auto addWidth = [&]<typename Item>(const Item& item) {
              if constexpr (isDynamic<Item>()) nextOffset = checkedLegacyArrayOffset(nextOffset, 32);
              else nextOffset = checkedLegacyArrayOffset(
                nextOffset, LegacyArrayElementEncoder<Event, Item>::encode(item).size());
            };
            (addWidth(items), ...);
          }, value);
        }
        std::apply([&](const auto&... items) {
          auto encodeItem = [&]<typename Item>(const Item& item) {
            Bytes packed = LegacyArrayElementEncoder<Event, Item>::encode(item);
            if constexpr (isDynamic<Item>()) {
              append(result, StrConv::padLeftBytes(Utils::uintToBytes(nextOffset), 32));
              nextOffset = checkedLegacyArrayOffset(nextOffset, packed.size());
              append(tails, packed);
            } else append(result, packed);
          };
          (encodeItem(items), ...);
        }, value);
        append(result, tails);
      }
      return result;
    }
  };

  template <bool Event, typename T, typename U>
  struct LegacyArrayElementEncoder<Event, std::pair<T, U>> {
    static Bytes encode(const std::pair<T, U>& value) {
      using Tuple = std::tuple<const T&, const U&>;
      return LegacyArrayElementEncoder<Event, Tuple>::encode(Tuple(value.first, value.second));
    }
  };

  /// Namespace for ABI-decoding functions.
  namespace Decoder {
    enum class TailValidation { Legacy, CompleteWord };

    // One context follows every view derived from the root ABI payload. Charges
    // use ABI bytes and words, not host object sizes or allocator capacity.
    struct DecodeContext {
      size_t rootSize;
      const uint8_t* rootData;
      size_t visits = 0;
      size_t logicalBytes = 0;
      size_t work = 0;
      size_t depth = 0;
      size_t peakDepth = 0;
      size_t legacyArrayDepth = 0;
      size_t visitLimit;
      size_t byteLimit;
      size_t workLimit;
      TailValidation tailValidation;
      bool signedDomainValidation = false;
      static constexpr size_t depthLimit = 128;
      std::array<size_t, depthLimit> frameEnd{};

      static size_t scaled(size_t input, size_t factor, size_t allowance) {
        if (input > (std::numeric_limits<size_t>::max() - allowance) / factor)
          return std::numeric_limits<size_t>::max();
        return input * factor + allowance;
      }

      explicit DecodeContext(const View<Bytes>& root,
                             TailValidation validation = TailValidation::CompleteWord)
        : rootSize(root.size()), rootData(root.data()),
          visitLimit(scaled(root.size() / 32, 64, 4096)),
          byteLimit(scaled(root.size(), 8, 16384)),
          workLimit(scaled(root.size() / 32, 64, 4096)), tailValidation(validation) {}

      size_t rootOffset(const View<Bytes>& bytes) const {
        return static_cast<size_t>(bytes.data() - rootData);
      }
      void noteEnd(const View<Bytes>& bytes, size_t end) {
        const size_t base = rootOffset(bytes);
        if (end > std::numeric_limits<size_t>::max() - base)
          throw std::length_error("ABI decoded end overflow");
        for (size_t i = 0; i < depth; ++i)
          frameEnd[i] = std::max(frameEnd[i], base + end);
      }
      size_t currentEnd() const { return frameEnd[depth - 1]; }

      static void requireCharge(size_t used, size_t amount, size_t limit) {
        if (used > limit || amount > limit - used)
          throw std::length_error("ABI cumulative decode budget exceeded");
      }
      static void charge(size_t& used, size_t amount, size_t limit) {
        requireCharge(used, amount, limit);
        used += amount;
      }
      void checkVisits(size_t amount) const { requireCharge(visits, amount, visitLimit); }
      void chargeBytes(size_t amount) { charge(logicalBytes, amount, byteLimit); }
      void chargeWork(size_t amount = 1) { charge(work, amount, workLimit); }
      void chargeCopiedWords(size_t bytes) { chargeWork(bytes / 32 + (bytes % 32 != 0)); }
      void enter() {
        if (depth >= depthLimit) throw std::length_error("ABI nesting budget exceeded");
        charge(visits, 1, visitLimit);
        chargeWork();
        frameEnd[depth] = 0;
        ++depth;
        peakDepth = std::max(peakDepth, depth);
      }
      void leave() { --depth; }
      void checkFrame(const View<Bytes>& bytes) const {
        if (bytes.size() > rootSize) throw std::length_error("ABI frame exceeds root payload");
      }
    };

    struct DecodeVisit {
      DecodeContext& context;
      explicit DecodeVisit(DecodeContext& context) : context(context) { context.enter(); }
      ~DecodeVisit() { context.leave(); }
    };

    // Existing std::array values carry a zero data word after every empty
    // string/Bytes element, including elements nested through tuples/vectors.
    // Keep this requirement scoped to array elements so ordinary standalone
    // empty dynamic values can retain their minimal wire representation.
    struct LegacyArrayDecodeScope {
      DecodeContext& context;
      explicit LegacyArrayDecodeScope(DecodeContext& context) : context(context) {
        ++context.legacyArrayDepth;
      }
      ~LegacyArrayDecodeScope() { --context.legacyArrayDepth; }
    };

    // Entering an explicit FixedArray is a canonical type boundary. A legacy
    // array around it cannot impose its empty-element padding on a new inner
    // fixed array; any legacy element inside opens its own scope below.
    struct ExplicitFixedArrayDecodeScope {
      DecodeContext& context;
      size_t savedDepth;
      explicit ExplicitFixedArrayDecodeScope(DecodeContext& context)
        : context(context), savedDepth(context.legacyArrayDepth) {
        context.legacyArrayDepth = 0;
      }
      ~ExplicitFixedArrayDecodeScope() { context.legacyArrayDepth = savedDepth; }
    };

    inline void requireRange(const View<Bytes>& bytes, uint64_t start, size_t length) {
      if (start > bytes.size() || length > bytes.size() - static_cast<size_t>(start))
        throw std::length_error("ABI data out of range");
    }

    inline size_t readSizeWord(const View<Bytes>& bytes, uint64_t start, DecodeContext& context) {
      context.checkFrame(bytes);
      requireRange(bytes, start, 32);
      context.chargeWork();
      context.noteEnd(bytes, static_cast<size_t>(start) + 32);
      size_t value = 0;
      for (size_t i = 0; i < 32; ++i) {
        const size_t digit = bytes[static_cast<size_t>(start) + i];
        if (value > (std::numeric_limits<size_t>::max() - digit) / 256)
          throw std::length_error("ABI structural word exceeds machine size");
        value = value * 256 + digit;
      }
      return value;
    }

    inline size_t readOffset(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
      const size_t offset = readSizeWord(bytes, index, context);
      index = static_cast<uint64_t>(static_cast<size_t>(index) + 32);
      requireRange(bytes, offset, 0);
      return offset;
    }

    inline void requireLegacyEmptyPadding(const View<Bytes>& bytes, size_t dataStart,
                                          DecodeContext& context) {
      if (context.legacyArrayDepth == 0) return;
      // readSizeWord verifies that the full historical data word exists,
      // records its end for inline-array sibling cursors, and rejects any
      // nonzero word instead of consuming a sibling scalar as padding.
      if (readSizeWord(bytes, dataStart, context) != 0)
        throw std::length_error("ABI legacy array empty payload has nonzero padding");
      context.chargeBytes(32);
    }

    inline size_t checkedProduct(size_t count, size_t width) {
      if (width && count > std::numeric_limits<size_t>::max() / width)
        throw std::length_error("ABI head size overflow");
      return count * width;
    }

    inline size_t paddedDynamicBytes(size_t length) {
      if (length > std::numeric_limits<size_t>::max() - 31)
        throw std::length_error("ABI padded length overflow");
      return std::max<size_t>(32, ((length + 31) / 32) * 32);
    }

    inline size_t decodedDynamicDataBytes(size_t length, const DecodeContext& context) {
      // Canonical empty tails end immediately after their length word. A
      // historical array's empty element has one additional zero data word.
      if (length == 0 && context.legacyArrayDepth == 0) return 0;
      return paddedDynamicBytes(length);
    }

    inline size_t checkedSum(size_t left, size_t right) {
      if (right > std::numeric_limits<size_t>::max() - left)
        throw std::length_error("ABI span size overflow");
      return left + right;
    }

    // Complete-word (post-legacy) decoding rejects two offset-addressed
    // sibling elements whose byte frames intersect: elements of an explicit
    // FixedArray, a std::vector or a historical std::array, and the dynamic
    // members of a tuple or of the top-level argument list. A frame starts
    // at the element's validated offset and ends at the furthest byte its
    // decoder consumed, nested tails included; both are root positions, so
    // each element owns one contiguous frame. Partial overlap, containment,
    // interleaved tails and a nested tail shared by different heads all
    // intersect. Equal frames are legal shared-tail aliases, frames may be
    // stored in any order or with gaps, a zero-byte frame (a zero-extent
    // dynamic FixedArray) claims no bytes, and head-only static members have
    // no frame. The bookkeeping reads no payload and charges no visit, work
    // or byte budget, and is inactive for legacy decoding, so historical
    // acceptance and accounting are unchanged.
    inline void rejectSiblingFrameOverlap(std::vector<std::pair<size_t, size_t>>& frames) {
      std::sort(frames.begin(), frames.end());
      const std::pair<size_t, size_t>* previous = nullptr;
      for (const auto& frame : frames) {
        if (frame.first == frame.second) continue;
        // Sorted, nonempty, and pairwise equal-or-disjoint so far: any
        // earlier frame ends at or before previous->second.
        if (previous != nullptr && frame.first < previous->second && frame != *previous)
          throw std::length_error("ABI sibling element frames overlap");
        previous = &frame;
      }
    }

    struct SiblingElementFrames {
      bool active;
      std::vector<std::pair<size_t, size_t>> frames;

      SiblingElementFrames(const DecodeContext& context, size_t count)
        : active(context.tailValidation == TailValidation::CompleteWord) {
        if (active) frames.reserve(count);
      }
      // Element i's validated offset, relative to the array element body.
      void recordStart(const DecodeContext& context, const View<Bytes>& body, size_t offset) {
        if (active) frames.emplace_back(checkedSum(context.rootOffset(body), offset), 0);
      }
      // Called right after element i returned from decodeValue: that visit's
      // completed frame end stays at the current depth until the next visit.
      void recordEnd(const DecodeContext& context, size_t i) {
        if (!active) return;
        auto& frame = frames[i];
        frame.second = std::max(frame.first, context.frameEnd[context.depth]);
      }
      void rejectOverlap() {
        if (active) rejectSiblingFrameOverlap(frames);
      }
    };

    template<typename T> constexpr size_t minimumHeadBytes();
    template<typename T, size_t... I> constexpr size_t tupleMinimumHeadBytes(std::index_sequence<I...>) {
      return (size_t(0) + ... + minimumHeadBytes<std::tuple_element_t<I, T>>());
    }
    template<typename T> constexpr size_t minimumHeadBytes() {
      if constexpr (isFixedArrayV<T>) {
        if constexpr (isDynamic<T>()) return 32;
        else {
          constexpr size_t elementBytes = minimumHeadBytes<FixedArrayDetail::CanonicalType<fixedArrayElementTypeT<T>>>();
          constexpr size_t extent = fixedArrayExtent<T>::value;
          if (elementBytes != 0 && extent > std::numeric_limits<size_t>::max() / elementBytes)
            throw std::length_error("ABI fixed array head size overflow");
          return extent * elementBytes;
        }
      }
      else if constexpr (isTuple<T>::value && !isDynamic<T>())
        return tupleMinimumHeadBytes<T>(std::make_index_sequence<std::tuple_size_v<T>>{});
      else return 32;
    }
    /**
     * Decode a uint256.
     * @param bytes The data string to decode.
     * @param index The point on the encoded string to start decoding.
     * @return The decoded data.
     * @throw std::length_error if data is too short for the type.
     */
    uint256_t decodeUint(const View<Bytes>& bytes, uint64_t& index);

    /**
     * Decode an int256.
     * @param bytes The data string to decode.
     * @param index The point on the encoded string to start decoding.
     * @return The decoded data.
     * @throw std::length_error if data is too short for the type.
     */
    int256_t decodeInt(const View<Bytes>& bytes, uint64_t& index);

    /// @cond
    // General template for bytes to type decoding
    template<typename T, typename Enable = void> struct TypeDecoder {
      static T decode(const View<Bytes>&, uint64_t&, DecodeContext&) {
        static_assert(always_false<T>(), "TypeName specialization for this type is not defined");
      }
    };

    template<typename T>
    T decodeValue(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context);

    // Specialization for default solidity types
    template <> struct TypeDecoder<Address> {
      static Address decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
        requireRange(bytes, index, 32);
        context.chargeBytes(32);
        context.chargeWork();
        for (size_t i = 0; i < 12; ++i) {
          if (bytes[index + i] != 0x00) {
            throw std::invalid_argument("ABI: noncanonical address word");
          }
        }
        auto result = Address(bytes.subspan(index + 12, 20));
        index += 32;
        return result;
      }
    };

    template <> struct TypeDecoder<Hash> {
      static Hash decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
        requireRange(bytes, index, 32);
        context.chargeBytes(32);
        context.chargeWork();
        auto result = Hash(bytes.subspan(index, 32));
        index += 32;
        return result;
      }
    };

    template <> struct TypeDecoder<bool> {
      static bool decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
        requireRange(bytes, index, 32);
        context.chargeBytes(32);
        context.chargeWork();
        for (size_t i = 0; i < 31; ++i) {
          if (bytes[index + i] != 0x00) {
            throw std::invalid_argument("ABI: noncanonical bool word");
          }
        }
        if (bytes[index + 31] > 0x01) {
          throw std::invalid_argument("ABI: noncanonical bool word");
        }
        bool result = (bytes[index + 31] == 0x01);
        index += 32;
        return result;
      }
    };

    template <> struct TypeDecoder<Bytes> {
      static Bytes decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
        const size_t bytesStart = readOffset(bytes, index, context);
        const size_t bytesLength = readSizeWord(bytes, bytesStart, context);
        const size_t dataStart = bytesStart + 32;
        requireRange(bytes, dataStart,
                     context.tailValidation == TailValidation::CompleteWord && bytesLength != 0
                       ? paddedDynamicBytes(bytesLength) : bytesLength);
        if (bytesLength == 0) requireLegacyEmptyPadding(bytes, dataStart, context);
        context.noteEnd(bytes, checkedSum(dataStart, decodedDynamicDataBytes(bytesLength, context)));
        context.chargeBytes(bytesLength);
        context.chargeCopiedWords(bytesLength);
        return Bytes(bytes.begin() + dataStart, bytes.begin() + dataStart + bytesLength);
      }
    };

    template<size_t N> struct TypeDecoder<FixedBytes<N>> {
      static_assert(N <= 32);

      static FixedBytes<N> decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
        requireRange(bytes, index, 32);
        context.chargeBytes(32);
        context.chargeWork();
        if constexpr (N < 32) {
          for (size_t i = N; i < 32; ++i) {
            if (bytes[index + i] != 0x00) {
              throw std::invalid_argument("ABI: noncanonical fixed-bytes word");
            }
          }
        }
        FixedBytes<N> result;
        std::ranges::copy(bytes.subspan(index, N), result.begin());
        index += 32;
        return result;
      }
    };

    template <> struct TypeDecoder<std::string> {
      static std::string decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
        const size_t bytesStart = readOffset(bytes, index, context);
        const size_t bytesLength = readSizeWord(bytes, bytesStart, context);
        const size_t dataStart = bytesStart + 32;
        requireRange(bytes, dataStart,
                     context.tailValidation == TailValidation::CompleteWord && bytesLength != 0
                       ? paddedDynamicBytes(bytesLength) : bytesLength);
        if (bytesLength == 0) requireLegacyEmptyPadding(bytes, dataStart, context);
        context.noteEnd(bytes, checkedSum(dataStart, decodedDynamicDataBytes(bytesLength, context)));
        context.chargeBytes(bytesLength);
        context.chargeCopiedWords(bytesLength);
        return std::string(bytes.begin() + dataStart, bytes.begin() + dataStart + bytesLength);
      }
    };

    // Specializations for int types (int8_t, int16_t, int24_t, ..., int256_t)
    // Takes advantage of requires to check if the type is a or int.
    template<typename T>
    requires std::is_same_v<T, int8_t> || std::is_same_v<T, int16_t> || std::is_same_v<T, int24_t> ||
      std::is_same_v<T, int32_t> || std::is_same_v<T, int40_t> || std::is_same_v<T, int48_t> ||
      std::is_same_v<T, int56_t> || std::is_same_v<T, int64_t> || std::is_same_v<T, int72_t> ||
      std::is_same_v<T, int80_t> || std::is_same_v<T, int88_t> || std::is_same_v<T, int96_t> ||
      std::is_same_v<T, int104_t> || std::is_same_v<T, int112_t> || std::is_same_v<T, int120_t> ||
      std::is_same_v<T, int128_t> || std::is_same_v<T, int136_t> || std::is_same_v<T, int144_t> ||
      std::is_same_v<T, int152_t> || std::is_same_v<T, int160_t> || std::is_same_v<T, int168_t> ||
      std::is_same_v<T, int176_t> || std::is_same_v<T, int184_t> || std::is_same_v<T, int192_t> ||
      std::is_same_v<T, int200_t> || std::is_same_v<T, int208_t> || std::is_same_v<T, int216_t> ||
      std::is_same_v<T, int224_t> || std::is_same_v<T, int232_t> || std::is_same_v<T, int240_t> ||
      std::is_same_v<T, int248_t> || std::is_same_v<T, int256_t>
    struct TypeDecoder<T> {
      static T decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
        context.chargeBytes(32);
        context.chargeWork();
        const int256_t value = decodeInt(bytes, index);
        if (context.signedDomainValidation) {
          // Native signed aliases have M-1 value bits; fixed Boost aliases
          // have M magnitude bits. Both advertise Solidity intM, whose
          // accepted values are [-2^(M-1), 2^(M-1)-1]. Validate before the
          // narrowing cast so the C++ representation cannot admit or wrap an
          // out-of-domain ABI word. Decoding up to the last legacy height stays as is.
          constexpr unsigned width = std::numeric_limits<T>::digits +
            (std::is_integral_v<T> ? 1 : 0);
          static_assert(width >= 8 && width <= 256 && width % 8 == 0);
          const int256_t limit = int256_t(1) << (width - 1);
          if (value < -limit || value >= limit)
            throw std::invalid_argument("ABI: noncanonical signed int word");
        }
        return static_cast<T>(value);
      }
    };

    // Specialization for uint types (uint8_t, uint16_t, uint24_t, ..., uint256_t)
    // Takes advantage of requires to check if the type is a or uint.
    template <typename T>
    requires std::is_same_v<T, uint8_t> || std::is_same_v<T, uint16_t> || std::is_same_v<T, uint24_t> ||
      std::is_same_v<T, uint32_t> || std::is_same_v<T, uint40_t> || std::is_same_v<T, uint48_t> ||
      std::is_same_v<T, uint56_t> || std::is_same_v<T, uint64_t> || std::is_same_v<T, uint72_t> ||
      std::is_same_v<T, uint80_t> || std::is_same_v<T, uint88_t> || std::is_same_v<T, uint96_t> ||
      std::is_same_v<T, uint104_t> || std::is_same_v<T, uint112_t> || std::is_same_v<T, uint120_t> ||
      std::is_same_v<T, uint128_t> || std::is_same_v<T, uint136_t> || std::is_same_v<T, uint144_t> ||
      std::is_same_v<T, uint152_t> || std::is_same_v<T, uint160_t> || std::is_same_v<T, uint168_t> ||
      std::is_same_v<T, uint176_t> || std::is_same_v<T, uint184_t> || std::is_same_v<T, uint192_t> ||
      std::is_same_v<T, uint200_t> || std::is_same_v<T, uint208_t> || std::is_same_v<T, uint216_t> ||
      std::is_same_v<T, uint224_t> || std::is_same_v<T, uint232_t> || std::is_same_v<T, uint240_t> ||
      std::is_same_v<T, uint248_t> || std::is_same_v<T, uint256_t>
    struct TypeDecoder<T> {
        static T decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
          context.chargeBytes(32);
          context.chargeWork();
          const uint256_t value = decodeUint(bytes, index);
          if constexpr (std::is_same_v<T, uint256_t>) {
            return value;
          } else {
            // Every uintN alias converts with a range check, at every height.
            // The error is always std::invalid_argument, like the other
            // noncanonical words. An EVM caller can read its text as return
            // data and branch on it, so heights up to lastLegacyHeight keep
            // the text of the conversion.
            if (context.signedDomainValidation && value > uint256_t(std::numeric_limits<T>::max()))
              throw std::invalid_argument("ABI: noncanonical uint word");
            try {
              return static_cast<T>(value);
            } catch (const std::exception& error) {
              throw std::invalid_argument(error.what());
            }
          }
        }
    };

    /**
     * Explicit enum-domain registration.
     *
     * A specialization declares the inclusive range of declared enumerator
     * values that the ABI decoder may materialize for an enum type. The
     * primary template is intentionally unregistered: it still enforces the
     * universal uint8 width rule (the ABI wire type of an enum is uint8, so
     * the high 248 bits must be zero) but it cannot invent a domain for a
     * type whose enumerators it cannot see.
     *
     * Range checks for enum arguments. They cover only the
     * enum types that occur inside the parameter list of a registered
     * contract entry point. The registered SnailTracer entry points that take
     * an enum are:
     *   - intersect(const Sphere&,   const Ray&)
     *   - intersect(const Triangle&, const Ray&)
     *   - radiance(const Ray&, const Sphere&,   const int256_t&)
     *   - radiance(const Ray&, const Triangle&, const int256_t&)
     * Sphere and Triangle carry SnailTracer::Material, so Material is the only
     * calldata enum argument type in the registered surface. Both Material
     * (0..2) and Primitive (0..1, returned by traceray) are registered in
     * templates/snailtracer.h.
     *
     * Every other enum declared in this tree:
     *   - OrderBook's OrderType/OrderSide/OrderField are NOT parameters of any
     *     OrderBook::registerMemberFunctions entry; orderbook.h registers only
     *     uint256_t/Address parameters. Those enums appear solely in return
     *     tuples and internal helpers, so they are outside the "registered
     *     enum argument type" rule above. If they are ever decoded they
     *     still get the universal uint8 width rule but no domain bound.
     *   - SnailTracerOptimized's Material/Primitive are not registered through
     *     registerContractMethods in this build.
     *   - Pebble::Rarity is not covered here.
     * Closing the OrderBook enums would require editing their declarations
     * as well, so this decoder does not claim
     * generic closure over enum types that are not registered enum argument
     * types. The primary template remains width-only for them.
     */
#define BDK_ABI_ENUM_DOMAIN_V1 1

    template <typename T> struct EnumDomain {
      static constexpr bool registered = false;
      static constexpr uint64_t maxValue = 0;
    };

    // Specialization for enum types. A canonical enum word is a zero-padded
    // uint8: any nonzero high 248 bits are rejected, and for a registered
    // enum any byte above the declared domain is rejected before static_cast.
    template <typename T> requires std::is_enum_v<T> struct TypeDecoder<T> {
      static T decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
        requireRange(bytes, index, 32);
        context.chargeBytes(32);
        context.chargeWork();
        for (size_t i = 0; i < 31; ++i) {
          if (bytes[index + i] != 0x00) {
            throw std::invalid_argument("ABI: noncanonical enum word");
          }
        }
        const uint8_t value = bytes[index + 31];
        if constexpr (EnumDomain<T>::registered) {
          if (value > EnumDomain<T>::maxValue) {
            throw std::invalid_argument("ABI: noncanonical enum word");
          }
        }
        index += 32;
        return static_cast<T>(value);
      }
    };

    // Forward declaration of TypeDecode<std::vector<T>> so TypeDecoder<std::tuple<Ts...>> can see it.
    template <typename T> requires isVectorV<T> struct TypeDecoder<T> {
      static T decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context);
    };

    // Explicit decoder dispatch leaves the historical encoder trait untouched.
    template <typename T, size_t N> struct TypeDecoder<std::array<T, N>> {
      static std::array<T, N> decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context);
    };

    template <typename T, size_t N>
    struct TypeDecoder<FixedArrayDetail::DynamicArray<T, N>> {
      static FixedArrayDetail::DynamicArray<T, N> decode(
        const View<Bytes>& bytes, uint64_t& index, DecodeContext& context);
    };

    // Decoder for the explicit Solidity T[N] representation.
    template <typename T, size_t N> struct TypeDecoder<FixedArray<T, N>> {
      static FixedArray<T, N> decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context);
    };

    // The historical encoder puts an ordinary array body inline but counts it
    // as one head word. A dynamic sibling pointer into that body is ambiguous.
    // Collect both directions before accepting a complete argument frame.
    struct SiblingLayout {
      std::vector<std::pair<size_t, size_t>> inlineArrays;
      std::vector<size_t> dynamicTargets;
      std::vector<size_t> dynamicArrayTargets;
      // Complete-word frames of the dynamic members, as for explicit array
      // elements: [root offset of the member's tail, furthest byte consumed).
      // Head-only static members have no frame. Empty for legacy decoding.
      std::vector<std::pair<size_t, size_t>> dynamicFrames;
      size_t minimumTail = 0;
      // Head bytes consumed so far beyond the static minimum of each member.
      // minimumTail counts an inline historical std::array (alone or inside a
      // static tuple) as one word, but its counted body is longer, so the
      // actual head ends later than minimumTail.
      size_t headGrowth = 0;
      // A dynamic member was read under complete-word validation; its target
      // must then also lie at or after the actual head end (validate).
      bool completeWordTargets = false;

      template<typename T> void before(const View<Bytes>& bytes, uint64_t index, DecodeContext& context) {
        if constexpr (isDynamic<T>()) {
          const size_t target = readSizeWord(bytes, index, context);
          if (context.tailValidation == TailValidation::CompleteWord && target < minimumTail)
            throw std::length_error("ABI dynamic tail overlaps tuple head");
          // The head consumed before this member is already known: reject a
          // target inside it before the member is decoded.
          if (context.tailValidation == TailValidation::CompleteWord) {
            if (target < checkedSum(minimumTail, headGrowth))
              throw std::length_error("ABI dynamic tail overlaps tuple head");
            completeWordTargets = true;
          }
          dynamicTargets.push_back(target);
          if constexpr (isDecodedArray<T>::value || isFixedArrayV<T> || FixedArrayDetail::isDynamicArray<T>::value)
            dynamicArrayTargets.push_back(target);
          if (context.tailValidation == TailValidation::CompleteWord)
            dynamicFrames.emplace_back(target, 0);
        }
      }
      // Called right after the member returned from decodeValue. Its decoder
      // read the same head word with readOffset and proved the target lies
      // within this view, and its completed frame end is still held at the
      // current depth until the next visit.
      template<typename T> void decoded(const View<Bytes>& bytes, const DecodeContext& context) {
        if constexpr (isDynamic<T>()) {
          if (context.tailValidation != TailValidation::CompleteWord) return;
          auto& frame = dynamicFrames.back();
          frame.first = checkedSum(context.rootOffset(bytes), frame.first);
          frame.second = std::max(frame.first, context.frameEnd[context.depth]);
        }
      }
      template<typename T> void after(size_t begin, uint64_t end) {
        if constexpr ((isDecodedArray<T>::value || isFixedArrayV<T>) && !isDynamic<T>())
          inlineArrays.emplace_back(begin, static_cast<size_t>(end));
        // Bookkeeping only: no charge, no exception. Positions never decrease
        // and are bounded by the view, so the growth is bounded by the payload.
        if constexpr (!isDynamic<T>()) {
          const size_t consumed = static_cast<size_t>(end) - begin;
          if (consumed > minimumHeadBytes<T>()) headGrowth += consumed - minimumHeadBytes<T>();
        }
      }
      void validate(size_t headEnd) {
        for (const size_t target : dynamicArrayTargets)
          if (target < headEnd)
            throw std::length_error("ABI array tail overlaps argument head");
        for (const auto& [begin, end] : inlineArrays)
          for (const size_t target : dynamicTargets)
            if (begin <= target && target < end)
              throw std::length_error("ABI dynamic sibling overlaps inline array");
        rejectSiblingFrameOverlap(dynamicFrames);
        // Complete-word decoding: no dynamic tail may begin inside the actual
        // head, including inline array bodies and static or offset words that
        // follow the member. Decoding up to the last legacy height is unchanged.
        if (completeWordTargets)
          for (const size_t target : dynamicTargets)
            if (target < headEnd)
              throw std::length_error("ABI dynamic tail overlaps tuple head");
      }
    };

    /**
     * Decode a packed std::tuple<Args...> individually.
     * Takes advantage of std::tuple_element and template recursion to parse all items within the given tuple.
     * @tparam TupleLike The std::tuple<Args...> structure.
     * @tparam I The current tuple index.
     * @param bytes The data string to decode.
     * @param index The point on the encoded string to start decoding.
     * @param ret The tuple object to "return". Needs to be a reference and created outside the function due to recursion.
     */
    template<typename TupleLike, size_t I = 0> void decodeTuple(const View<Bytes>& bytes, uint64_t& index, TupleLike& ret, DecodeContext& context, SiblingLayout& layout) {
      if constexpr (I < std::tuple_size_v<TupleLike>) {
        using SelectedType = typename std::tuple_element<I, TupleLike>::type;
        const size_t begin = static_cast<size_t>(index);
        layout.before<SelectedType>(bytes, index, context);
        std::get<I>(ret) = decodeValue<SelectedType>(bytes, index, context);
        layout.decoded<SelectedType>(bytes, context);
        layout.after<SelectedType>(begin, index);
        decodeTuple<TupleLike, I + 1>(bytes, index, ret, context, layout);
      }
    }

    // Specialization for std::tuple<Ts...>
    template <typename T> requires isTuple<T>::value struct TypeDecoder<T> {
      static T decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
        context.checkFrame(bytes);
        T ret;
        SiblingLayout layout;
        layout.minimumTail = tupleMinimumHeadBytes<T>(
          std::make_index_sequence<std::tuple_size_v<T>>{});
        if constexpr (isTupleOfDynamicTypes<T>::value) {
          const size_t offset = readOffset(bytes, index, context);
          uint64_t newIndex = 0;
          auto view = bytes.subspan(offset);
          decodeTuple<T>(view, newIndex, ret, context, layout);
          layout.validate(static_cast<size_t>(newIndex));
          return ret;
        }
        requireRange(bytes, index, minimumHeadBytes<T>());
        decodeTuple<T>(bytes, index, ret, context, layout);
        layout.validate(static_cast<size_t>(index));
        return ret;
      }
    };

    /// Specialization for std::vector<T>
    template <typename T> requires isVectorV<T> T TypeDecoder<T>::decode(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
      context.checkFrame(bytes);
      using ElementType = vectorElementTypeT<T>;
      const size_t arrayStart = readOffset(bytes, index, context);
      const size_t arrayLength = readSizeWord(bytes, arrayStart, context);
      const size_t elementBase = arrayStart + 32;
      requireRange(bytes, elementBase, 0);
      uint64_t newIndex = 0;
      auto view = bytes.subspan(elementBase);
      requireRange(view, 0, checkedProduct(arrayLength, minimumHeadBytes<ElementType>()));
      // The offset head was proven above, so at most one frame per head word.
      SiblingElementFrames frames(context, isDynamic<ElementType>() ? arrayLength : 0);
      if constexpr (isDynamic<ElementType>()) {
        // Each dynamic element head word is an offset into this vector's element
        // frame. Reject offsets that are unaligned or that point inside the
        // complete element head before decoding or copying any element.
        const size_t offsetHead = checkedProduct(arrayLength, 32);
        for (size_t i = 0; i < arrayLength; ++i) {
          const size_t tail = readSizeWord(view, checkedProduct(i, 32), context);
          if (tail % 32 != 0 || tail < offsetHead)
            throw std::length_error("ABI vector element offset overlaps head or is unaligned");
          const size_t minimumTail = [] {
            if constexpr (isFixedArrayV<ElementType>) {
              if constexpr (fixedArrayExtent<ElementType>::value == 0) return size_t(0);
            }
            return size_t(32);
          }();
          requireRange(view, tail, minimumTail);
          frames.recordStart(context, view, tail);
        }
      }
      // Check the lower bound on work before constructing even an empty element.
      context.checkVisits(arrayLength);
      DecodeContext::requireCharge(context.work, arrayLength, context.workLimit);
      context.chargeBytes(checkedProduct(arrayLength, 32));
      std::vector<ElementType> retVector;
      if (arrayLength > retVector.max_size()) throw std::length_error("ABI vector too large");
      for (size_t i = 0; i < arrayLength; ++i) {
        // A dynamic element's decoder reads head word i, the offset recorded
        // for frame i above, through the running cursor.
        retVector.emplace_back(decodeValue<ElementType>(view, newIndex, context));
        if constexpr (isDynamic<ElementType>()) frames.recordEnd(context, i);
      }
      if constexpr (isDynamic<ElementType>()) frames.rejectOverlap();
      return retVector;
    };

    /// Specialization for std::array<T,N>
    template <typename ElementType, size_t N>
    std::array<ElementType, N> TypeDecoder<std::array<ElementType, N>>::decode(
        const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
      context.checkFrame(bytes);
      size_t arrayStart;
      if constexpr (isDynamic<std::array<ElementType, N>>())
        arrayStart = readOffset(bytes, index, context);
      else {
        requireRange(bytes, index, 0);
        arrayStart = static_cast<size_t>(index);
      }
      if (arrayStart % 32 != 0 ||
          (isDynamic<std::array<ElementType, N>>() && arrayStart < 32))
        throw std::length_error("ABI array body is unaligned or overlaps its head");
      const size_t arrayLength = readSizeWord(bytes, arrayStart, context);
      if (arrayLength != N) throw std::length_error("Array length does not match the expected size");
      const size_t elementBase = arrayStart + 32;
      uint64_t newIndex = 0;
      auto view = bytes.subspan(elementBase);
      const size_t minimumElements = checkedProduct(N, minimumHeadBytes<ElementType>());
      requireRange(view, 0, minimumElements);
      context.checkVisits(N);
      DecodeContext::requireCharge(context.work, N, context.workLimit);
      SiblingElementFrames frames(context, isDynamic<ElementType>() ? N : 0);
      if constexpr (isDynamic<ElementType>()) {
        const size_t offsetHead = checkedProduct(N, 32);
        for (size_t i = 0; i < N; ++i) {
          const size_t tail = readSizeWord(view, checkedProduct(i, 32), context);
          if (tail % 32 != 0 || tail < offsetHead)
            throw std::length_error("ABI array element offset overlaps head or is unaligned");
          requireRange(view, tail, 32);
          frames.recordStart(context, view, tail);
        }
      }
      context.chargeBytes(checkedProduct(N, 32));
      std::array<ElementType, N> retArray{};
      LegacyArrayDecodeScope legacyArrayScope(context);
      for (size_t i = 0; i < N; ++i) {
        retArray[i] = decodeValue<ElementType>(view, newIndex, context);
        if constexpr (isDynamic<ElementType>()) frames.recordEnd(context, i);
      }
      if constexpr (isDynamic<ElementType>()) frames.rejectOverlap();
      if constexpr (!isDynamic<std::array<ElementType, N>>()) {
        const size_t frameBegin = context.rootOffset(bytes);
        const size_t reached = context.currentEnd() - frameBegin;
        const size_t used = std::max(checkedSum(elementBase, static_cast<size_t>(newIndex)), reached) - arrayStart;
        const size_t bodyBytes = checkedProduct(checkedSum(used, 31) / 32, 32);
        requireRange(bytes, arrayStart, bodyBytes);
        index = arrayStart + bodyBytes;
      }
      return retArray;
    };

    // Validate the declared legacy extent before decoding or constructing any
    // element, then consume its dynamic-array body inside FixedArray.
    template <typename T, size_t N>
    FixedArrayDetail::DynamicArray<T, N>
    TypeDecoder<FixedArrayDetail::DynamicArray<T, N>>::decode(
        const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
      context.checkFrame(bytes);
      const size_t start = readOffset(bytes, index, context);
      if (start % 32 != 0 || start < 32)
        throw std::length_error("ABI array body is unaligned or overlaps its head");
      const size_t count = readSizeWord(bytes, start, context);
      if (count != N) throw std::length_error("Array length does not match the expected size");
      auto view = bytes.subspan(checkedSum(start, 32));
      requireRange(view, 0, checkedProduct(N, minimumHeadBytes<T>()));
      SiblingElementFrames frames(context, isDynamic<T>() ? N : 0);
      if constexpr (isDynamic<T>()) {
        const size_t head = checkedProduct(N, 32);
        for (size_t i = 0; i < N; ++i) {
          const size_t tail = readSizeWord(view, checkedProduct(i, 32), context);
          if (tail % 32 != 0 || tail < head)
            throw std::length_error("ABI array element offset overlaps head or is unaligned");
          const size_t minimumTail = [] {
            if constexpr (isFixedArrayV<T>) return checkedProduct(fixedArrayExtent<T>::value, 32);
            else return size_t(32);
          }();
          requireRange(view, tail, minimumTail);
          frames.recordStart(context, view, tail);
        }
      }
      context.checkVisits(N);
      DecodeContext::requireCharge(context.work, N, context.workLimit);
      context.chargeBytes(checkedProduct(N, 32));
      FixedArrayDetail::DynamicArray<T, N> result;
      uint64_t elementIndex = 0;
      LegacyArrayDecodeScope legacyArrayScope(context);
      for (size_t i = 0; i < N; ++i) {
        result.values[i] = decodeValue<T>(view, elementIndex, context);
        if constexpr (isDynamic<T>()) frames.recordEnd(context, i);
      }
      if constexpr (isDynamic<T>()) frames.rejectOverlap();
      return result;
    }

    /// Decoder for the explicit Solidity T[N] representation.
    template <typename ElementType, size_t N>
    FixedArray<ElementType, N> TypeDecoder<FixedArray<ElementType, N>>::decode(
        const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
      context.checkFrame(bytes);
      ExplicitFixedArrayDecodeScope explicitArrayScope(context);
      using Element = FixedArrayDetail::CanonicalElement<std::remove_cvref_t<ElementType>>;
      using Canonical = typename Element::Type;
      FixedArray<ElementType, N> ret;
      if constexpr (isDynamic<FixedArray<ElementType, N>>()) {
        const size_t arrayStart = readOffset(bytes, index, context);
        if (arrayStart % 32 != 0 || arrayStart < 32)
          throw std::length_error("ABI fixed array body is unaligned or overlaps its head");
        const size_t offsetHead = checkedProduct(N, 32);
        requireRange(bytes, arrayStart, offsetHead);
        auto view = bytes.subspan(arrayStart);
        SiblingElementFrames frames(context, N);
        for (size_t i = 0; i < N; ++i) {
          const size_t tail = readSizeWord(view, checkedProduct(i, 32), context);
          if (tail % 32 != 0 || tail < offsetHead)
            throw std::length_error("ABI fixed array element offset overlaps head or is unaligned");
          // A dynamic fixed array of extent zero has an empty body. Its
          // validated offset may coincide with the frame end or another tail.
          const size_t minimumTail = [] {
            if constexpr (isFixedArrayV<Canonical>)
              return checkedProduct(fixedArrayExtent<Canonical>::value, 32);
            else return size_t(32);
          }();
          requireRange(view, tail, minimumTail);
          frames.recordStart(context, view, tail);
        }
        context.checkVisits(N);
        DecodeContext::requireCharge(context.work, N, context.workLimit);
        context.chargeBytes(offsetHead);
        // The body is an N-word head of offsets relative to the body start.
        // Consume each head word so the element decoder follows that element's
        // own validated relative offset; the element body itself is not a
        // pointer word. This also supports non-sequential tail order.
        for (size_t i = 0; i < N; ++i) {
          uint64_t elementIndex = checkedProduct(i, 32);
          ret.values[i] = Element::restore(decodeValue<Canonical>(view, elementIndex, context));
          frames.recordEnd(context, i);
        }
        frames.rejectOverlap();
      } else {
        requireRange(bytes, index, minimumHeadBytes<FixedArray<ElementType, N>>());
        context.checkVisits(N);
        DecodeContext::requireCharge(context.work, N, context.workLimit);
        context.chargeBytes(checkedProduct(N, 32));
        uint64_t newIndex = index;
        for (size_t i = 0; i < N; ++i)
          ret.values[i] = Element::restore(decodeValue<Canonical>(bytes, newIndex, context));
        index = newIndex;
      }
      return ret;
    };

    template<typename T>
    T decodeValue(const View<Bytes>& bytes, uint64_t& index, DecodeContext& context) {
      context.checkFrame(bytes);
      DecodeVisit visit(context);
      T result = TypeDecoder<T>::decode(bytes, index, context);
      if (index <= bytes.size()) context.noteEnd(bytes, static_cast<size_t>(index));
      return result;
    }
    ///@endcond

    /// Specialization of decodeTupleHelper() for when tuple index is the last one
    template<std::size_t Index = 0, typename... Args>
    requires (Index == sizeof...(Args))
    void decodeTupleHelper(const View<Bytes>&, const uint64_t&, std::tuple<Args...>&, DecodeContext&, SiblingLayout&) {
      // End of recursion, do nothing
    }

    /**
     * Recursive helper function to decode each element of the tuple.
     * @tparam Index The current index in the tuple.
     * @tparam Args Tuple types.
     * @param encodedData The encoded data.
     * @param index The current position in the encoded data.
     * @param tuple The tuple to hold the decoded values.
     */
    template<std::size_t Index = 0, typename... Args>
    requires (Index < sizeof...(Args))
    void decodeTupleHelper(const View<Bytes>& encodedData, uint64_t& index, std::tuple<Args...>& tuple, DecodeContext& context, SiblingLayout& layout) {
      // TODO: Technically, we could pass std::get<Index>(tuple) as a reference to decode<>().
      // But, it is worth to reduce code readability for a few nanoseconds? Need to benchmark.
      using SelectedType = std::tuple_element_t<Index, std::tuple<Args...>>;
      const size_t begin = static_cast<size_t>(index);
      layout.before<SelectedType>(encodedData, index, context);
      std::get<Index>(tuple) = decodeValue<SelectedType>(encodedData, index, context);
      layout.decoded<SelectedType>(encodedData, context);
      layout.after<SelectedType>(begin, index);
      decodeTupleHelper<Index + 1, Args...>(encodedData, index, tuple, context, layout);
    }

    /**
     * The main decode function. Default decoding also reads historical native
     * storage values, whose signed Boost aliases may use their wider C++
     * magnitude domain. Height-aware external decoding enables the public
     * ABI intM range check separately.
     * @tparam Args Any supported ABI type.
     * @param encodedData The full encoded data string to decode.
     * @param index The point on the encoded string to start decoding. Defaults to start of string (0).
     * @return A tuple with the decoded data, or an empty tuple if there's no arguments to decode.
     */
    template<typename... Args>
    inline std::tuple<Args...> decodeData(const View<Bytes>& encodedData, uint64_t index = 0,
                                          TailValidation validation = TailValidation::CompleteWord,
                                          bool signedDomainValidation = false) {
      requireRange(encodedData, index, 0);
      DecodeContext context(encodedData, validation);
      context.signedDomainValidation = signedDomainValidation;
      if constexpr (sizeof...(Args) == 0) {
        return std::tuple<>();
      } else {
        std::tuple<Args...> ret;
        SiblingLayout layout;
        layout.minimumTail = checkedSum(static_cast<size_t>(index),
          tupleMinimumHeadBytes<std::tuple<Args...>>(
            std::make_index_sequence<sizeof...(Args)>{}));
        decodeTupleHelper<0, Args...>(encodedData, index, ret, context, layout);
        layout.validate(static_cast<size_t>(index));
        return ret;
      }
    }

    template<typename... Args>
    inline std::tuple<Args...> decodeDataAtHeight(const View<Bytes>& encodedData, int64_t height,
                                                  uint64_t index = 0) {
      const auto validation = height > ContractActivation::lastLegacyHeight
        ? TailValidation::CompleteWord : TailValidation::Legacy;
      return decodeData<Args...>(encodedData, index, validation,
        height > ContractActivation::lastLegacyHeight);
    }

    std::string decodeError(View<Bytes> data);

    /// Specialization for tuples without args.
    template<typename T> struct decodeDataAsTuple {
      /// Decode the tuple.
      static T decode(const View<Bytes>&) {
        static_assert(always_false<T>(), "Can't use decodeDataAsTuple with a non-tuple type");
      }
    };

    /// Specialization for tuples with args.
    template<typename... Args> struct decodeDataAsTuple<std::tuple<Args...>> {
      /// Decode the tuple.
      static std::tuple<Args...> decode(const View<Bytes>& encodedData) {
        if constexpr (sizeof...(Args) == 0) {
          throw std::invalid_argument("Can't decode empty tuple");
        } else {
          return decodeData<Args...>(encodedData);
        }
      }
    };
  };  // namespace Decoder
}; // namespace ABI

#endif // ABI_H
