#include "fbrequest/Inspect.hpp"

#include <utility>

#include "ReflectionLayout.hpp"
#include "fbrequest/FlatbufferRequest.hpp"

namespace fbrequest {
namespace {
using namespace layout;
ReadResult scalar(reflection::BaseType type, const reflection::Field& field,
                  const uint8_t* data) {
  if (!data && field.optional()) return {};
  const auto integer = field.default_integer();
  const auto real = field.default_real();
  const auto stored = data != nullptr;
  switch (type) {
    case reflection::Bool:
      return {stored, (data ? *data : integer) != 0};
    case reflection::Byte:
      return {stored, data ? int64_t{ReadScalar<int8_t>(data)} : integer};
    case reflection::Short:
      return {stored, data ? int64_t{ReadScalar<int16_t>(data)} : integer};
    case reflection::Int:
      return {stored, data ? int64_t{ReadScalar<int32_t>(data)} : integer};
    case reflection::Long:
      return {stored, data ? ReadScalar<int64_t>(data) : integer};
    case reflection::UByte:
      return {stored, data ? uint64_t{*data} : static_cast<uint64_t>(integer)};
    case reflection::UShort:
      return {stored, data ? uint64_t{ReadScalar<uint16_t>(data)}
                           : static_cast<uint64_t>(integer)};
    case reflection::UInt:
      return {stored, data ? uint64_t{ReadScalar<uint32_t>(data)}
                           : static_cast<uint64_t>(integer)};
    case reflection::ULong:
      return {stored, data ? ReadScalar<uint64_t>(data)
                           : static_cast<uint64_t>(integer)};
    case reflection::Float:
      return {stored, data ? double{ReadScalar<float>(data)}
                           : double{static_cast<float>(real)}};
    case reflection::Double:
      return {stored, data ? ReadScalar<double>(data) : real};
    default:
      return {};
  }
}

ReadResult walk(const Path& path, const uint8_t* address) {
  const auto* schema = &path.schema();
  const auto* object = schema->root_table();
  auto steps = path.offsets();
  while (!steps.empty()) {
    const reflection::Field* field = nullptr;
    for (auto* candidate : *object->fields())
      if (candidate->offset() == steps.front()) {
        field = candidate;
        break;
      }
    if (!field) return {};
    steps = steps.subspan(1);
    const auto* type = field->type();
    auto kind = type->base_type();
    const auto* table =
        object->is_struct() ? nullptr : reinterpret_cast<const Table*>(address);
    address = table ? table->GetAddressOf(field->offset())
                    : address + field->offset();
    if (IsScalar(kind)) return scalar(kind, *field, address);
    if (!address && kind != reflection::Union) return {};
    uint32_t tag = 0;
    if (kind == reflection::Vector || kind == reflection::Vector64
        || kind == reflection::Array) {
      const auto array = kind == reflection::Array;
      const auto wide = hasWideLength(field);
      const auto* vector = array ? address : storedVector(table, field);
      auto length = array ? static_cast<uint64_t>(type->fixed_length())
                          : vectorLength(vector, wide);
      if (steps.empty()) return {true, Sequence{length}};
      auto index = steps.front();
      steps = steps.subspan(1);
      if (index >= length) return {};
      address = vector
                + (array  ? 0
                   : wide ? 8
                          : 4)
                + index * elementSize(schema, type);
      kind = type->element();
      if (IsScalar(kind)) return scalar(kind, *field, address);
      if (kind == reflection::Union) {
        auto* tags = discriminantField(object, field);
        tag = table
                  ->GetPointer<const flatbuffers::Vector<uint8_t>*>(
                      tags->offset())
                  ->Get(index);
      }
      if (!hasInlineElements(schema, type)
          && (kind != reflection::Union || tag))
        address += ReadScalar<uint32_t>(address);
    } else if (kind == reflection::String) {
      address = reinterpret_cast<const uint8_t*>(storedString(table, field));
    } else if (kind == reflection::Union) {
      tag = table->GetField<uint8_t>(discriminantField(object, field)->offset(),
                                     0);
      if (address && tag) address += ReadScalar<uint32_t>(address);
    } else if (kind == reflection::Obj
               && !objectOf(schema, type)->is_struct()) {
      address += ReadScalar<uint32_t>(address);
    }
    if (kind == reflection::Union) {
      const auto* member =
          schema->enums()->Get(type->index())->values()->LookupByKey(tag);
      const bool matches = steps.empty() || steps.front() == tag;
      if (!steps.empty()) steps = steps.subspan(1);
      // An absent or mismatched ancestor has no reachable endpoint.
      if (!matches || !address || !tag || !member) {
        return {false, {}, steps.empty() ? member : nullptr};
      }
      type = member->union_type();
      kind = type->base_type();
      if (steps.empty()) {
        if (kind == reflection::String)
          return {true, reinterpret_cast<const String*>(address)->string_view(),
                  member};
        return {true, Object{objectOf(schema, type)}, member};
      }
    }
    if (kind == reflection::String)
      return {true, reinterpret_cast<const String*>(address)->string_view()};
    if (kind != reflection::Obj) return {};
    object = objectOf(schema, type);
  }
  return {true, Object{object}};
}
}  // namespace

std::expected<ReadResult, Error> get(const Path& path,
                                     std::span<const uint8_t> source) {
  if (!verifyBuffer(&path.schema(), source))
    return std::unexpected(Error{ErrorCode::InvalidSource, "invalid source"});
  return walk(path, reinterpret_cast<const uint8_t*>(
                        flatbuffers::GetAnyRoot(source.data())));
}
std::expected<ReadResult, Error> get(const reflection::Schema& schema,
                                     std::span<const uint8_t> source,
                                     std::string_view name) {
  const auto path = resolvePath(schema, name);
  if (!path) {
    Error error{ErrorCode::InvalidPath, "unknown path"};
    error.path = name;
    return std::unexpected(std::move(error));
  }
  return get(*path, source);
}
std::expected<bool, Error> exists(const Path& path,
                                  std::span<const uint8_t> source) {
  auto result = get(path, source);
  if (!result) return std::unexpected(result.error());
  return result->stored;
}
std::expected<bool, Error> exists(const reflection::Schema& schema,
                                  std::span<const uint8_t> source,
                                  std::string_view name) {
  auto result = get(schema, source, name);
  if (!result) return std::unexpected(result.error());
  return result->stored;
}
}  // namespace fbrequest
