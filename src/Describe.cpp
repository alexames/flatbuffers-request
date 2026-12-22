#include "fbrequest/Describe.hpp"

#include <charconv>
#include <cmath>

#include "ApplyInternal.hpp"
#include "ReflectionLayout.hpp"
#include "SchemaPath.hpp"
#include "TableJson.hpp"

namespace fbrequest {
namespace {
using namespace detail;

void appendText(const RequestDescription& description, std::string& out) {
  if (description.operation == Operation::Put
      || description.operation == Operation::Insert) {
    out += (description.operation == Operation::Insert ? "insert " : "put ")
           + description.path + " " + description.value;
  } else if (description.operation == Operation::Delete) {
    out += "delete " + description.path;
  } else {
    out += "patch ";
    if (!description.path.empty()) out += description.path + " ";
    out += '{';
    bool first = true;
    for (const auto& child : description.children) {
      if (!first) out += "; ";
      first = false;
      appendText(child, out);
    }
    out += '}';
  }
}

struct DescriptionLimit {};

struct Text {
  std::string& value;
  size_t& remaining;
  BuilderBudget* budget;

  void charge(size_t size) {
    if (size > remaining) throw DescriptionLimit{};
    remaining -= size;
  }
  void operator+=(std::string_view s) {
    charge(s.size());
    value += s;
  }
  void operator+=(char c) {
    charge(1);
    value += c;
  }
};

// Escape raw bytes too. Typed string puts can contain invalid UTF-8.
void quote(std::string_view value, Text& out) {
  constexpr std::string_view hex = "0123456789ABCDEF";
  out += '"';
  for (char byte : value) {
    const auto c = static_cast<unsigned char>(byte);
    if (c < ' ' || c > '~') {
      out += "\\x";
      out += hex[c >> 4];
      out += hex[c & 15];
    } else {
      if (c == '"' || c == '\\') out += '\\';
      out += static_cast<char>(c);
    }
  }
  out += '"';
}

template <typename T>
void numberText(T number, Text& out) {
  if (!std::isfinite(number)) {
    if (std::signbit(number)) out += '-';
    out += std::isnan(number) ? "nan" : "inf";
    return;
  }
  char buffer[64];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), number,
                                    std::chars_format::general);
  const std::string_view digits(buffer,
                                static_cast<size_t>(result.ptr - buffer));
  out += digits;
  if (digits.find_first_of(".eE") == std::string_view::npos) out += ".0";
}

// payloadFits has already checked every value against its destination.
void flexText(flexbuffers::Reference value, Text& out,
              const reflection::Schema& schema, const reflection::Type& type,
              bool element) {
  // A shortest decimal for a double at a float midpoint can land on
  // either side when read directly as float. Print the stored float.
  if ((element ? type.element() : type.base_type()) == reflection::Float) {
    numberText(asFloat32(value), out);
  } else if (value.IsString()) {
    const auto s = value.AsString();
    quote({s.c_str(), s.size()}, out);
  } else if (value.IsBool()) {
    out += value.AsBool() ? "true" : "false";
  } else if (value.IsInt()) {
    out += std::to_string(value.AsInt64());
  } else if (value.IsUInt()) {
    out += std::to_string(value.AsUInt64());
  } else if (value.IsFloat()) {
    numberText(value.AsDouble(), out);
  } else {
    const bool map = value.IsMap();
    const auto values = map ? value.AsMap().Values() : value.AsVector();
    out += map ? '{' : '[';
    for (size_t i = 0; i < values.size(); ++i) {
      if (i) out += ',';
      if (map) {
        const auto* key = value.AsMap().Keys()[i].AsKey();
        quote(key, out);
        out += ':';
        const auto* object = layout::objectOf(&schema, &type);
        const auto* field = object->fields()->LookupByKey(key);
        flexText(values[i], out, schema, *field->type(), false);
      } else {
        flexText(values[i], out, schema, type, true);
      }
    }
    out += map ? '}' : ']';
  }
}

// GenText rounds table floats. Walk verified fields and use round-trip
// precision at every depth, including inline structs and vector elements.
class TableText {
 public:
  const reflection::Schema& schema;
  Text& out;

  bool object(const reflection::Object& def, const uint8_t* bytes) {
    const auto* table =
        def.is_struct() ? nullptr : reinterpret_cast<const Table*>(bytes);
    out += '{';
    bool first = true;
    // A union discriminator must precede its value in FlatBuffers JSON.
    for (bool tags : {true, false}) {
      for (auto* field : *def.fields()) {
        if (layout::isDiscriminant(field) != tags) continue;
        const auto* data = table ? table->GetAddressOf(field->offset())
                                 : bytes + field->offset();
        if (!data) continue;
        if (!first) out += ',';
        first = false;
        quote(field->name()->string_view(), out);
        out += ':';
        if (!fieldText(def, table, *field, data)) return false;
      }
    }
    out += '}';
    return true;
  }

