#pragma once
#include <concepts>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "fbrequest/Error.hpp"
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
  template <std::floating_point T>
  Value(T value) : data_(static_cast<double>(value)) {}
  Value(std::string_view value) : data_(std::string(value)) {}
  Value(const std::string& value) : Value(std::string_view(value)) {}
  Value(const char* value) : Value(std::string_view(value)) {}
  Value(std::nullptr_t) = delete;

 private:
  friend struct detail::ValueEncoder;
  std::variant<bool, int64_t, uint64_t, double, std::string> data_;
};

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
  explicit PatchBuilder(const reflection::Schema& schema,
                        std::string_view scope = {});
  PatchBuilder& put(std::string_view path, const Value& value);
  PatchBuilder& remove(std::string_view path);
  // Resolved paths start at the schema root. They must borrow this exact
  // schema and name a descendant of this builder's scope.
  PatchBuilder& put(const Path& path, const Value& value);
  PatchBuilder& remove(const Path& path);
  // Copy an existing root-relative operation under this scope. Its path must
  // begin with the scope. Match raw requests to the same schema before use.
  PatchBuilder& append(RequestView request);
  // Snapshot another builder as one nested operation using the same schema.
  PatchBuilder& append(const PatchBuilder& child);
  [[nodiscard]] std::expected<Request, Error> finish() const;

 private:
  PatchBuilder& add(std::string_view path, const Value* value);
  PatchBuilder& add(const Path& path, const Value* value,
                    std::string_view spelling);
  PatchBuilder& appendRoot(wire::OperationUnion update);
  PatchBuilder& fail(Error error);
  const reflection::Schema* schema_;
  std::string scope_;
  std::vector<uint32_t> prefix_;
  std::vector<fbrequest::wire::OperationUnion> updates_;
  std::optional<Error> error_;
};
}  // namespace fbrequest
