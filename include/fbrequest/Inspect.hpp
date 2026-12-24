#pragma once
#include <cstdint>
#include <expected>
#include <ranges>
#include <span>
#include <string_view>
#include <variant>

#include "fbrequest/Error.hpp"
#include "fbrequest/Path.hpp"
#include "flatbuffers/flatbuffers.h"
#include "flatbuffers/reflection.h"

namespace fbrequest {
namespace detail {
struct Reader;
}
struct ReadResult;

// A stored table or struct. Borrows the source bytes and schema, which must
// both stay alive and unchanged. Only a successful read creates one.
class Object {
 public:
  // The table or struct type. Treat this as read-only.
  const reflection::Object* definition;

  [[nodiscard]] const reflection::Schema& schema() const { return *schema_; }

  // Read a path relative to this object, such as "stats.health". Gives the
  // same result as reading the full path from the root. An unknown name is
  // an InvalidPath.
  [[nodiscard]] std::expected<ReadResult, Error> get(
      std::string_view path) const;
  // Read definition->fields()->Get(index), without a name lookup. This is
  // the fast way to visit every field. Union discriminators read as unsigned
  // integers. An index past the end has no stored value.
  [[nodiscard]] ReadResult getField(uint32_t index) const;

 private:
  friend struct detail::Reader;
  Object(const reflection::Schema& schema, const reflection::Object* type,
         const uint8_t* data)
      : definition(type), schema_(&schema), data_(data) {}
  const reflection::Schema* schema_;
  const uint8_t* data_;
};

// A stored vector or fixed array, with the same borrowing rules as Object.
class Sequence {
 public:
  // The number of elements. Treat this as read-only.
  uint64_t size;

  // The declared vector or array type. element() is the kind of element, and
  // index() names its object or enum in the schema.
  [[nodiscard]] const reflection::Type& type() const { return *field_->type(); }
  // Read one element. An index past the end has no stored value.
  [[nodiscard]] ReadResult get(uint64_t index) const;

 private:
  friend struct detail::Reader;
  Sequence(const reflection::Schema& schema, const reflection::Field& field,
           const uint8_t* data, const uint8_t* tags, uint64_t length)
      : size(length),
        schema_(&schema),
        field_(&field),
        data_(data),
        tags_(tags) {}
  const reflection::Schema* schema_;
  const reflection::Field* field_;
  const uint8_t* data_;  // The first element.
  const uint8_t* tags_;  // One discriminator per element of a union vector.
};

// Strings, objects and sequences borrow the source bytes. A missing scalar
// can carry its declared default.
struct ReadResult {
  bool stored = false;
  std::variant<std::monostate, bool, int64_t, uint64_t, double,
               std::string_view, Sequence, Object>
      value{};
  // Schema descriptor for the actual tag at a union endpoint, including
  // NONE. Null for other endpoints and unreachable unions.
  const reflection::EnumVal* activeMember = nullptr;
};

class RequestView;
struct EditOptions;

// Borrows a verified document and its schema. Both must remain alive and
// unchanged. Create a new view after editing, swapping or reusing storage.
class DocumentView {
 public:
  [[nodiscard]] static std::expected<DocumentView, Error> fromBytes(
      const reflection::Schema& schema, std::span<const uint8_t> source);
  template <std::ranges::range R>
    requires(!std::ranges::borrowed_range<R>)
  static void fromBytes(const reflection::Schema&, R&&) = delete;

  [[nodiscard]] const reflection::Schema& schema() const { return *schema_; }
  [[nodiscard]] std::span<const uint8_t> bytes() const { return bytes_; }
  // The root table.
  [[nodiscard]] Object root() const;
  [[nodiscard]] std::expected<ReadResult, Error> get(const Path& path) const;
  [[nodiscard]] std::expected<ReadResult, Error> get(
      std::string_view name) const;
  [[nodiscard]] std::expected<bool, Error> exists(const Path& path) const;
  [[nodiscard]] std::expected<bool, Error> exists(std::string_view name) const;

 private:
  friend std::expected<DocumentView, Error> editInto(
      flatbuffers::FlatBufferBuilder&, DocumentView, RequestView, EditOptions);
  DocumentView(const reflection::Schema& schema,
               std::span<const uint8_t> source)
      : schema_(&schema), bytes_(source) {}
  const reflection::Schema* schema_;
  std::span<const uint8_t> bytes_;
};

[[nodiscard]] std::expected<ReadResult, Error> get(
    const Path& path, std::span<const uint8_t> source);
[[nodiscard]] std::expected<ReadResult, Error> get(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    std::string_view name);
// Reads can borrow contents from the source. Presence checks own their result.
template <std::ranges::range R>
  requires(!std::ranges::borrowed_range<R>)
void get(const Path&, R&&) = delete;
template <std::ranges::range R>
  requires(!std::ranges::borrowed_range<R>)
void get(const reflection::Schema&, R&&, std::string_view) = delete;

[[nodiscard]] std::expected<bool, Error> exists(
    const Path& path, std::span<const uint8_t> source);
[[nodiscard]] std::expected<bool, Error> exists(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    std::string_view name);
}  // namespace fbrequest
