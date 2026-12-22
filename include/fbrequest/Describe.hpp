#pragma once
#include <expected>
#include <string>
#include <vector>

#include "fbrequest/RequestTypes.hpp"
#include "flatbuffers/reflection_generated.h"

namespace fbrequest {
struct Limits;
// Owned, schema-resolved text. Paths are relative to the enclosing patch.
// Puts and inserts have a value. Only patches have children, in wire order.
struct RequestDescription {
  Operation operation = Operation::Patch;
  std::string path;
  std::string value;
  std::vector<RequestDescription> children;

  [[nodiscard]] std::string format() const;
};

[[nodiscard]] std::expected<RequestDescription, Error> describe(
    const reflection::Schema& schema, RequestView request);
// Apply the supplied request byte, operation, path and patch depth limits.
// Bound format() bytes with maxDescriptionBytes and table builders with
// maxBuilderBytes. Returns ResourceLimit before publishing a partial result.
[[nodiscard]] std::expected<RequestDescription, Error> describe(
    const reflection::Schema& schema, RequestView request,
    const Limits& limits);
}  // namespace fbrequest
