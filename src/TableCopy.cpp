#include "TableCopy.hpp"

#include <algorithm>
#include <charconv>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "ReflectionLayout.hpp"

namespace fbrequest::detail {
using flatbuffers::FlatBufferBuilder;
using flatbuffers::GetTypeSize;
using flatbuffers::IsScalar;
using flatbuffers::Offset;
using flatbuffers::ReadScalar;
using flatbuffers::String;
using flatbuffers::Table;
using flatbuffers::uoffset64_t;
using flatbuffers::uoffset_t;
using flatbuffers::Vector;
using namespace fbrequest::layout;

namespace {

bool isValidAlignment(size_t alignment) {
  return alignment != 0 and (alignment & (alignment - 1)) == 0
         and alignment <= FLATBUFFERS_MAX_ALIGNMENT;
}

// The widest alignment anything `schema` declares needs. A nested flatbuffer
// is aligned to the buffer it holds, whose alignment is that of the widest
// thing written into it; this bounds that without reading the buffer.
size_t forcedAlignment(const reflection::Field* fieldDef);

size_t widestAlignment(const reflection::Schema* schema) {
  auto widest = sizeof(flatbuffers::largest_scalar_t);
  for (const auto* objectDef : *schema->objects()) {
    widest = std::max(widest, static_cast<size_t>(objectDef->minalign()));
    for (const auto* fieldDef : *objectDef->fields()) {
      widest = std::max(widest, forcedAlignment(fieldDef));
    }
  }
  return widest;
}

uoffset_t copyString(FlatBufferBuilder& fbb, const String* str,
                     BuildOptions build) {
  const auto view = std::string_view(str->c_str(), str->size());
  return build.pool ? fbb.CreateSharedString(view).o : fbb.CreateString(view).o;
}

uoffset_t copyVector(FlatBufferBuilder& fbb, const reflection::Schema* schema,
                     const reflection::Object* objectDef, const Table* table,
                     const reflection::Field* fieldDef, BuildOptions build) {
  const auto* type = fieldDef->type();
  const auto* vector = storedVector(table, fieldDef);
  if (vector == nullptr) {
    return 0;
  }
  const auto wideLength = hasWideLength(fieldDef);
  const auto length = vectorLength(vector, wideLength);
  if (hasInlineElements(schema, type)) {
    const auto* data =
        vector + (wideLength ? sizeof(uint64_t) : sizeof(uint32_t));
    const auto size = elementSize(schema, type);
    const auto alignment = vectorAlignment(schema, fieldDef);
    if (wideLength) {
      fbb.StartVector<Offset, uint64_t>(length, size, alignment);
      fbb.PushBytes(data, length * size);
      return fbb.EndVector<uint64_t, uoffset_t>(length);
    }
    fbb.StartVector(length, size, alignment);
    fbb.PushBytes(data, length * size);
    return fbb.EndVector(length);
  }
  const auto* offsets = reinterpret_cast<const Vector<Offset<Table>>*>(vector);
  auto elements = OffsetVector<Offset<void>>(offsets->size(), build.budget);
  switch (type->element()) {
    case reflection::String:
      for (uoffset_t i = 0; i < offsets->size(); i++) {
        elements[i] = copyString(
            fbb, reinterpret_cast<const String*>(offsets->Get(i)), build);
      }
      break;
    case reflection::Obj:
      for (uoffset_t i = 0; i < offsets->size(); i++) {
        elements[i] = copyTableDeep(fbb, schema, objectOf(schema, type),
                                    offsets->Get(i), build);
      }
      break;
    case reflection::Union: {
      // Only copiesFaithfully decides that every element pairs with a
      // discriminant naming what it holds. A copy made without asking it
      // keeps the elements both vectors hold, and an empty table for an
      // element it cannot read, since a vector of offsets cannot omit one.
      const auto* typeFieldDef = discriminantField(objectDef, fieldDef);
      const auto* types = (typeFieldDef != nullptr)
                              ? table->GetPointer<const Vector<uint8_t>*>(
                                    typeFieldDef->offset())
                              : nullptr;
      elements.resize(
          (types != nullptr) ? std::min(offsets->size(), types->size()) : 0);
      for (uoffset_t i = 0; i < elements.size(); i++) {
        elements[i] = copyUnionValue(fbb, schema, type->index(), types->Get(i),
                                     offsets->Get(i), build);
        if (elements[i].IsNull()) {
          elements[i] = fbb.EndTable(fbb.StartTable());
        }
      }
      break;
    }
    default:
      return 0;
  }
  return writeOffsetVector(fbb, schema, fieldDef, elements);
}

// The alignment a `force_align` attribute on `fieldDef` asks, or 1 where it
// carries none, or one that is not a valid alignment.
size_t forcedAlignment(const reflection::Field* fieldDef) {
  auto present = false;
  const auto* forced = attributeValue(fieldDef, "force_align", present);
  if (forced == nullptr) {
    return 1;
  }
  auto value = size_t{0};
  const auto text = forced->string_view();
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  return (error == std::errc{} and end == text.data() + text.size()
          and isValidAlignment(value))
             ? value
             : 1;
}

// Count populated slots once, including any unknown to our schema.
size_t storedFieldCount(const Table* table) {
  const auto* data = reinterpret_cast<const uint8_t*>(table);
  const auto* vtable = data - ReadScalar<flatbuffers::soffset_t>(data);
  const auto vtableSize = ReadScalar<flatbuffers::voffset_t>(vtable);
  constexpr auto kFirstField =
      static_cast<flatbuffers::voffset_t>(2 * sizeof(flatbuffers::voffset_t));
  size_t count = 0;
  for (size_t field = kFirstField; field < vtableSize;
       field += sizeof(flatbuffers::voffset_t))
    count += ReadScalar<flatbuffers::voffset_t>(vtable + field) != 0;
  return count;
}

}  // namespace

bool isWideOffsetField(const reflection::Field* fieldDef) {
  return fieldDef->offset64() or hasWideLength(fieldDef);
}

bool isOffsetField(const reflection::Schema* schema,
                   const reflection::Field* fieldDef) {
  switch (fieldDef->type()->base_type()) {
    case reflection::String:
    case reflection::Vector:
    case reflection::Vector64:
    case reflection::Union:
      return true;
    case reflection::Obj:
      return not objectOf(schema, fieldDef->type())->is_struct();
    default:
      return false;
  }
}

size_t vectorAlignment(const reflection::Schema* schema,
                       const reflection::Field* fieldDef) {
  const auto* type = fieldDef->type();
  auto alignment = (type->element() == reflection::Obj
                    and objectOf(schema, type)->is_struct())
                       ? static_cast<size_t>(objectOf(schema, type)->minalign())
                       : elementSize(schema, type);
  alignment = std::max(alignment, forcedAlignment(fieldDef));
  auto present = false;
  attributeValue(fieldDef, "nested_flatbuffer", present);
  if (present) {
    alignment = std::max(alignment, widestAlignment(schema));
  }
  attributeValue(fieldDef, "flexbuffer", present);
  if (present) {
    // The FlatBuffers parser aligns a flexbuffer to its widest scalar.
    alignment = std::max(alignment, sizeof(flatbuffers::largest_scalar_t));
  }
  return alignment;
}

bool unionValueCopiesFaithfully(const reflection::Schema* schema,
                                int32_t enumIndex, uint32_t member,
                                const void* value, bool deep) {
  const auto* memberType = unionMemberType(schema, enumIndex, member);
  if (memberType == nullptr) {
    return false;
  }
  switch (memberType->base_type()) {
    case reflection::Obj: {
      const auto* memberDef = objectOf(schema, memberType);
      return memberDef->is_struct() or not deep
             or copiesFaithfully(schema, memberDef,
                                 static_cast<const Table*>(value));
    }
    case reflection::String:
      return true;
    default:
      return false;
  }
}

bool fieldCopiesFaithfully(const reflection::Schema* schema,
                           const reflection::Object* objectDef,
                           const Table* table,
                           const reflection::Field* fieldDef, bool deep) {
  if (table == nullptr or not table->CheckField(fieldDef->offset())) {
    return true;
  }
  const auto* type = fieldDef->type();
  if (isDiscriminant(fieldDef)) {
    // The builders write a discriminant only beside its value, so one stored
    // without it would be lost. NONE, or no element, loses nothing.
    const auto* valueDef = discriminatedField(objectDef, fieldDef);
    if (valueDef == nullptr or table->CheckField(valueDef->offset())) {
      return true;
    }
    return (type->base_type() == reflection::UType)
               ? table->GetField<uint8_t>(fieldDef->offset(), 0) == 0
               : table->GetPointer<const Vector<uint8_t>*>(fieldDef->offset())
                         ->size()
                     == 0;
  }
  switch (type->base_type()) {
    case reflection::Obj: {
      const auto* subDef = objectOf(schema, type);
      return subDef->is_struct() or not deep
             or copiesFaithfully(
                 schema, subDef,
                 table->GetPointer<const Table*>(fieldDef->offset()));
    }
    case reflection::Union: {
      const auto* typeFieldDef = discriminantField(objectDef, fieldDef);
      return typeFieldDef != nullptr and not isWideOffsetField(fieldDef)
             and unionValueCopiesFaithfully(
                 schema, type->index(),
                 table->GetField<uint8_t>(typeFieldDef->offset(), 0),
                 table->GetPointer<const void*>(fieldDef->offset()), deep);
    }
    case reflection::Vector:
    case reflection::Vector64: {
      if (hasInlineElements(schema, type)) {
        return true;
      }
      if (isWideOffsetField(fieldDef)) {
        return false;
      }
      const auto* offsets =
          table->GetPointer<const Vector<Offset<Table>>*>(fieldDef->offset());
      if (type->element() == reflection::Obj) {
        for (uoffset_t i = 0; deep and i < offsets->size(); i++) {
          if (not copiesFaithfully(schema, objectOf(schema, type),
                                   offsets->Get(i))) {
            return false;
          }
        }
        return true;
      }
      if (type->element() == reflection::Union) {
        const auto* typeFieldDef = discriminantField(objectDef, fieldDef);
        const auto* types = (typeFieldDef != nullptr)
                                ? table->GetPointer<const Vector<uint8_t>*>(
                                      typeFieldDef->offset())
                                : nullptr;
        if (types == nullptr or types->size() != offsets->size()) {
          return false;
        }
        for (uoffset_t i = 0; i < offsets->size(); i++) {
          if (not unionValueCopiesFaithfully(schema, type->index(),
                                             types->Get(i), offsets->Get(i),
                                             deep)) {
            return false;
          }
        }
        return true;
      }
      return type->element() == reflection::String;
    }
    case reflection::String:
      return true;
    default:
      return IsScalar(type->base_type());
  }
}

bool copiesFaithfully(const reflection::Schema* schema,
                      const reflection::Object* objectDef, const Table* table,
                      const reflection::Field* exceptField, bool deep) {
  if (table == nullptr) {
    return true;
  }
  // Trusted schemas have distinct, even vtable offsets >= 4, including explicit
  // IDs. Count every declared slot present, including the edited field
  // and its tag. A newer writer may have populated additional slots.
  size_t declared = 0;
  for (const auto* fieldDef : *objectDef->fields()) {
    if (!table->CheckField(fieldDef->offset())) continue;
    ++declared;
    // A request writing or removing a union writes or removes its
    // discriminant with it.
    const auto skipped =
        exceptField != nullptr
        and (fieldDef == exceptField
             or (isDiscriminant(fieldDef)
                 and discriminatedField(objectDef, fieldDef) == exceptField));
    if (not skipped
        and not fieldCopiesFaithfully(schema, objectDef, table, fieldDef,
                                      deep)) {
      return false;
    }
  }
  return declared == storedFieldCount(table);
}

uoffset_t copyUnionValue(FlatBufferBuilder& fbb,
                         const reflection::Schema* schema, int32_t enumIndex,
                         uint32_t member, const void* value,
                         BuildOptions build) {
  const auto* memberType = unionMemberType(schema, enumIndex, member);
  if (memberType == nullptr) {
    return 0;
  }
  if (memberType->base_type() == reflection::String) {
    return copyString(fbb, static_cast<const String*>(value), build);
  }
  const auto* memberDef = objectOf(schema, memberType);
  if (memberDef->is_struct()) {
    // A union stores a struct out of line, at the struct's own alignment.
    fbb.Align(memberDef->minalign());
    fbb.PushBytes(static_cast<const uint8_t*>(value), memberDef->bytesize());
    return fbb.GetSize();
  }
  return copyTableDeep(fbb, schema, memberDef, static_cast<const Table*>(value),
                       build);
}

uoffset_t copyFieldOffset(FlatBufferBuilder& fbb,
                          const reflection::Schema* schema,
                          const reflection::Object* objectDef,
                          const Table* table, const reflection::Field* fieldDef,
                          BuildOptions build) {
  if (table == nullptr or not table->CheckField(fieldDef->offset())
      or not isOffsetField(schema, fieldDef)) {
    return 0;
  }
  const auto* type = fieldDef->type();
  switch (type->base_type()) {
    case reflection::String:
      return copyString(fbb, storedString(table, fieldDef), build);
    case reflection::Obj:
      return copyTableDeep(fbb, schema, objectOf(schema, type),
                           table->GetPointer<const Table*>(fieldDef->offset()),
                           build);
    case reflection::Union: {
      const auto* typeFieldDef = discriminantField(objectDef, fieldDef);
      if (typeFieldDef == nullptr) {
        return 0;
      }
      return copyUnionValue(fbb, schema, type->index(),
                            table->GetField<uint8_t>(typeFieldDef->offset(), 0),
                            table->GetPointer<const void*>(fieldDef->offset()),
                            build);
    }
    case reflection::Vector:
    case reflection::Vector64:
      return copyVector(fbb, schema, objectDef, table, fieldDef, build);
    default:
      return 0;
  }
}

namespace {
struct InlineLayout {
  size_t size;
  size_t alignment;
};

InlineLayout inlineLayout(const reflection::Schema* schema,
                          const reflection::Field* fieldDef) {
  if (isOffsetField(schema, fieldDef)) {
    const auto size =
        isWideOffsetField(fieldDef) ? sizeof(uoffset64_t) : sizeof(uoffset_t);
    return {size, size};
  }
  const auto* type = fieldDef->type();
  if (type->base_type() == reflection::Obj) {
    const auto* structDef = objectOf(schema, type);
    return {static_cast<size_t>(structDef->bytesize()),
            static_cast<size_t>(structDef->minalign())};
  }
  const auto size = GetTypeSize(type->base_type());
  return {size, size};
}
}  // namespace

std::string tableSizeError(const reflection::Object& table) {
  return "table " + table.name()->str() + " exceeds 64 KiB of inline fields";
}

// The vtable offset, and the padding before it.
static constexpr size_t kWidestTableHeader =
    2 * sizeof(flatbuffers::soffset_t) - 1;

// The most bytes a field takes with the worst padding before it.
static size_t widestInlineField(const reflection::Schema* schema,
                                const reflection::Field* fieldDef) {
  const auto [size, alignment] = inlineLayout(schema, fieldDef);
  return size + alignment - 1;
}

JsonTableSize::JsonTableSize(const reflection::Object& table)
    // Also count the padding before the first field.
    : grouped_(true),
      size_(kWidestTableHeader + sizeof(flatbuffers::largest_scalar_t) - 1) {
  if (table.attributes() != nullptr) {
    for (const auto* attribute : *table.attributes()) {
      if (attribute->key()->string_view() == "original_order") {
        grouped_ = false;
      }
    }
  }
}

bool JsonTableSize::add(const reflection::Schema& schema,
                        const reflection::Field& field) {
  const auto [size, alignment] = inlineLayout(&schema, &field);
  size_ += size;
  if (not grouped_) {
    size_ += alignment - 1;
  } else if (field.type()->base_type() == reflection::Obj
             or isWideOffsetField(&field)) {
    // The parser groups these by the size of an offset. Besides their own
    // padding, they can leave the next field up to three bytes short.
    size_ += alignment - 1 + sizeof(uoffset_t) - 1;
  }
  return size_ < kTableSizeLimit;
}

bool mayExceedTableSize(const reflection::Schema& schema) {
  // Bound every field by the widest one first. That rules out most schemas
  // without reading a field.
  auto widest = 2 * sizeof(uoffset64_t) - 1;
  for (const auto* objectDef : *schema.objects()) {
    if (objectDef->is_struct()) {
      widest = std::max(widest, static_cast<size_t>(objectDef->bytesize())
                                    + static_cast<size_t>(objectDef->minalign())
                                    - 1);
    }
  }
  for (const auto* objectDef : *schema.objects()) {
    const auto count = size_t{objectDef->fields()->size()};
    if (objectDef->is_struct()
        or count <= (kTableSizeLimit - 1 - kWidestTableHeader) / widest) {
      continue;
    }
    auto size = kWidestTableHeader;
    for (const auto* fieldDef : *objectDef->fields()) {
      size += widestInlineField(&schema, fieldDef);
      if (size >= kTableSizeLimit) {
        return true;
      }
    }
  }
  return false;
}

uoffset_t endTable(FlatBufferBuilder& fbb, uoffset_t start,
                   const reflection::Object* objectDef, BuildOptions build) {
  // EndTable aligns and pushes the vtable offset before measuring the table.
  constexpr auto kHeader = sizeof(flatbuffers::soffset_t);
  const auto size = size_t{fbb.GetSizeRelative32BitRegion() - start}
                    + flatbuffers::PaddingBytes(fbb.GetSize(), kHeader)
                    + kHeader;
  if (size + build.tableSlack >= kTableSizeLimit) {
    throw TableTooWide(objectDef);
  }
  return fbb.EndTable(start);
}

void writeInlineField(FlatBufferBuilder& fbb, const reflection::Schema* schema,
                      const reflection::Field* fieldDef, const uint8_t* data) {
  const auto [size, alignment] = inlineLayout(schema, fieldDef);
  fbb.Align(alignment);
  fbb.PushBytes(data, size);
  fbb.TrackField(fieldDef->offset(), fbb.GetSize());
}

void addFieldOffset(FlatBufferBuilder& fbb, const reflection::Field* fieldDef,
                    uoffset_t offset) {
  if (isWideOffsetField(fieldDef)) {
    fbb.AddOffset(fieldDef->offset(), flatbuffers::Offset64<void>(offset));
  } else {
    fbb.AddOffset(fieldDef->offset(), Offset<void>(offset));
  }
}

uoffset_t copyTableDeep(FlatBufferBuilder& fbb,
                        const reflection::Schema* schema,
                        const reflection::Object* objectDef, const Table* table,
                        BuildOptions build) {
  if (table == nullptr) {
    return 0;
  }
  const auto* fields = objectDef->fields();
  auto offsets = OffsetVector<uoffset_t>(fields->size(), build.budget);
  for (uoffset_t i = 0; i < fields->size(); i++) {
    offsets[i] =
        copyFieldOffset(fbb, schema, objectDef, table, fields->Get(i), build);
  }
  const auto start = fbb.StartTable();
  for (uoffset_t i = 0; i < fields->size(); i++) {
    const auto* fieldDef = fields->Get(i);
    if (not table->CheckField(fieldDef->offset())) {
      continue;
    }
    if (isOffsetField(schema, fieldDef)) {
      addFieldOffset(fbb, fieldDef, offsets[i]);
      continue;
    }
    writeInlineField(fbb, schema, fieldDef,
                     table->GetAddressOf(fieldDef->offset()));
  }
  return endTable(fbb, start, objectDef, build);
}

}  // namespace fbrequest::detail
