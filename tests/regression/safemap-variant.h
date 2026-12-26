#pragma once
#include "contract/variables/safeunorderedmap.h"
// Test-only selection of the current production map.
namespace AliasVariant {
inline constexpr const char* name = "current-map";
template<typename Key,typename T> using SafeUnorderedMap = ::SafeUnorderedMap<Key,T>;
}
