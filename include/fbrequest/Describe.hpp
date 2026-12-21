#pragma once
#include <expected>
#include <string>
#include <vector>

#include "fbrequest/RequestTypes.hpp"
#include "flatbuffers/reflection_generated.h"

namespace fbrequest {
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
}  // namespace fbrequest
