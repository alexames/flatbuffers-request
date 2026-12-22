#pragma once

#include <memory>
#include <string_view>

#include "flatbuffers/idl.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
// FlatBuffers sorts vectors of keyed objects while parsing JSON. Request
// indices address the supplied order, including temporary inversions. Disable
// sorting only on the parser's private schema. The checked editor still uses
// the original reflection metadata to enforce key order on the final result.
inline bool prepareTableParser(flatbuffers::Parser& parser,
                               const reflection::Schema& schema) {
  if (!parser.Deserialize(&schema)) return false;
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

// One private parser per parse or describe call, allocated on the first
// table. Parsed bytes remain valid only until the next value.
class TableParser {
 public:
  TableParser(const reflection::Schema& schema, bool requireEnd,
              flatbuffers::Allocator* allocator = nullptr)
      : schema_(schema), requireEnd_(requireEnd), allocator_(allocator) {}
  // Input is a suffix of a NUL-terminated request. On success bytes()
  // holds a verified table that the reflection copier can preserve.
  bool parse(const reflection::Object& root, std::string_view text);
  // The table that may not fit its vtable, if the last parse failed on one.
  const reflection::Object* oversized() const { return oversized_; }
  auto bytes() const { return parser_->builder_.GetBufferSpan(); }
  size_t consumed() const {
    return static_cast<size_t>(parser_->BytesConsumed());
  }

 private:
  const reflection::Schema& schema_;
  bool requireEnd_;
  const reflection::Object* oversized_ = nullptr;
  flatbuffers::Allocator* allocator_;
  std::unique_ptr<flatbuffers::Parser> parser_;
};
}  // namespace fbrequest::detail
