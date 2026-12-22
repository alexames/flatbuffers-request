#pragma once
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fbrequest/Error.hpp"
#include "fbrequest/Path.hpp"
#include "fbrequest/RequestTypes.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
inline std::optional<Error> rootError(const reflection::Schema& schema) {
  if (!schema.root_table() || schema.root_table()->is_struct())
    return Error{ErrorCode::InvalidSchema, "schema needs a root table"};
  return std::nullopt;
}

enum class PayloadKind { Flex, Table, TableVector };

// A path relative to a schema object. For a whole object vector, object
// denotes its element type for payload parsing, not a traversable child.
struct Destination {
  const reflection::Field* field = nullptr;
  const reflection::Object* object = nullptr;
  const reflection::EnumVal* selected = nullptr;
  bool element = false;
  bool insideStruct = false;
  bool readOnly = false;
  bool exceedsGrowth = false;

  static Destination from(const Path& path) {
    return {&path.field(),      path.object(),       path.selectedMember(),
            path.isElement(),   path.insideStruct(), path.readOnly_,
            path.exceedsGrowth_};
  }
  std::optional<Error> denied(Operation operation) const;

  // A type index alone can name an enum. Only resolved tables carry
  // FlatBuffers. A struct has no vtable and cannot be a buffer root.
  // Its FlexBuffers map writes named members into a fixed-size image.
  // Enum scalars also use FlexBuffers.
  PayloadKind payloadKind() const {
    if (!object || object->is_struct()) return PayloadKind::Flex;
    return field && !element && field->type()->base_type() == reflection::Vector
               ? PayloadKind::TableVector
               : PayloadKind::Table;
  }
};

struct SchemaPath : Destination {
  std::vector<uint32_t> offsets;
};

// An empty path targets the scope itself and has no terminal field.
std::expected<Destination, Error> validatePath(const reflection::Schema* schema,
                                               const reflection::Object* scope,
                                               Operation operation,
                                               std::span<const uint32_t> path,
                                               size_t* tableDepth = nullptr,
                                               std::string* spelling = nullptr);

// Consume the path prefix, leaving request delimiters for the caller.
// Check write permissions on the returned destination.
std::expected<SchemaPath, Error> resolveSteps(const reflection::Schema& schema,
                                              const reflection::Object& scope,
                                              std::string_view& text);
}  // namespace fbrequest::detail
