#include "StructPayload.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include "PayloadList.hpp"
#include "PayloadNumber.hpp"
#include "flatbuffers/flatbuffers.h"

namespace fbrequest::detail {
namespace {
using flatbuffers::GetTypeSize;
using flatbuffers::IsScalar;
void writeScalar(flexbuffers::Reference value, reflection::BaseType type,
                 std::span<uint8_t> at) {
  const auto bytes = scalarBytes(value, type);
  const auto size = GetTypeSize(type);
  if (at.size() >= size) {
    std::memcpy(at.data(), bytes.data(), size);
  }
}

// The member of `structDef` stored at `offset` bytes into it.
const reflection::Field* structFieldAtOffset(
    const reflection::Object* structDef, uint32_t offset) {
  for (const auto* fieldDef : *structDef->fields()) {
    if (fieldDef->offset() == offset) {
      return fieldDef;
    }
  }
  return nullptr;
}

// A verified wire map may still name the same member twice. Check field
// identity independently of the order in which its keys were encoded.
class StructMembers {
 public:
  explicit StructMembers(const reflection::Object& def) : def_(def) {}
  const reflection::Field* take(const char* key) {
    const auto* field = def_.fields()->LookupByKey(key);
    if (!field || std::ranges::find(named_, field->offset()) != named_.end())
      return nullptr;
    named_.push_back(field->offset());
    return field;
  }

 private:
  const reflection::Object& def_;
  std::vector<uint16_t> named_;
};

bool writeStructMap(const reflection::Schema* schema,
                    const reflection::Object* structDef,
                    std::span<uint8_t> image, flexbuffers::Map map) {
  const auto keys = map.Keys();
  const auto values = map.Values();
  // Bound duplicate checks by the number of declared members.
  if (!keys.size() || keys.size() > structDef->fields()->size()) return false;
  StructMembers members(*structDef);
  for (size_t i = 0; i < keys.size(); i++) {
    const auto* fieldDef = members.take(keys[i].AsKey());
    if (fieldDef == nullptr) {
      return false;
    }
    const auto memberOffset = uint32_t{fieldDef->offset()};
    if (not writeStructPayload(schema, structDef, image,
                               std::span{&memberOffset, 1}, values[i])) {
      return false;
    }
  }
  return true;
}

// The body of writeStructVectorPayload, which see; recursive for a nested
// struct.
bool writeWholeStruct(const reflection::Schema* schema,
                      const reflection::Object* structDef,
                      std::span<uint8_t> image, flexbuffers::Reference value) {
  if (not value.IsMap()) {
    return false;
  }
  const auto map = value.AsMap();
  const auto keys = map.Keys();
  const auto values = map.Values();
  const auto* fields = structDef->fields();
  if (keys.size() != fields->size()) {
    return false;
  }
  StructMembers members(*structDef);
  for (size_t i = 0; i < keys.size(); i++) {
    const auto* fieldDef = members.take(keys[i].AsKey());
    if (!fieldDef || fieldDef->offset() >= image.size()) return false;
    const auto at = image.subspan(fieldDef->offset());
    const auto* type = fieldDef->type();
    const auto member = values[i];
    if (type->base_type() == reflection::Obj) {
      const auto* nested = schema->objects()->Get(type->index());
      if (not writeWholeStruct(schema, nested, at.first(nested->bytesize()),
                               member)) {
        return false;
      }
      continue;
    }
    if (type->base_type() == reflection::Array) {
      const auto elementType = type->element();
      const auto length = size_t{type->fixed_length()};
      // An array of structs is refused here as writeStructPayload refuses
      // one: no element of one is written.
      if (not IsScalar(elementType)
          or not scalarListFits(member, elementType, length)
          or member.AsVector().size() != length) {
        return false;
      }
      const auto elements = member.AsVector();
      const auto elementSize = GetTypeSize(elementType);
      for (size_t j = 0; j < length; j++) {
        writeScalar(elements[j], elementType, at.subspan(j * elementSize));
      }
      continue;
    }
    if (not scalarFits(member, type->base_type())) {
      return false;
    }
    writeScalar(member, type->base_type(), at);
  }
  return true;
}

}  // namespace

bool writeStructPayload(const reflection::Schema* schema,
                        const reflection::Object* structDef,
                        std::span<uint8_t> image,
                        std::span<const uint32_t> path,
                        flexbuffers::Reference value) {
  if (path.empty()) {
    return value.IsMap()
           and writeStructMap(schema, structDef, image, value.AsMap());
  }
  const auto* fieldDef = structFieldAtOffset(structDef, path.front());
  if (fieldDef == nullptr or fieldDef->offset() >= image.size()) {
    return false;
  }
  auto at = image.subspan(fieldDef->offset());
  const auto baseType = fieldDef->type()->base_type();
  const auto rest = path.subspan(1);

  if (baseType == reflection::Obj) {
    const auto* nested = schema->objects()->Get(fieldDef->type()->index());
    return writeStructPayload(schema, nested, at.first(nested->bytesize()),
                              rest, value);
  }
  if (baseType == reflection::Array) {
    const auto elementType = fieldDef->type()->element();
    if (not IsScalar(elementType)) {
      // An array of structs: `GetTypeSize` answers a pointer's width for one,
      // not the struct's, so every element would be written at the wrong
      // stride.
      return false;
    }
    const auto elementSize = GetTypeSize(elementType);
    const auto length = size_t{fieldDef->type()->fixed_length()};
    if (rest.empty()) {
      // A shorter array leaves the elements it does not reach.
      if (not scalarListFits(value, elementType, length)) {
        return false;
      }
      const auto elements = value.AsVector();
      for (size_t i = 0; i < elements.size(); i++) {
        writeScalar(elements[i], elementType, at.subspan(i * elementSize));
      }
      return true;
    }
    const auto index = size_t{rest.front()};
    if (index >= length or rest.size() != 1
        or not scalarFits(value, elementType)) {
      return false;
    }
    writeScalar(value, elementType, at.subspan(index * elementSize));
    return true;
  }
  if (not rest.empty() or not scalarFits(value, baseType)) {
    return false;
  }
  writeScalar(value, baseType, at);
  return true;
}

bool writeStructElementPayload(const reflection::Schema* schema,
                               const reflection::Object* structDef,
                               std::span<uint8_t> image,
                               std::span<const uint32_t> path,
                               flexbuffers::Reference value) {
  if (path.empty() and value.IsMap() and value.AsMap().size() == 0) {
    return true;
  }
  return writeStructPayload(schema, structDef, image, path, value);
}

bool writeStructVectorPayload(const reflection::Schema* schema,
                              const reflection::Object* structDef,
                              std::span<uint8_t> image,
                              flexbuffers::Reference value) {
  return writeWholeStruct(schema, structDef, image, value);
}

}  // namespace fbrequest::detail
