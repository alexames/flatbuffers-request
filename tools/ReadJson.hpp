#pragma once
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "fbrequest/Error.hpp"
#include "fbrequest/Inspect.hpp"
#include "flatbuffers/util.h"

namespace fbrequest::cli {
// Writes read results as compact JSON. Tables list stored fields in
// declaration order. The caller discards the text after a failure.
class ReadJson {
 public:
  // `limit` caps the bytes of text(), which shared subtrees can multiply.
  explicit ReadJson(size_t limit) : limit_(limit) {}

  [[nodiscard]] const std::string& text() const { return out_; }

  std::expected<void, Error> append(std::string_view text) {
    if (text.size() > limit_ - out_.size())
      return std::unexpected(
          Error{ErrorCode::ResourceLimit, "JSON exceeds byte limit"});
    out_ += text;
    return {};
  }

  // `type` is the declared type of the value. It selects float precision.
  std::expected<void, Error> append(const ReadResult& result,
                                    reflection::BaseType type) {
    return std::visit([&](const auto& value) { return write(value, type); },
                      result.value);
  }

 private:
  using Status = std::expected<void, Error>;

  Status write(std::monostate, reflection::BaseType) { return append("null"); }
  Status write(bool value, reflection::BaseType) {
    return append(value ? "true" : "false");
  }
  Status write(int64_t value, reflection::BaseType) {
    return append(std::to_string(value));
  }
  Status write(uint64_t value, reflection::BaseType) {
    return append(std::to_string(value));
  }

  Status write(double value, reflection::BaseType type) {
    if (std::isnan(value)) return append("\"nan\"");
    if (std::isinf(value)) return append(value < 0 ? "\"-inf\"" : "\"inf\"");
    char buffer[64];
    auto* const last = buffer + sizeof(buffer);
    const auto end =
        type == reflection::Float
            ? std::to_chars(buffer, last, static_cast<float>(value),
                            std::chars_format::general)
            : std::to_chars(buffer, last, value, std::chars_format::general);
    return append(std::string_view(buffer, end.ptr));
  }

  Status write(std::string_view value, reflection::BaseType) {
    // Escaping never shortens a string, so refuse a long one before copying.
    if (value.size() > limit_ - out_.size()) return append(value);
    std::string escaped;
    if (!flatbuffers::EscapeString(value.data(), value.size(), &escaped, false,
                                   false))
      return std::unexpected(
          Error{ErrorCode::InvalidValue, "cannot represent string as JSON"});
    return append(escaped);
  }

  Status write(const Sequence& sequence, reflection::BaseType) {
    if (auto status = append("["); !status) return status;
    for (uint64_t i = 0; i < sequence.size; ++i) {
      if (i)
        if (auto status = append(","); !status) return status;
      if (auto status = append(sequence.get(i), sequence.elementType());
          !status)
        return status;
    }
    return append("]");
  }

  Status write(const Object& object, reflection::BaseType) {
    const auto& fields = *object.definition->fields();
    std::vector<const reflection::Field*> ordered(fields.begin(), fields.end());
    std::ranges::sort(ordered, {}, &reflection::Field::offset);
    if (auto status = append("{"); !status) return status;
    bool first = true;
    for (const auto* field : ordered) {
      const auto kind = field->type()->base_type();
      const auto element = field->type()->element();
      // The union that follows writes its own discriminators.
      if (kind == reflection::UType || element == reflection::UType) continue;
      const auto result = object.get(*field);
      if (!result) return std::unexpected(result.error());
      if (!result->stored) continue;
      if (!first)
        if (auto status = append(","); !status) return status;
      first = false;
      if (kind == reflection::Union || element == reflection::Union)
        if (auto status = writeMembers(*field, *result); !status) return status;
      if (auto status = append(quoted(field->name()->string_view(), ":"));
          !status)
        return status;
      if (auto status = append(*result, kind); !status) return status;
    }
    return append("}");
  }

  Status writeMembers(const reflection::Field& field,
                      const ReadResult& result) {
    auto key = field.name()->str() + flatbuffers::UnionTypeFieldSuffix();
    if (auto status = append(quoted(key, ":")); !status) return status;
    const auto* sequence = std::get_if<Sequence>(&result.value);
    if (!sequence)
      return append(quoted(result.activeMember->name()->string_view(), ","));
    if (auto status = append("["); !status) return status;
    for (uint64_t i = 0; i < sequence->size; ++i) {
      const auto item = sequence->get(i);
      if (auto status = append(quoted(item.activeMember->name()->string_view(),
                                      i + 1 < sequence->size ? "," : ""));
          !status)
        return status;
    }
    return append("],");
  }

  // Schema names are identifiers and need no escaping.
  static std::string quoted(std::string_view name, std::string_view suffix) {
    std::string result = "\"";
    result += name;
    result += '"';
    result += suffix;
    return result;
  }

  size_t limit_;
  std::string out_;
};
}  // namespace fbrequest::cli
