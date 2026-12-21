#pragma once

#include <string_view>

#include "flatbuffers/idl.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
// FlatBuffers sorts vectors of keyed objects while parsing JSON. Request
// indices address the supplied order, including temporary inversions. Disable
// sorting only on the parser's private schema. The checked editor still uses
// the original reflection metadata to enforce key order on the final result.
inline bool prepareTableParser(flatbuffers::Parser& parser,
                               const reflection::Schema& schema,
                               const reflection::Object& root) {
  if (!parser.Deserialize(&schema) || !parser.SetRootType(root.name()->c_str()))
    return false;
  // Reconstructed schema defaults can lose precision. Even exact equality
  // would conflate the two signs of zero. Keep every supplied scalar.
  parser.builder_.ForceDefaults(true);
  for (auto* object : parser.structs_.vec) {
    object->has_key = false;
    // Preserve byte vectors verbatim. Otherwise the JSON parser may
    // serialize the array itself as a new embedded document.
    for (auto* field : object->fields.vec) {
      field->nested_flatbuffer = nullptr;
      field->flexbuffer = false;
    }
  }
  return true;
}

// Input is the remaining suffix of a NUL-terminated request.
bool parseTableJson(flatbuffers::Parser& parser,
                    const reflection::Schema& schema,
                    const reflection::Object& root, std::string_view text);
}  // namespace fbrequest::detail
