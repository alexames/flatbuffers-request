#pragma once
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "fbrequest/Error.hpp"
#include "fbrequest/Inspect.hpp"
#include "flatbuffers/util.h"

namespace fbrequest::cli {
// Writes read results as compact JSON. Tables list stored fields in ID
// order. The caller discards the text after a failure.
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

  // Write a complete result, naming the active member of a union or of each
  // element in a vector of unions.
  std::expected<void, Error> appendResult(const ReadResult& result,
                                          reflection::BaseType type) {
    if (auto status = append(result.stored ? "{\"stored\":true,\"value\":"
                                           : "{\"stored\":false,\"value\":");
        !status)
      return status;
    if (auto status = append(result, type); !status) return status;
    const auto* sequence = std::get_if<Sequence>(&result.value);
    const auto members =
        sequence && sequence->type().element() == reflection::Union;
    if (result.activeMember || members) {
      if (auto status =
              append(members ? ",\"activeMembers\":" : ",\"activeMember\":");
          !status)
        return status;
      if (auto status = writeMembers(result); !status) return status;
    }
    return append("}");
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
      if (auto status = append(sequence.get(i), sequence.type().element());
          !status)
        return status;
    }
    return append("]");
  }

  Status write(const Object& object, reflection::BaseType) {
    const auto& fields = *object.definition->fields();
    if (auto status = append("{"); !status) return status;
    bool first = true;
    for (const auto index : fieldOrder(*object.definition)) {
      const auto result = object.getField(index);
      if (!result.stored) continue;
      const auto* field = fields.Get(index);
      const auto kind = field->type()->base_type();
      const auto name = field->name()->string_view();
      if (!first)
        if (auto status = append(","); !status) return status;
      first = false;
      if (kind == reflection::Union
          || field->type()->element() == reflection::Union) {
        const auto key =
            std::string(name) + flatbuffers::UnionTypeFieldSuffix();
        if (auto status = append(quoted(key) + ":"); !status) return status;
        if (auto status = writeMembers(result); !status) return status;
        if (auto status = append(","); !status) return status;
      }
      if (auto status = append(quoted(name) + ":"); !status) return status;
      if (auto status = append(result, kind); !status) return status;
    }
    return append("}");
  }

  // Sorting for every object would dominate the work on a wide type. Leaves
  // out discriminators, which are written by name with their union.
  const std::vector<uint32_t>& fieldOrder(const reflection::Object& type) {
    const auto [entry, added] = orders_.try_emplace(&type);
    auto& order = entry->second;
    if (added) {
      const auto& fields = *type.fields();
      for (uint32_t i = 0; i < fields.size(); ++i)
        if (fields.Get(i)->type()->base_type() != reflection::UType
            && fields.Get(i)->type()->element() != reflection::UType)
          order.push_back(i);
      std::ranges::sort(order, {},
                        [&](uint32_t i) { return fields.Get(i)->offset(); });
    }
    return order;
  }

  Status writeMembers(const ReadResult& result) {
    const auto name = [](const ReadResult& item) {
      return quoted(item.activeMember ? item.activeMember->name()->string_view()
                                      : std::string_view("NONE"));
    };
    const auto* sequence = std::get_if<Sequence>(&result.value);
    if (!sequence) return append(name(result));
    if (auto status = append("["); !status) return status;
    for (uint64_t i = 0; i < sequence->size; ++i) {
      if (i)
        if (auto status = append(","); !status) return status;
      if (auto status = append(name(sequence->get(i))); !status) return status;
    }
    return append("]");
  }

  // Schema names are identifiers and need no escaping.
  static std::string quoted(std::string_view name) {
    return '"' + std::string(name) + '"';
  }

  size_t limit_;
  std::string out_;
  std::unordered_map<const reflection::Object*, std::vector<uint32_t>> orders_;
};
}  // namespace fbrequest::cli