 private:
  bool fieldText(const reflection::Object& def, const Table* table,
                 const reflection::Field& field, const uint8_t* data) {
    const auto* type = field.type();
    const auto kind = type->base_type();
    const bool array = kind == reflection::Array;
    if (!array && kind != reflection::Vector && kind != reflection::Vector64) {
      uint8_t tag = 0;
      if (kind == reflection::Union)
        tag = table->GetField<uint8_t>(
            layout::discriminantField(&def, &field)->offset(), 0);
      if (kind == reflection::String)
        data = reinterpret_cast<const uint8_t*>(
            layout::storedString(table, &field));
      else if ((kind == reflection::Obj
                && !layout::objectOf(&schema, type)->is_struct())
               || (kind == reflection::Union && tag))
        data += flatbuffers::ReadScalar<uint32_t>(data);
      return value(*type, kind, data, tag);
    }
    const bool wide = layout::hasWideLength(&field);
    const auto* vector = array ? data : layout::storedVector(table, &field);
    const uint64_t size =
        array ? type->fixed_length() : layout::vectorLength(vector, wide);
    const auto* elements = vector + (array ? 0 : wide ? 8 : 4);
    const auto* tags =
        type->element() == reflection::Union
            ? table->GetPointer<const Vector<uint8_t>*>(
                  layout::discriminantField(&def, &field)->offset())
            : nullptr;
    const size_t stride = layout::elementSize(&schema, type);
    out += '[';
    for (uint64_t i = 0; i < size; ++i) {
      if (i) out += ',';
      const auto* item = elements + i * stride;
      const uint8_t tag = tags ? tags->Get(static_cast<uoffset_t>(i)) : 0;
      if (!layout::hasInlineElements(&schema, type) && (!tags || tag))
        item += flatbuffers::ReadScalar<uint32_t>(item);
      if (!value(*type, type->element(), item, tag)) return false;
    }
    out += ']';
    return true;
  }

  bool value(const reflection::Type& type, reflection::BaseType kind,
             const uint8_t* data, uint8_t tag) {
    switch (kind) {
      case reflection::Union: {
        if (!tag) {
          out += "null";
          return true;
        }
        const auto* member =
            layout::unionMemberType(&schema, type.index(), tag);
        return member && value(*member, member->base_type(), data, 0);
      }
      case reflection::UType: {
        const auto* member =
            schema.enums()->Get(type.index())->values()->LookupByKey(*data);
        if (!member) return false;
        quote(member->name()->string_view(), out);
        return true;
      }
      case reflection::Obj:
        return object(*layout::objectOf(&schema, &type), data);
      case reflection::String: {
        const auto* text = reinterpret_cast<const String*>(data);
        // Escape bounded chunks so even the temporary string stays small.
        // Never split a UTF-8 sequence between calls to EscapeString.
        auto rest = text->string_view();
        out += '"';
        std::string escaped;
        while (!rest.empty()) {
          size_t n = std::min<size_t>(rest.size(), 1024);
          while (n && n < rest.size() && (rest[n] & 0xc0) == 0x80) --n;
          escaped.clear();
          if (!n
              || !flatbuffers::EscapeString(rest.data(), n, &escaped, false,
                                            false))
            return false;
          out += std::string_view(escaped).substr(1, escaped.size() - 2);
          rest.remove_prefix(n);
        }
        out += '"';
        return true;
      }
      case reflection::Bool:
        out += *data ? "true" : "false";
        break;
      case reflection::ULong:
        out += std::to_string(flatbuffers::ReadScalar<uint64_t>(data));
        break;
      case reflection::Double:
        numberText(flatbuffers::ReadScalar<double>(data), out);
        break;
      case reflection::Float:
        numberText(flatbuffers::ReadScalar<float>(data), out);
        break;
      default:
        if (!IsScalar(kind)) return false;
        out += std::to_string(flatbuffers::GetAnyValueI(kind, data));
    }
    return true;
  }
};

// Compare stored fields and values after a JSON round trip. Use copies
// in a common field order, independent of vtable and string sharing.
flatbuffers::DetachedBuffer normalized(const reflection::Schema& schema,
                                       const reflection::Object& def,
                                       const uint8_t* bytes,
                                       BuilderBudget* budget) {
  FlatBufferBuilder b(1024, budget);
  auto offset =
      copyTableDeep(b, &schema, &def, GetAnyRoot(bytes), {false, budget});
  b.Finish(Offset<Table>(offset));
  return b.Release();
}

