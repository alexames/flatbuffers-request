#include "TableJson.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "PayloadList.hpp"
#include "PayloadNumber.hpp"
#include "PayloadText.hpp"
#include "ReflectionLayout.hpp"
#include "TableCopy.hpp"
#include "flatbuffers/flatbuffers.h"

namespace fbrequest::detail {
namespace {
using flatbuffers::IsScalar;
// Preserve the incoming token kinds until the scalar checks have run.
// FlatBuffers' JSON reader otherwise accepts strings as numbers, nonzero
// integers as true and overflowing finite floats as infinity.
struct TableTokens {
  const reflection::Schema& schema;
  using Value = flexbuffers::Reference;

  bool restoreFloats = false;
  const reflection::Object* oversized = nullptr;

  // Validate first. Only touch verified bytes when restoring float values.
  bool object(const reflection::Object& def, Value token,
              uint8_t* bytes = nullptr) {
    if (!token.IsMap()) return false;
    const auto map = token.AsMap();
    const auto keys = map.Keys();
    const auto values = map.Values();
    JsonTableSize size(def);
    for (size_t i = 0; i < keys.size(); ++i) {
      // Match the default parser policy of rejecting unknown fields.
      const auto* field = def.fields()->LookupByKey(keys[i].AsKey());
      if (!field) return false;
      const auto& type = *field->type();
      auto value = values[i];
      if (value.IsNull() && !field->required() && !def.is_struct()
          && (field->optional() || !IsScalar(type.base_type())))
        continue;
      // ParseJson only asserts that a table fits, so bound it beforehand.
      if (!def.is_struct() && !size.add(schema, *field)) {
        oversized = &def;
        return false;
      }
      const bool list = type.base_type() == reflection::Vector
                        || type.base_type() == reflection::Vector64
                        || type.base_type() == reflection::Array;
      const auto kind = list ? type.element() : type.base_type();
      Value tags;
      if (kind == reflection::Union) {
        const auto* tag = fbrequest::layout::discriminantField(&def, field);
        if (!tag) return false;
        tags = map[tag->name()->c_str()];
      }
      uint8_t* data = nullptr;
      if (bytes) {
        data = def.is_struct()
                   ? bytes + field->offset()
                   : reinterpret_cast<flatbuffers::Table*>(bytes)->GetAddressOf(
                         field->offset());
      }
      if (list) {
        if (!isList(value)) return false;
        auto elements = value.AsVector();
        if (kind == reflection::Union
            && (!isList(tags) || tags.AsVector().size() != elements.size()))
          return false;
        if (data && type.base_type() != reflection::Array) {
          const bool wide = fbrequest::layout::hasWideLength(field);
          data += field->offset64() ? flatbuffers::ReadScalar<uint64_t>(data)
                                    : flatbuffers::ReadScalar<uint32_t>(data);
          if (fbrequest::layout::vectorLength(data, wide) != elements.size())
            return false;
          data += wide ? 8 : 4;
        }
        const auto stride = fbrequest::layout::elementSize(&schema, &type);
        for (size_t j = 0; j < elements.size(); ++j) {
          if (!fits(type, kind, elements[j], data ? data + j * stride : nullptr,
                    kind == reflection::Union ? tags.AsVector()[j] : Value{}))
            return false;
        }
      } else if (!fits(type, kind, value, data, tags))
        return false;
    }
    return true;
  }

