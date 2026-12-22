#pragma once
#include <concepts>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "fbrequest/Error.hpp"
#include "fbrequest/Limits.hpp"
#include "fbrequest/Path.hpp"
#include "fbrequest/RequestTypes.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest {
namespace detail {
struct ValueEncoder;
}

class Value {
 public:
  template <std::same_as<bool> T>
  Value(T value) : data_(value) {}
  template <std::signed_integral T>
  Value(T value) : data_(static_cast<int64_t>(value)) {}
  template <std::unsigned_integral T>
    requires(!std::same_as<T, bool>)
  Value(T value) : data_(static_cast<uint64_t>(value)) {}
  template <class T>
    requires std::is_enum_v<T>
  Value(T value) : Value(static_cast<std::underlying_type_t<T>>(value)) {}
  template <std::floating_point T>
  Value(T value) : data_(static_cast<double>(value)) {}
  Value(std::string_view value) : data_(std::string(value)) {}
  Value(const std::string& value) : Value(std::string_view(value)) {}
  Value(const char* value) : Value(std::string_view(value)) {}
  Value(std::nullptr_t) = delete;

  // Replace a scalar or string vector or update a fixed scalar array
  // prefix. Copy all elements, including the characters of string views,
  // before returning.
  template <class T, size_t N>
    requires(std::integral<T> || std::floating_point<T> || std::is_enum_v<T>
             || std::same_as<std::remove_cv_t<T>, std::string>
             || std::same_as<std::remove_cv_t<T>, std::string_view>)
  Value(std::span<T, N> values) : data_(copyElements(values)) {}

  // Own names and values, including nested structures and scalar spans.
  // Puts merge selected members. Inserts and vector replacements need
  // complete structures. Check names and shapes at the destination.
  [[nodiscard]] static Value structure(
      std::vector<std::pair<std::string, Value>> members);
  [[nodiscard]] static Value structures(std::vector<Value> elements);

  // One finished table buffer. The destination schema is checked at put.
  [[nodiscard]] static Value table(std::span<const uint8_t> bytes) {
    return Value(ByteBuffer(bytes.begin(), bytes.end()));
  }
  // Copy a complete vector of finished table buffers in the supplied order.
  [[nodiscard]] static Value tables(std::span<const ByteBuffer> buffers) {
    return Value(std::vector<ByteBuffer>(buffers.begin(), buffers.end()));
  }

 private:
  friend struct detail::ValueEncoder;
  struct Composite;
  using OwnedComposite = std::shared_ptr<const Composite>;
  explicit Value(OwnedComposite value) : data_(std::move(value)) {}
  explicit Value(ByteBuffer table) : data_(std::move(table)) {}
  explicit Value(std::vector<ByteBuffer> tables) : data_(std::move(tables)) {}

  template <class T, size_t N>
  static auto copyElements(std::span<T, N> values) {
    if constexpr (std::is_enum_v<T>) {
      using Integer = std::underlying_type_t<T>;
      using Stored =
          std::conditional_t<std::is_signed_v<Integer>, int64_t, uint64_t>;
      std::vector<Stored> result;
      result.reserve(values.size());
      for (auto item : values) result.push_back(static_cast<Integer>(item));
      return result;
    } else if constexpr (std::same_as<std::remove_cv_t<T>, bool>)
      return std::vector<bool>(values.begin(), values.end());
    else if constexpr (std::signed_integral<T>)
      return std::vector<int64_t>(values.begin(), values.end());
    else if constexpr (std::unsigned_integral<T>)
      return std::vector<uint64_t>(values.begin(), values.end());
    else if constexpr (std::floating_point<T>)
      return std::vector<double>(values.begin(), values.end());
    else
      return std::vector<std::string>(values.begin(), values.end());
  }

  std::variant<bool, int64_t, uint64_t, double, std::string, std::vector<bool>,
               std::vector<int64_t>, std::vector<uint64_t>, std::vector<double>,
               std::vector<std::string>, ByteBuffer, std::vector<ByteBuffer>,
               OwnedComposite>
      data_;
};

// Insert one element before the named index. The current length appends.
[[nodiscard]] std::expected<Request, Error> insert(
    const reflection::Schema& schema, std::string_view path,
    const Value& value);
[[nodiscard]] std::expected<Request, Error> insert(const Path& path,
                                                   const Value& value);
[[nodiscard]] std::expected<Request, Error> put(
    const reflection::Schema& schema, std::string_view path,
    const Value& value);
[[nodiscard]] std::expected<Request, Error> remove(
    const reflection::Schema& schema, std::string_view path);

// Reuse a resolved path and its borrowed schema. The request owns its bytes.
[[nodiscard]] std::expected<Request, Error> put(const Path& path,
                                                const Value& value);
[[nodiscard]] std::expected<Request, Error> remove(const Path& path);

// String paths resolve relative to scope. A construction failure poisons the
// entire patch. finish reports the first error instead of silently omitting it.
class PatchBuilder {
 public:
  // Omit limits (or pass std::nullopt) to skip construction budgets.
  // Pass Limits{} explicitly to enforce the default request budgets.
  explicit PatchBuilder(const reflection::Schema& schema,
                        std::string_view scope = {},
                        std::optional<Limits> limits = std::nullopt);
  PatchBuilder& put(std::string_view path, const Value& value);
  PatchBuilder& insert(std::string_view path, const Value& value);
  PatchBuilder& remove(std::string_view path);
  // Resolved paths start at the schema root. They must borrow this exact
  // schema and name a descendant of this builder's scope.
  PatchBuilder& put(const Path& path, const Value& value);
  PatchBuilder& insert(const Path& path, const Value& value);
  PatchBuilder& remove(const Path& path);
  // Copy an existing root-relative operation under this scope. Its path must
  // begin with the scope. Match raw requests to the same schema before use.
  PatchBuilder& append(RequestView request);
  // Snapshot another builder as one nested operation using the same schema.
  // A child that failed to build, or that exceeds its own reduced request
  // byte limit, fails here too, even if this builder allows more.
  PatchBuilder& append(const PatchBuilder& child);
  [[nodiscard]] std::expected<Request, Error> finish() const;

 private:
  PatchBuilder& add(std::string_view path, const Value* value,
                    bool inserting = false);
  PatchBuilder& add(const Path& path, const Value* value,
                    std::string_view spelling, bool inserting = false);
  PatchBuilder& appendRoot(wire::OperationUnion update);
  PatchBuilder& fail(Error error);
  const reflection::Schema* schema_;
  std::string scope_;
  std::vector<uint32_t> prefix_;
  std::vector<fbrequest::wire::OperationUnion> updates_;
  std::optional<Error> error_;
  std::optional<Limits> remaining_;
  size_t maxBytes_;
};
}  // namespace fbrequest