bool tableText(TableParser& parser, const reflection::Schema& schema,
               const reflection::Object& def, std::span<const uint8_t> bytes,
               Text& out) {
  std::vector<PayloadWord> storage;
  bytes = alignPayload(bytes, storage);
  if (!verifyTableBuffer(&schema, &def, bytes, {})) return false;
  const auto start = out.value.size();
  if (!TableText{schema, out}.object(
          def, reinterpret_cast<const uint8_t*>(GetAnyRoot(bytes.data())))
      || !parser.parse(def, std::string_view(out.value).substr(start)))
    return false;
  auto rebuilt = parser.bytes();
  if (!verifyTableBuffer(&schema, &def, {rebuilt.data(), rebuilt.size()}, {}))
    return false;
  auto a = normalized(schema, def, bytes.data(), out.budget);
  auto b = normalized(schema, def, rebuilt.data(), out.budget);
  return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

bool writeText(TableParser& parser, const Path& path, Operation type,
               const void* op, Text& out) {
  std::vector<PayloadWord> storage;
  const auto bytes = alignPayload(wireWrite(type, op).bytes(), storage);
  const auto* def = path.object();
  const bool table = def && !def->is_struct();
  if (table && path.type() != reflection::Vector)
    return tableText(parser, path.schema(), *def, bytes, out);
  if (bytes.empty() || !flexbuffers::VerifyBuffer(bytes.data(), bytes.size()))
    return false;
  const auto value = payloadFlexRoot(bytes);
  if (!table) {
    if (!payloadFits(&path.schema(), path.field().type(), path.isElement(),
                     value, type == Operation::Insert))
      return false;
    flexText(value, out, path.schema(), *path.field().type(), path.isElement());
    return true;
  }
  if (value.GetType() != flexbuffers::FBT_VECTOR) return false;
  const auto list = value.AsVector();
  out += '[';
  for (size_t i = 0; i < list.size(); ++i) {
    if (!list[i].IsBlob()) return false;
    const auto blob = list[i].AsBlob();
    if (i) out += ',';
    if (!tableText(parser, path.schema(), *def, {blob.data(), blob.size()},
                   out))
      return false;
  }
  out += ']';
  return true;
}

std::expected<RequestDescription, Error> describeOperation(
    TableParser& parser, const reflection::Schema& schema,
    const reflection::Object* scope, std::string prefix, Operation type,
    const void* op, size_t& remaining, BuilderBudget* budget) try {
  RequestDescription result{type, {}, {}, {}};
  const auto node = decodeOperation(type, op);
  auto target = validatePath(&schema, scope, type, operationPath(node.offsets),
                             nullptr, &result.path);
  if (!target) return std::unexpected(target.error());
  Text out{result.value, remaining, budget};
  out.charge(result.path.size());
  // Include exactly the punctuation and keywords emitted by appendText.
  switch (type) {
    case Operation::Put:
      out.charge(sizeof("put  ") - 1);
      break;
    case Operation::Insert:
      out.charge(sizeof("insert  ") - 1);
      break;
    case Operation::Delete:
      out.charge(sizeof("delete ") - 1);
      break;
    default:
      out.charge(sizeof("patch {}") - 1 + !result.path.empty());
  }
  if (!result.path.empty()) {
    if (!prefix.empty()) prefix += '.';
    prefix += result.path;
  }
  if (type == Operation::Put || type == Operation::Insert) {
    auto path = resolvePath(schema, prefix);
    if (!path || result.path.empty())
      return std::unexpected(
          Error{ErrorCode::InvalidPath, "put needs a named target"});
    if (!writeText(parser, *path, type, op, out)) {
      Error error{
          ErrorCode::InvalidValue,
          "invalid payload or value cannot be represented without loss"};
      error.path = result.path;
      return std::unexpected(std::move(error));
    }
  } else if (type == Operation::Patch) {
    const auto* patch = node.patch;
    for (uoffset_t i = 0; i < patch->updates()->size(); ++i) {
      if (i) out.charge(2);
      auto child = describeOperation(
          parser, schema, *target, prefix, patch->updates_type()->Get(i),
          patch->updates()->Get(i), remaining, budget);
      if (!child) {
        child.error().operations.insert(child.error().operations.begin(), i);
        return std::unexpected(std::move(child.error()));
      }
      result.children.push_back(std::move(*child));
    }
  }
  return result;
} catch (const DescriptionLimit&) {
  return std::unexpected(
      Error{ErrorCode::ResourceLimit, "description exceeds byte limit"});
} catch (const BuilderBudget::Exceeded&) {
  return std::unexpected(Error{ErrorCode::ResourceLimit,
                               "description builder exceeds byte limit"});
}
}  // namespace

std::string RequestDescription::format() const {
  std::string result;
  appendText(*this, result);
  return result;
}

std::expected<RequestDescription, Error> describe(
    const reflection::Schema& schema, RequestView request) {
  return describe(schema, request, {});
}

std::expected<RequestDescription, Error> describe(
    const reflection::Schema& schema, RequestView request,
    const Limits& limits) {
  if (auto error = detail::rootError(schema))
    return std::unexpected(std::move(*error));
  if (auto check = checkRequestLimits(schema, request, limits); !check)
    return std::unexpected(check.error());
  std::optional<Error> error;
  if (!detail::wellFormed(&schema, schema.root_table(), request.operation(),
                          request.serialized().operation(),
                          detail::ValidationPhase::Construction, &error)) {
    if (!error) error.emplace(ErrorCode::InvalidRequest, "malformed operation");
    detail::locateError(schema, request, *error);
    return std::unexpected(std::move(*error));
  }
  size_t remaining = limits.maxDescriptionBytes;
  auto construction = limits;
  construction.maxOutputBytes = remaining;
  BuilderBudget storage(construction);
  TableParser parser(schema, true, storage.active());
  return describeOperation(
      parser, schema, schema.root_table(), {}, request.operation(),
      request.serialized().operation(), remaining, storage.active());
}
}  // namespace fbrequest
