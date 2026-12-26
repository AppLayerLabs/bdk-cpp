#ifndef BDK_NATIVEIDENTITY_H
#define BDK_NATIVEIDENTITY_H

#include <array>
#include <string_view>
#include <tuple>
#include <type_traits>

// Names below are historical storage and wire identities, independent of C++
// spelling, RTTI, demangler availability and compiler version. A source rename
// changes the type in its specialization, never the literal identity. No new
// alias, selector, snapshot format or contract data member is introduced.
class ERC20;
class ERC20Wrapper;
class NativeWrapper;
class SimpleContract;
class DEXV2Pair;
class DEXV2Factory;
class DEXV2Router02;
class ERC721;
class ThrowTestA;
class ThrowTestB;
class ThrowTestC;
class ERC721Test;
class TestThrowVars;
class RandomnessTest;
class SnailTracer;
class SnailTracerOptimized;
class OrderBook;
class ERC20Mintable;
class Ownable;
class ERC721URIStorage;
class SystemContract;
class IERC721Receiver;
class Pebble;

namespace NativeIdentity {
  // External native types can specialize this before their first use. Utility
  // and test types without metadata retain Utils' diagnostic RTTI naming.
  template<class T> struct Definition {};

  template<> struct Definition<ERC20> { static constexpr std::string_view name = "ERC20"; };
  template<> struct Definition<ERC20Wrapper> { static constexpr std::string_view name = "ERC20Wrapper"; };
  template<> struct Definition<NativeWrapper> { static constexpr std::string_view name = "NativeWrapper"; };
  template<> struct Definition<SimpleContract> { static constexpr std::string_view name = "SimpleContract"; };
  template<> struct Definition<DEXV2Pair> { static constexpr std::string_view name = "DEXV2Pair"; };
  template<> struct Definition<DEXV2Factory> { static constexpr std::string_view name = "DEXV2Factory"; };
  template<> struct Definition<DEXV2Router02> { static constexpr std::string_view name = "DEXV2Router02"; };
  template<> struct Definition<ERC721> { static constexpr std::string_view name = "ERC721"; };
  template<> struct Definition<ThrowTestA> { static constexpr std::string_view name = "ThrowTestA"; };
  template<> struct Definition<ThrowTestB> { static constexpr std::string_view name = "ThrowTestB"; };
  template<> struct Definition<ThrowTestC> { static constexpr std::string_view name = "ThrowTestC"; };
  template<> struct Definition<ERC721Test> { static constexpr std::string_view name = "ERC721Test"; };
  template<> struct Definition<TestThrowVars> { static constexpr std::string_view name = "TestThrowVars"; };
  template<> struct Definition<RandomnessTest> { static constexpr std::string_view name = "RandomnessTest"; };
  template<> struct Definition<SnailTracer> { static constexpr std::string_view name = "SnailTracer"; };
  template<> struct Definition<SnailTracerOptimized> { static constexpr std::string_view name = "SnailTracerOptimized"; };
  template<> struct Definition<OrderBook> { static constexpr std::string_view name = "OrderBook"; };
  template<> struct Definition<ERC20Mintable> { static constexpr std::string_view name = "ERC20Mintable"; };
  template<> struct Definition<Ownable> { static constexpr std::string_view name = "Ownable"; };
  template<> struct Definition<ERC721URIStorage> { static constexpr std::string_view name = "ERC721URIStorage"; };
  template<> struct Definition<SystemContract> { static constexpr std::string_view name = "SystemContract"; };
  template<> struct Definition<IERC721Receiver> { static constexpr std::string_view name = "IERC721Receiver"; };
  template<> struct Definition<Pebble> { static constexpr std::string_view name = "Pebble"; };

  template<class T> concept Defined = requires {
    std::string_view(Definition<std::remove_cvref_t<T>>::name);
  };

  // A persisted name must identify exactly one type. A missing definition or
  // duplicate name must not silently fall back to compiler-derived identity.
  template<class... Types> consteval bool validRegistry(const std::tuple<Types...>*) {
    if constexpr (!(Defined<Types> && ...)) {
      return false;
    } else {
      constexpr std::array<std::string_view, sizeof...(Types)> names{
        Definition<Types>::name...
      };
      for (std::size_t i = 0; i < names.size(); ++i) {
        if (names[i].empty()) return false;
        for (std::size_t j = 0; j < i; ++j)
          if (names[i] == names[j]) return false;
      }
      return true;
    }
  }
}
#endif // BDK_NATIVEIDENTITY_H
