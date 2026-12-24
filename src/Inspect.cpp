#include "fbrequest/Inspect.hpp"

#include <utility>

#include "Reader.hpp"
#include "ReflectionLayout.hpp"
#include "SchemaPath.hpp"
#include "fbrequest/Buffer.hpp"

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

std::expected<bool, Error> presence(std::expected<ReadResult, Error> result) {
  if (!result) return std::unexpected(std::move(result.error()));
  return result->stored;
}
}  // namespace

namespace detail {
Object Reader::root(const DocumentView& view) {
  return {view.schema(), view.schema().root_table(),
          reinterpret_cast<const uint8_t*>(
              flatbuffers::GetAnyRoot(view.bytes().data()))};
}

ReadResult Reader::target(const reflection::Schema& schema,
                          const reflection::Type* type, const uint8_t* data) {
  if (type->base_type() == reflection::String
      || type->element() == reflection::String)
    return {true, reinterpret_cast<const String*>(data)->string_view()};
  return {true, Object(schema, objectOf(&schema, type), data)};
}

ReadResult Reader::unionValue(const reflection::Schema& schema,
                              const reflection::Type* type, uint8_t tag,
                              const uint8_t* offset) {
  const auto* member =
      schema.enums()->Get(type->index())->values()->LookupByKey(tag);
  if (!offset || !tag || !member) return {false, {}, member};
  auto result = target(schema, member->union_type(),
                       offset + ReadScalar<uint32_t>(offset));
  result.activeMember = member;
  return result;
}

ReadResult Reader::field(const Object& object, const reflection::Field& field) {
  const auto& schema = *object.schema_;
  const auto* type = field.type();
  const auto kind = type->base_type();
  const auto* table = object.definition->is_struct()
                          ? nullptr
                          : reinterpret_cast<const Table*>(object.data_);
  const auto* data = table ? table->GetAddressOf(field.offset())
                           : object.data_ + field.offset();
  if (IsScalar(kind)) return scalar(kind, field, data);
  if (kind == reflection::Union) {
    const auto* tag = discriminantField(object.definition, &field);
    return unionValue(schema, type, table->GetField<uint8_t>(tag->offset(), 0),
                      data);
  }
  if (!data) return {};
  switch (kind) {
    case reflection::Array:
      return {true,
              Sequence(schema, field, data, nullptr, type->fixed_length())};
    case reflection::Vector:
    case reflection::Vector64: {
      const auto wide = hasWideLength(&field);
      const auto* vector = storedVector(table, &field);
      const uint8_t* tags = nullptr;
      if (type->element() == reflection::Union) {
        // An empty vector can be stored without its discriminators.
        const auto* stored =
            table->GetPointer<const flatbuffers::Vector<uint8_t>*>(
                discriminantField(object.definition, &field)->offset());
        if (stored) tags = stored->Data();
      }
      return {true, Sequence(schema, field, vector + (wide ? 8 : 4), tags,
                             vectorLength(vector, wide))};
    }
    case reflection::String:
      return {true, storedString(table, &field)->string_view()};
    case reflection::Obj:
      if (!objectOf(&schema, type)->is_struct())
        data += ReadScalar<uint32_t>(data);
      return target(schema, type, data);
    default:
      return {};
  }
}

ReadResult Reader::element(const Sequence& sequence, uint64_t index) {
  if (index >= sequence.size) return {};
  const auto& schema = *sequence.schema_;
  const auto* type = sequence.field_->type();
  const auto* data = sequence.data_ + index * elementSize(&schema, type);
  if (IsScalar(type->element()))
    return scalar(type->element(), *sequence.field_, data);
  if (type->element() == reflection::Union)
    return unionValue(schema, type, sequence.tags_[index], data);
  if (!hasInlineElements(&schema, type)) data += ReadScalar<uint32_t>(data);
  return target(schema, type, data);
}

ReadResult Reader::walk(Object object, std::span<const uint32_t> steps) {
  FieldIndex lookup;
  for (;;) {
    const auto* next = fieldAtOffset(object.definition, steps.front(), &lookup);
    if (!next) return {};
    steps = steps.subspan(1);
    auto result = field(object, *next);
    auto kind = next->type()->base_type();
    if (!steps.empty()
        && (kind == reflection::Vector || kind == reflection::Vector64
            || kind == reflection::Array)) {
      const auto* sequence = std::get_if<Sequence>(&result.value);
      if (!sequence) return {};
      result = element(*sequence, steps.front());
      steps = steps.subspan(1);
      kind = next->type()->element();
    }
    if (kind == reflection::Union && !steps.empty()) {
      const auto matches =
          result.activeMember && result.activeMember->value() == steps.front();
      steps = steps.subspan(1);
      // An absent or mismatched ancestor has no reachable endpoint.
      if (!result.stored || !matches)
        return {false, {}, steps.empty() ? result.activeMember : nullptr};
    }
    if (steps.empty()) return result;
    const auto* child = std::get_if<Object>(&result.value);
    if (!child) return {};
    object = *child;
  }
}
}  // namespace detail

