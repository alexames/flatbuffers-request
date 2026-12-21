#pragma once
#include <algorithm>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fbrequest/Error.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest {
// Owns the spelling and offsets. The schema must outlive this path. Numeric
// offsets compare only within the same schema instance.
class Path {
 public:
  [[nodiscard]] const reflection::Schema& schema() const { return *schema_; }
  [[nodiscard]] const reflection::Field& field() const { return *field_; }
  [[nodiscard]] const reflection::Object* object() const { return object_; }
  [[nodiscard]] bool insideStruct() const { return insideStruct_; }
  [[nodiscard]] bool isElement() const { return element_; }
  [[nodiscard]] reflection::BaseType type() const {
    const auto* t = field_->type();
    return element_ ? t->element() : t->base_type();
  }
  // A selector at the endpoint (u.A or us[0].A). type() continues to
  // describe the declared union. The descriptor borrows the schema.
  [[nodiscard]] const reflection::EnumVal* selectedMember() const {
    return selected_;
  }
  [[nodiscard]] std::string_view text() const& { return text_; }
  std::string_view text() const&& = delete;
  [[nodiscard]] std::span<const uint32_t> offsets() const& { return offsets_; }
  std::span<const uint32_t> offsets() const&& = delete;
  [[nodiscard]] bool operator==(const Path& other) const {
    return schema_ == other.schema_ && offsets_ == other.offsets_;
  }
  [[nodiscard]] bool isDescendantOf(const Path& parent) const {
    return schema_ == parent.schema_ && offsets_.size() > parent.offsets_.size()
           && std::equal(parent.offsets_.begin(), parent.offsets_.end(),
                         offsets_.begin());
  }
  [[nodiscard]] std::optional<Path> append(std::string_view relative) const;

 private:
  friend std::expected<Path, Error> resolvePathChecked(
      const reflection::Schema&, std::string_view);
  friend std::optional<Path> resolvePath(const reflection::Schema&,
                                         std::string_view);
  // One resolution pass. Without diagnose, a failure carries only its code
  // and allocates nothing.
  static std::expected<Path, Error> resolve(const reflection::Schema& schema,
                                            std::string_view text,
                                            bool diagnose);
  Path() = default;
  const reflection::Schema* schema_{};
  const reflection::Field* field_{};
  const reflection::Object* object_{};
  const reflection::EnumVal* selected_{};
  bool element_{};
  bool insideStruct_{};
  std::string text_;
  std::vector<uint32_t> offsets_;
};
// Includes the failing segment in Error::path and its starting byte in
// position.
[[nodiscard]] std::expected<Path, Error> resolvePathChecked(
    const reflection::Schema& schema, std::string_view text);
[[nodiscard]] std::optional<Path> resolvePath(const reflection::Schema& schema,
                                              std::string_view text);
}  // namespace fbrequest