  bool fits(const reflection::Type& type, reflection::BaseType kind,
            Value token, uint8_t* data, Value tag) {
    switch (kind) {
      case reflection::Obj: {
        const auto* def = fbrequest::layout::objectOf(&schema, &type);
        if (data && !def->is_struct())
          data += flatbuffers::ReadScalar<uint32_t>(data);
        return object(*def, token, data);
      }
      case reflection::String:
        return token.IsString();
      case reflection::UType:
        return token.IsString() || scalarFits(token, reflection::UByte);
      case reflection::Union: {
        const auto* members = schema.enums()->Get(type.index())->values();
        const reflection::EnumVal* selected = nullptr;
        if (tag.IsString()) {
          for (const auto* member : *members) {
            if (member->name()->string_view() == tag.AsString().str()) {
              selected = member;
              break;
            }
          }
        } else if (scalarFits(tag, reflection::UByte)) {
          selected = members->LookupByKey(tag.AsUInt8());
        }
        if (!selected || !selected->union_type()) return false;
        const auto& member = *selected->union_type();
        if (member.base_type() == reflection::None) return token.IsNull();
        if (data && member.base_type() == reflection::Obj
            && fbrequest::layout::objectOf(&schema, &member)->is_struct())
          data += flatbuffers::ReadScalar<uint32_t>(data);
        return fits(member, member.base_type(), token, data, {});
      }
      case reflection::Float:
      case reflection::Double:
        if (token.IsBlob()) {
          const auto digits = token.AsBlob();
          const std::string_view text(
              reinterpret_cast<const char*>(digits.data()), digits.size());
          if (kind == reflection::Double)
            return readFinite<double>(text).has_value();
          auto rounded = readFinite<float>(text);
          if (!rounded) return false;
          // ParseJson may convert through double even when the target is
          // float. Restore the single-rounded value in its private buffer.
          restoreFloats = true;
          if (data) flatbuffers::WriteScalar(data, *rounded);
          return true;
        }
        if (kind == reflection::Float && (token.IsInt() || token.IsUInt())) {
          // Integers beyond double precision can also be rounded twice.
          const auto value = token.AsDouble();
          if (std::abs(value) >= 0x1p53) {
            restoreFloats = true;
            if (data) flatbuffers::WriteScalar(data, asFloat32(token));
          }
        }
        if (token.IsFloat() && std::isnan(token.AsDouble())
            && std::signbit(token.AsDouble())) {
          restoreFloats = true;
          if (data) {
            if (kind == reflection::Float)
              flatbuffers::WriteScalar(data,
                                       static_cast<float>(token.AsDouble()));
            else
              flatbuffers::WriteScalar(data, token.AsDouble());
          }
        }
        return scalarFits(token, kind);
      default:
        if (token.IsString() && type.index() >= 0) {
          // A declared constant already fits its schema's underlying type.
          // The JSON parser does the conversion and enforces its range.
          const auto name = token.AsString().str();
          for (const auto* member :
               *schema.enums()->Get(type.index())->values())
            if (name == member->name()->string_view()) return true;
          return false;
        }
        return scalarFits(token, kind);
    }
  }
};

// Load a schema. Deserialize takes the index of a vector64's struct for the
// index of an enum. It fails if there are too few enums, and otherwise leaves
// the struct unset, which crashes when a value is parsed.
bool loadSchema(flatbuffers::Parser& parser, const reflection::Schema& schema) {
  const auto objects = schema.objects()->size();
  const auto enums = schema.enums()->size();
  flatbuffers::uoffset_t end = 0;
  for (const auto* object : *schema.objects()) {
    for (const auto* field : *object->fields()) {
      const auto& type = *field->type();
      if (type.base_type() != reflection::Vector64
          || type.element() != reflection::Obj)
        continue;
      const auto index = static_cast<flatbuffers::uoffset_t>(type.index());
      if (index >= objects) return false;
      end = std::max(end, index + 1);
    }
  }
  if (!end) return parser.Deserialize(&schema);

  // Placeholders satisfy the bounds check. They come first and shift the real
  // enums, so every index has to be resolved again afterwards. No compiled
  // schema has names like theirs. A duplicate would be freed twice.
  constexpr char kPlaceholder = '#';
  const auto added = end > enums ? end - enums : 0;
  for (const auto* declared : *schema.enums())
    if (declared->name()->string_view().starts_with(kPlaceholder)) return false;
  for (flatbuffers::uoffset_t i = 0; i < added; ++i)
    parser.enums_.Add(kPlaceholder + std::to_string(i),
                      new flatbuffers::EnumDef);
  if (!parser.Deserialize(&schema)) return false;

  // False if the index is out of range.
  const auto resolve = [&](const reflection::Type& type,
                           flatbuffers::Type& loaded) {
    if (type.index() < 0) return true;
    const auto index = static_cast<flatbuffers::uoffset_t>(type.index());
    const auto base = type.base_type();
    const auto series = base == reflection::Vector
                        || base == reflection::Vector64
                        || base == reflection::Array;
    const auto object = (series ? type.element() : base) == reflection::Obj;
    if (index >= (object ? objects : enums)) return false;
    loaded.struct_def = object ? parser.structs_.vec[index] : nullptr;
    loaded.enum_def = object ? nullptr : parser.enums_.vec[added + index];
    return true;
  };
  for (flatbuffers::uoffset_t i = 0; i < objects; ++i) {
    const auto& fields = parser.structs_.vec[i]->fields;
    for (const auto* field : *schema.objects()->Get(i)->fields())
      if (!resolve(*field->type(),
                   fields.Lookup(field->name()->str())->value.type))
        return false;
  }
  for (flatbuffers::uoffset_t i = 0; i < enums; ++i)
    if (!resolve(*schema.enums()->Get(i)->underlying_type(),
                 parser.enums_.vec[added + i]->underlying_type))
      return false;
  return true;
}

// The JSON parser pads a vector64 for a 32-bit length but writes a 64-bit
// one, which can leave a gap before the elements. Aligning them to the length
// closes it.
void alignWideVector(flatbuffers::FieldDef& field) {
  constexpr int kLengthSize = 8;
  auto* align = field.attributes.Lookup("force_align");
  if (!align) {
    align = new flatbuffers::Value;
    field.attributes.Add("force_align", align);
  }
  // Base 0 accepts the hexadecimal values that the parser does.
  if (flatbuffers::StringToInt(align->constant.c_str(), 0) < kLengthSize)
    align->constant = std::to_string(kLengthSize);
}

bool prepareTableParser(flatbuffers::Parser& parser,
                        const reflection::Schema& schema) {
  if (!loadSchema(parser, schema)) return false;
  // Reconstructed schema defaults can lose precision. Even exact equality
  // would conflate the two signs of zero. Keep every supplied scalar.
  parser.builder_.ForceDefaults(true);
  for (auto* object : parser.structs_.vec) {
    // FlatBuffers sorts vectors of keyed objects while parsing JSON. Request
    // indices address the supplied order, including temporary inversions.
    // Disable sorting only on the parser's private schema. The checked editor
    // still uses the original reflection metadata to enforce key order on the
    // final result.
    object->has_key = false;
    for (auto* field : object->fields.vec) {
      // Preserve byte vectors verbatim. Otherwise the JSON parser may
      // serialize the array itself as a new embedded document.
      field->nested_flatbuffer = nullptr;
      field->flexbuffer = false;
      if (field->value.type.base_type == flatbuffers::BASE_TYPE_VECTOR64)
        alignWideVector(*field);
    }
  }
  return true;
}
}  // namespace

bool TableParser::parse(const reflection::Object& root, std::string_view text) {
  const auto& schema = schema_;
  if (!parser_) {
    parser_ = std::make_unique<flatbuffers::Parser>();
    if (allocator_) {
      flatbuffers::FlatBufferBuilder builder(1024, allocator_);
      parser_->builder_.Swap(builder);
    }
    parser_->opts.require_json_eof = requireEnd_;
    if (!prepareTableParser(*parser_, schema)) return false;
  }
  // ParseJson resets the input cursor. A failure ends this call's traversal.
  auto& parser = *parser_;
  oversized_ = nullptr;
  parser.error_.clear();
  parser.builder_.Clear();
  if (!parser.SetRootType(root.name()->c_str())) return false;
  flexbuffers::Builder tokens;
  if (!parseTableTokens(text, tokens)) return false;
  tokens.Finish();
  const auto value = flexbuffers::GetRoot(tokens.GetBuffer());
  TableTokens check{schema};
  const bool valid = check.object(root, value);
  oversized_ = check.oversized;
  if (!valid || !parser.ParseJson(text.data())) return false;
  // Apply the same structural and copy-fidelity checks as Value::table.
  // ParseJson can store a nonempty union tag without a matching value.
  auto* data = parser.builder_.GetBufferPointer();
  if (!verifyTableBuffer(&schema, &root, {data, parser.builder_.GetSize()}, {}))
    return false;
  return !check.restoreFloats
         || check.object(root, value,
                         flatbuffers::GetMutableRoot<uint8_t>(data));
}

}  // namespace fbrequest::detail
