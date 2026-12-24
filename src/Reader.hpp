#pragma once
#include <cstdint>
#include <span>

#include "fbrequest/Inspect.hpp"
#include "flatbuffers/flatbuffers.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
// Every read, by path or through a result, goes through these functions.
// Fields and steps must belong to the object they are read from.
struct Reader {
  static Object root(const DocumentView& view);
  static ReadResult field(const Object& object, const reflection::Field& field);
  static ReadResult element(const Sequence& sequence, uint64_t index);
  // Follow at least one step from `object`.
  static ReadResult walk(Object object, std::span<const uint32_t> steps);

  // `object` must be a table.
  static const flatbuffers::Table* table(const Object& object) {
    return reinterpret_cast<const flatbuffers::Table*>(object.data_);
  }

 private:
  // The string, table or struct of `type`, or of its elements, at `data`.
  static ReadResult target(const reflection::Schema& schema,
                           const reflection::Type* type, const uint8_t* data);
  // `offset` locates the value. It is null when the value is not stored.
  static ReadResult unionValue(const reflection::Schema& schema,
                               const reflection::Type* type, uint8_t tag,
                               const uint8_t* offset);
};
}  // namespace fbrequest::detail
