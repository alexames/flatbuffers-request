#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "ElementIndex.hpp"
#include "PayloadValue.hpp"
#include "ReflectionLayout.hpp"
#include "RequestApply.hpp"
#include "TableCopy.hpp"
#include "fbrequest/Apply.hpp"
#include "fbrequest/RequestTypes.hpp"
#include "flatbuffers/flatbuffers.h"
#include "flatbuffers/idl.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
using fbrequest::wire::Delete;
using fbrequest::wire::FinishRequestBuffer;
using fbrequest::wire::Insert;
using fbrequest::wire::Operation;
using fbrequest::wire::Patch;
using fbrequest::wire::Put;
using flatbuffers::FlatBufferBuilder;
using flatbuffers::GetAnyRoot;
using flatbuffers::GetTypeSize;
using flatbuffers::IsScalar;
using flatbuffers::Offset;
using flatbuffers::Parser;
using flatbuffers::String;
using flatbuffers::Table;
using flatbuffers::uoffset_t;
using flatbuffers::Vector;
using flatbuffers::VectorOfAny;
using flatbuffers::voffset_t;

using fbrequest::ApplyOutcome;
// The widest scalar a flatbuffer or a flexbuffer stores. A flexbuffer aligns
// each value to its width from its start, and a finished flatbuffer is padded
// so its fields align from its start too, so either is read in place only
// from an address on this boundary.
inline constexpr std::size_t kPayloadAlignment = 8;

struct alignas(kPayloadAlignment) PayloadWord {
  std::array<uint8_t, kPayloadAlignment> bytes;
};

inline bool isPayloadAligned(std::span<const uint8_t> bytes) {
  return reinterpret_cast<std::uintptr_t>(bytes.data()) % kPayloadAlignment
         == 0;
}

// `bytes`, or a copy of them in `storage` where they do not start on a
// kPayloadAlignment boundary. A buffer nested in a request is only as aligned
// as what carries it: a [uint8] vector's data is 4-byte aligned within the
// request buffer, and a flexbuffer blob's only to the width of its length
// prefix, often 1 byte. The span returned is valid while both `bytes` and
// `storage` are.
inline std::span<const uint8_t> alignPayload(
    std::span<const uint8_t> bytes, std::vector<PayloadWord>& storage) {
  if (bytes.empty() or isPayloadAligned(bytes)) {
    return bytes;
  }
  storage.resize((bytes.size() + kPayloadAlignment - 1) / kPayloadAlignment);
  std::memcpy(storage.data(), bytes.data(), bytes.size());
  return {reinterpret_cast<const uint8_t*>(storage.data()), bytes.size()};
}

// The root table of the flatbuffer `payload` holds, which must already be
// aligned (see alignPayload).
inline const Table& payloadTableRoot(std::span<const uint8_t> payload) {
  assert(payload.empty() or isPayloadAligned(payload));
  return *GetAnyRoot(payload.data());
}

// The root of the flexbuffer `payload` holds, which must already be aligned
// (see alignPayload).
inline flexbuffers::Reference payloadFlexRoot(
    std::span<const uint8_t> payload) {
  assert(payload.empty() or isPayloadAligned(payload));
  return flexbuffers::GetRoot(payload.data(), payload.size());
}

// The vector `fieldDef` names in `table`, or null where the buffer stores no
// such vector, or no `table` at all.
template <typename VectorType>
inline const VectorType* getFieldVector(const Table* table,
                                        const reflection::Field* fieldDef) {
  return (table != nullptr)
             ? table->GetPointer<const VectorType*>(fieldDef->offset())
             : nullptr;
}

template <typename IntegerType>
inline const Vector<IntegerType>* getFieldVI(
    const Table* table, const reflection::Field* fieldDef) {
  return getFieldVector<Vector<IntegerType>>(table, fieldDef);
}

inline const Vector<Offset<Table>>* getFieldVT(
    const Table* table, const reflection::Field* fieldDef) {
  return getFieldVector<Vector<Offset<Table>>>(table, fieldDef);
}

inline const Vector<Offset<String>>* getFieldVS(
    const Table* table, const reflection::Field* fieldDef) {
  return getFieldVector<Vector<Offset<String>>>(table, fieldDef);
}

