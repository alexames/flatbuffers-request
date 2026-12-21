#pragma once
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>
#include <vector>

#include "fbrequest/Error.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
inline std::optional<Error> rootError(const reflection::Schema& schema) {
  if (!schema.root_table() || schema.root_table()->is_struct())
    return Error{ErrorCode::InvalidSchema, "schema needs a root table"};
  return std::nullopt;
}

// A path relative to a schema object. For a whole object vector, object
// denotes its element type for payload parsing, not a traversable child.
struct SchemaPath {
  std::vector<uint32_t> offsets;
  const reflection::Field* field = nullptr;
  const reflection::Object* object = nullptr;
  const reflection::EnumVal* selected = nullptr;
  bool element = false;
  bool insideStruct = false;
};

// Consume the path prefix, leaving request delimiters for the caller.
// Write permissions are checked separately by validatePath. Without
// diagnose, a failure carries only its code so probes avoid allocating.
std::expected<SchemaPath, Error> resolveSteps(const reflection::Schema& schema,
                                              const reflection::Object& scope,
                                              std::string_view& text,
                                              bool diagnose = true);
}  // namespace fbrequest::detail
