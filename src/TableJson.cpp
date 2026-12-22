#include "TableJson.hpp"

#include <cmath>
#include <cstdint>
#include <memory>
#include <string_view>

#include "PayloadNumber.hpp"
#include "PayloadText.hpp"
#include "PayloadValue.hpp"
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
  bool embeddedBytes = false;

  // Validate first. Only touch verified bytes when restoring float values.
  bool object(const reflection::Object& def, Value token,
              uint8_t* bytes = nullptr) {
    if (!token.IsMap()) return false;
    const auto map = token.AsMap();
    const auto keys = map.Keys();
    const auto values = map.Values();
    for (size_t i = 0; i < keys.size(); ++i) {
      // Match the default parser policy of rejecting unknown fields.
      const auto* field = def.fields()->LookupByKey(keys[i].AsKey());
      if (!field) return false;
      const auto& type = *field->type();
      auto value = values[i];
      if (value.IsNull() && !field->required() && !def.is_struct()
          && (field->optional() || !IsScalar(type.base_type())))
        continue;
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
        if (kind == reflection::UByte && !embeddedBytes) {
          fbrequest::layout::attributeValue(field, "nested_flatbuffer",
                                            embeddedBytes);
          if (!embeddedBytes)
            fbrequest::layout::attributeValue(field, "flexbuffer",
                                              embeddedBytes);
        }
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
            if (data)
              flatbuffers::WriteScalar(
                  data, token.IsInt() ? static_cast<float>(token.AsInt64())
                                      : static_cast<float>(token.AsUInt64()));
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
  parser.error_.clear();
  parser.builder_.Clear();
  if (!parser.SetRootType(root.name()->c_str())) return false;
  flexbuffers::Builder tokens;
  if (!parseTableTokens(text, tokens)) return false;
  tokens.Finish();
  const auto value = flexbuffers::GetRoot(tokens.GetBuffer());
  TableTokens check{schema};
  if (!check.object(root, value) || !parser.ParseJson(text.data()))
    return false;
  if (!check.restoreFloats && !check.embeddedBytes) return true;
  auto* data = parser.builder_.GetBufferPointer();
  if (!verifyTableStructure(&schema, &root, {data, parser.builder_.GetSize()}))
    return false;
  return !check.restoreFloats
         || check.object(root, value,
                         flatbuffers::GetMutableRoot<uint8_t>(data));
}

}  // namespace fbrequest::detail