inline const VectorOfAny* getFieldVA(const Table* table,
                                     const reflection::Field* fieldDef) {
  return getFieldVector<VectorOfAny>(table, fieldDef);
}

// The discriminant of `fieldDef`'s union as `sourceTable` stores it.
inline uint8_t storedUnionMember(const reflection::Object* tableDef,
                                 const reflection::Field* fieldDef,
                                 const Table* sourceTable) {
  const auto* typeFieldDef = layout::discriminantField(tableDef, fieldDef);
  return (sourceTable != nullptr and typeFieldDef != nullptr)
             ? GetFieldI<uint8_t>(*sourceTable, *typeFieldDef)
             : uint8_t{0};
}

// The object, table or struct, the member of `fieldDef`'s union with
// discriminant `enumIndex` holds, or null where that member holds none: NONE,
// or a discriminant the union does not declare. Taken as the path carries it,
// so a value past a discriminant's 8 bits is undeclared rather than truncated
// to another.
inline const reflection::Object* getUnionMemberDef(
    const reflection::Schema* schema, const reflection::Field* fieldDef,
    uint32_t enumIndex) {
  const auto* member =
      layout::unionMemberType(schema, fieldDef->type()->index(), enumIndex);
  return member && member->base_type() == reflection::Obj
             ? layout::objectOf(schema, member)
             : nullptr;
}

// The table the member with discriminant `enumIndex` holds, as
// `getUnionMemberDef` answers it, or null for a member holding a struct as
// well: a struct member, which a schema generated for C++ alone may have, is
// copied whole and never edited.
inline const reflection::Object* getUnionTableDefFromEnumIndex(
    const reflection::Schema* schema, const reflection::Field* fieldDef,
    uint32_t enumIndex) {
  const auto* memberDef = getUnionMemberDef(schema, fieldDef, enumIndex);
  return (memberDef != nullptr and not memberDef->is_struct()) ? memberDef
                                                               : nullptr;
}

// An element of a vector of tables or of unions has to be SOME table: a
// vector of offsets has no way to store a missing one.
inline uoffset_t createEmptyTable(FlatBufferBuilder& fbb) {
  return fbb.EndTable(fbb.StartTable());
}

// A copy of `stored`, the value of the member of `fieldDef`'s union with
// discriminant `member`: a table copied deep, a struct as its bytes, a string
// as a string. The classify pass refuses a request that would copy a member
// the union does not declare, or a payload stored under NONE.
inline uoffset_t copyUnionMember(FlatBufferBuilder& fbb,
                                 const reflection::Schema* schema,
                                 const reflection::Field* fieldDef,
                                 uint32_t member, const Table* stored,
                                 BuildOptions build) {
  return copyUnionValue(fbb, schema, fieldDef->type()->index(), member, stored,
                        build);
}

inline uoffset_t createString(flatbuffers::FlatBufferBuilder& fbb,
                              std::string_view str, BuildOptions build) {
  return build.pool ? fbb.CreateSharedString(str).o : fbb.CreateString(str).o;
}

inline uoffset_t createString(flatbuffers::FlatBufferBuilder& fbb,
                              const flatbuffers::String* str,
                              BuildOptions build) {
  return createString(fbb, std::string_view(str->c_str(), str->size()), build);
}

inline uoffset_t createString(flatbuffers::FlatBufferBuilder& fbb,
                              const flexbuffers::String& str,
                              BuildOptions build) {
  return createString(fbb, std::string_view(str.c_str(), str.size()), build);
}

// The edit passes generate offsets in field order. Union vector tags
// precede their values. A scalar tag is written inline with its value.
inline void writeEditOffset(FlatBufferBuilder& fbb,
                            const reflection::Schema* schema,
                            const reflection::Object* object,
                            const reflection::Field* field, const Table* source,
                            std::span<const uoffset_t> offsets, size_t& index,
                            std::optional<uint8_t> newTag = {}) {
  const auto* type = field->type();
  if (type->base_type() == reflection::Union) {
    const auto* tag = layout::discriminantField(object, field);
    assert(newTag || source);
    const auto value = newTag ? *newTag : GetFieldI<uint8_t>(*source, *tag);
    writeInlineField(fbb, schema, tag, &value);
  } else if (type->element() == reflection::Union) {
    addFieldOffset(fbb, layout::discriminantField(object, field),
                   offsets[index++]);
  }
  addFieldOffset(fbb, field, offsets[index++]);
}

