#include "blocktag.h"
#include "error.h"

/**
 * Helper type for std::visit.
 * See https://en.cppreference.com/w/cpp/utility/variant/visit
*/
template<class... Ts>
struct Overloaded : Ts... { using Ts::operator()...; };


/// Explicit deduction guide
template<class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;


namespace jsonrpc {

bool BlockTagOrNumber::isLatest(const uint64_t latestHeight) const {
  return number(latestHeight) == latestHeight;
}

std::optional<uint64_t> BlockTagOrNumber::simulationNumber() const {
  if (const auto* number = std::get_if<uint64_t>(&tagOrNumber_)) return *number;
  if (std::get<BlockTag>(tagOrNumber_) == BlockTag::LATEST) return std::nullopt;
  throw Error(-32602, "Only latest or current State height is supported");
}

uint64_t BlockTagOrNumber::number(const uint64_t latestHeight) const {
  return std::visit(Overloaded{
    [](uint64_t number) { return number; },
    [latestHeight](BlockTag tag) {
      if (tag == BlockTag::LATEST) return latestHeight;
      if (tag == BlockTag::EARLIEST) return uint64_t(0);
      throw Error(-32601, "Pending block not supported for operation");
    }
  }, tagOrNumber_);
}

BlockTag Parser<BlockTag>::operator()(const json& data) const {
  if (!data.is_string())
    throw Error::invalidType("string", data.type_name());

  auto value = data.get<std::string>();

  if (value == "latest")
    return BlockTag::LATEST;

  if (value == "earliest")
    return BlockTag::EARLIEST;

  if (value == "pending")
    return BlockTag::PENDING;

  throw Error::invalidFormat(value);
}

BlockTagOrNumber Parser<BlockTagOrNumber>::operator()(const json& data) const {
  // The named tags are the only valid nonnumeric alternatives. Do not retry a
  // rejected quantity as a tag: that would replace its invalid-params error
  // with the generic invalid-format error from Parser<BlockTag>.
  if (data.is_string()) {
    const auto& value = data.get_ref<const std::string&>();
    if (value == "latest" || value == "earliest" || value == "pending")
      return BlockTagOrNumber(std::variant<uint64_t, BlockTag>{Parser<BlockTag>{}(data)});
  }
  return BlockTagOrNumber(std::variant<uint64_t, BlockTag>{Parser<uint64_t>{}(data)});
}

} // namespace jsonrpc
