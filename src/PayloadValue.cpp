#include "PayloadValue.hpp"

#include <vector>

#include "ElementIndex.hpp"
#include "flatbuffers/flatbuffers.h"

namespace fbrequest::detail {
using flatbuffers::IsScalar;
namespace {
// Whether `value` is a list of elements of a vector of `structDef`, each a
// map naming every member of the struct (see StructWrite::Complete), and no
// more of them than a flatbuffer holds.
bool structListFits(const reflection::Schema* schema,
                    const reflection::Object* structDef,
                    flexbuffers::Reference value) {
  if (not isList(value)
      or not structVectorCanHold(structDef, value.AsVector().size())) {
    return false;
  }
  const auto elements = value.AsVector();
  auto image = std::vector<uint8_t>(structDef->bytesize());
  for (size_t i = 0; i < elements.size(); i++) {
    if (not writeStructPayload(schema, structDef, image, {}, elements[i],
                               StructWrite::Complete)) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool payloadFits(const reflection::Schema* schema, const reflection::Type* type,
                 bool element, flexbuffers::Reference value, bool inserting,
                 std::span<const uint32_t> rest) {
  const auto baseType = element ? type->element() : type->base_type();
  switch (baseType) {
    case reflection::String:
      return value.IsString();
    case reflection::Obj: {
      const auto* objectDef = schema->objects()->Get(type->index());
      if (not objectDef->is_struct()) {
        return false;
      }
      auto image = std::vector<uint8_t>(objectDef->bytesize());
      return writeStructPayload(schema, objectDef, image, rest, value,
                                inserting ? StructWrite::Complete
                                : element ? StructWrite::Element
                                          : StructWrite::Field);
    }
    case reflection::Vector: {
      const auto elementType = type->element();
      if (elementType == reflection::Obj) {
        const auto* elementDef = schema->objects()->Get(type->index());
        return elementDef->is_struct()
               and structListFits(schema, elementDef, value);
      }
      if (IsScalar(elementType)) {
        // A whole vector may be empty, which an array may not.
        return isList(value)
               and (value.AsVector().size() == 0
                    or scalarListFits(value, elementType,
                                      value.AsVector().size()));
      }
      if (elementType != reflection::String or not isList(value)) {
        return false;
      }
      const auto elements = value.AsVector();
      for (size_t i = 0; i < elements.size(); i++) {
        if (not elements[i].IsString()) {
          return false;
        }
      }
      return true;
    }
    case reflection::Array:
      return IsScalar(type->element())
             and scalarListFits(value, type->element(), type->fixed_length());
    default:
      return scalarFits(value, baseType);
  }
}

}  // namespace fbrequest::detail
