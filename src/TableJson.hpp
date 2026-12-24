#pragma once

#include <memory>
#include <string_view>

#include "flatbuffers/idl.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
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