// Both operations carry the same fields but have distinct generated types.
struct WireWrite {
  const Vector<uint32_t>* offsets;
  const Vector<uint8_t>* payload;
  std::span<const uint8_t> bytes() const {
    return {payload->data(), payload->size()};
  }
};
inline WireWrite wireWrite(Operation type, const void* op) {
  if (type == Operation::Insert) {
    auto* insert = static_cast<const Insert*>(op);
    return {insert->offsets(), insert->payload()};
  }
  assert(type == Operation::Put);
  auto* put = static_cast<const Put*>(op);
  return {put->offsets(), put->payload()};
}

struct WritePayload {
  std::span<const uint8_t> bytes;
  bool inserting = false;
  // An enclosing vector on the path keeps its own length.
  bool insertsHere(reflection::BaseType kind,
                   std::span<const uint32_t> rest) const {
    return inserting && rest.size() == (kind == reflection::Union ? 2u : 1u);
  }
};

uoffset_t applyRequestPut(FlatBufferBuilder& fbb,
                          const reflection::Schema* schema,
                          const reflection::Object* tableDef,
                          const Table* sourceTable, WritePayload payload,
                          const std::span<const uint32_t> path,
                          BuildOptions build);
uoffset_t applyRequestDelete(FlatBufferBuilder& fbb,
                             const reflection::Schema* schema,
                             const reflection::Object* tableDef,
                             const Table* sourceTable,
                             std::span<const uint32_t> path, BuildOptions build,
                             uoffset_t scalarCount = 1);
std::span<const uint32_t> updatePath(std::span<const uint32_t> path);
bool canCreateTable(const reflection::Object* def,
                    const reflection::Field* written = nullptr);
uint8_t firstTableMember(const reflection::Schema* schema,
                         const reflection::Field* fieldDef);
uoffset_t copyStoredField(FlatBufferBuilder& fbb,
                          const reflection::Schema* schema,
                          const reflection::Object* tableDef,
                          const reflection::Field* fieldDef,
                          const Table* sourceTable, BuildOptions build);
OffsetVector<uoffset_t> applyRequestPut_GenerateOffsets(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const Table* sourceTable,
    WritePayload payload, std::span<const uint32_t> path, BuildOptions build);
void applyRequestPut_BuildTableField(
    flatbuffers::FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* sourceTable, std::span<const uint8_t> payload,
    std::span<const uint32_t> path,
    std::span<const flatbuffers::uoffset_t> offsets, size_t& offsetIndex);
using layout::fieldAtOffset;
ApplyOutcome classifyDelete(layout::FieldIndex& lookup,
                            const reflection::Schema* schema,
                            const reflection::Object* tableDef,
                            const Table* table, std::span<const uint32_t> path);
ApplyOutcome classifyPut(layout::FieldIndex& lookup,
                         const reflection::Schema* schema,
                         const reflection::Object* tableDef, const Table* table,
                         WritePayload payload, std::span<const uint32_t> path,
                         GrowthBudget budget);
std::span<const uint32_t> operationPath(const Vector<uint32_t>* offsets);
std::span<const uint8_t> operationPayload(const Put* put);
struct DecodedOperation {
  const Vector<uint32_t>* offsets = nullptr;
  const Patch* patch = nullptr;
  bool missingPayload = false;
};
DecodedOperation decodeOperation(Operation type, const void* op);
enum class ValidationPhase { Construction, Application };
bool wellFormed(layout::FieldIndex& lookup, const reflection::Schema* schema,
                const reflection::Object* objectDef, Operation type,
                const void* operation, ValidationPhase phase,
                std::optional<Error>* error);
fbrequest::ApplyResult applyRequestPatch(layout::FieldIndex& lookup,
                                         FlatBufferBuilder& fbb,
                                         const reflection::Schema* schema,
                                         const Table* sourceTable,
                                         const Patch* patch, BuildOptions build,
                                         GrowthBudget budget,
                                         std::vector<size_t>* failed);
}  // namespace fbrequest::detail