std::expected<ReadResult, Error> Object::get(std::string_view path) const {
  auto remaining = path;
  auto steps = detail::resolveSteps(*schema_, *definition, remaining);
  if (!steps) return std::unexpected(std::move(steps.error()));
  if (!remaining.empty()) {
    Error error{ErrorCode::InvalidPath, "unexpected text after path",
                path.size() - remaining.size()};
    error.path = path;
    return std::unexpected(std::move(error));
  }
  return detail::Reader::walk(*this, steps->offsets);
}

std::expected<ReadResult, Error> Object::get(
    const reflection::Field& field) const {
  if (definition->fields()->LookupByKey(field.name()->c_str()) != &field)
    return std::unexpected(Error{ErrorCode::InvalidArgument,
                                 "field belongs to another object type"});
  return detail::Reader::field(*this, field);
}

ReadResult Sequence::get(uint64_t index) const {
  return detail::Reader::element(*this, index);
}

Object DocumentView::root() const { return detail::Reader::root(*this); }

std::expected<DocumentView, Error> DocumentView::fromBytes(
    const reflection::Schema& schema, std::span<const uint8_t> source) {
  if (auto error = detail::rootError(schema))
    return std::unexpected(std::move(*error));
  if (!verifyBuffer(schema, source))
    return std::unexpected(Error{ErrorCode::InvalidSource, "invalid source"});
  return DocumentView(schema, source);
}
std::expected<ReadResult, Error> DocumentView::get(const Path& path) const {
  if (&path.schema() != schema_)
    return std::unexpected(
        Error{ErrorCode::SchemaMismatch, "path belongs to another schema"});
  return detail::Reader::walk(root(), path.offsets());
}
std::expected<ReadResult, Error> DocumentView::get(
    std::string_view name) const {
  auto path = resolvePath(schema(), name);
  if (!path) return std::unexpected(std::move(path.error()));
  return get(*path);
}
std::expected<bool, Error> DocumentView::exists(const Path& path) const {
  return presence(get(path));
}
std::expected<bool, Error> DocumentView::exists(std::string_view name) const {
  return presence(get(name));
}

std::expected<ReadResult, Error> get(const Path& path,
                                     std::span<const uint8_t> source) {
  auto view = DocumentView::fromBytes(path.schema(), source);
  if (!view) return std::unexpected(std::move(view.error()));
  return view->get(path);
}
std::expected<ReadResult, Error> get(const reflection::Schema& schema,
                                     std::span<const uint8_t> source,
                                     std::string_view name) {
  auto path = resolvePath(schema, name);
  if (!path) return std::unexpected(std::move(path.error()));
  return get(*path, source);
}
std::expected<bool, Error> exists(const Path& path,
                                  std::span<const uint8_t> source) {
  return presence(get(path, source));
}
std::expected<bool, Error> exists(const reflection::Schema& schema,
                                  std::span<const uint8_t> source,
                                  std::string_view name) {
  return presence(get(schema, source, name));
}
}  // namespace fbrequest
