#include "fbrequest/Describe.hpp"

#include <charconv>
#include <cmath>

#include "ApplyInternal.hpp"

namespace fbrequest {
namespace {
using namespace detail;

void appendText(const RequestDescription& description, std::string& out) {
  if (description.operation == Operation::Put) {
    out += "put " + description.path + " " + description.value;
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

// Escape raw bytes too. Typed string puts can contain invalid UTF-8.
void quote(std::string_view value, std::string& out) {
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

// payloadFits has already checked every value against its destination.
void flexText(flexbuffers::Reference value, std::string& out) {
  if (value.IsString()) {
    const auto s = value.AsString();
    quote({s.c_str(), s.size()}, out);
  } else if (value.IsBool()) {
    out += value.AsBool() ? "true" : "false";
  } else if (value.IsInt()) {
    out += std::to_string(value.AsInt64());
  } else if (value.IsUInt()) {
    out += std::to_string(value.AsUInt64());
  } else if (value.IsFloat()) {
    const double number = value.AsDouble();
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
  } else {
    const bool map = value.IsMap();
    const auto values = map ? value.AsMap().Values() : value.AsVector();
    out += map ? '{' : '[';
    for (size_t i = 0; i < values.size(); ++i) {
      if (i) out += ',';
      if (map) {
        quote(value.AsMap().Keys()[i].AsKey(), out);
        out += ':';
      }
      flexText(values[i], out);
    }
    out += map ? '}' : ']';
  }
}

// JSON generation can round floats or lose stored defaults. Compare copies
// in a common field order, independent of vtable and string sharing.
ByteBuffer normalized(const reflection::Schema& schema,
                      const reflection::Object& def, const uint8_t* bytes) {
  FlatBufferBuilder b;
  auto offset = copyTableDeep(b, &schema, &def, GetAnyRoot(bytes), false);
  b.Finish(Offset<Table>(offset));
  return {b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize()};
}

bool tableText(const reflection::Schema& schema, const reflection::Object& def,
               std::span<const uint8_t> bytes, std::string& out) {
  std::vector<PayloadWord> storage;
  bytes = alignPayload(bytes, storage);
  if (!verifyTableBuffer(&schema, &def, bytes, {})) return false;
  Parser parser;
  parser.opts.strict_json = true;
  parser.opts.indent_step = -1;
  parser.opts.json_nested_flatbuffers = false;
  parser.opts.json_nested_flexbuffers = false;
  std::string json;
  if (!parser.Deserialize(&schema) || !parser.SetRootType(def.name()->c_str())
      || flatbuffers::GenText(parser, bytes.data(), &json)
      || !parser.ParseJson(json.c_str()))
    return false;
  auto rebuilt = parser.builder_.GetBufferSpan();
  if (!verifyTableBuffer(&schema, &def, {rebuilt.data(), rebuilt.size()}, {})
      || normalized(schema, def, bytes.data())
             != normalized(schema, def, rebuilt.data()))
    return false;
  out += json;
  return true;
}

bool putText(const Path& path, const Put& put, std::string& out) {
  std::vector<PayloadWord> storage;
  const auto bytes = alignPayload(operationPayload(&put), storage);
  const auto* def = path.object();
  const bool table = def && !def->is_struct();
  if (table && path.type() != reflection::Vector)
    return tableText(path.schema(), *def, bytes, out);
  if (bytes.empty() || !flexbuffers::VerifyBuffer(bytes.data(), bytes.size()))
    return false;
  const auto value = payloadFlexRoot(bytes);
  if (!table) {
    if (!payloadFits(&path.schema(), path.field().type(), path.isElement(),
                     value))
      return false;
    flexText(value, out);
    return true;
  }
  if (value.GetType() != flexbuffers::FBT_VECTOR) return false;
  const auto list = value.AsVector();
  out += '[';
  for (size_t i = 0; i < list.size(); ++i) {
    if (!list[i].IsBlob()) return false;
    const auto blob = list[i].AsBlob();
    if (i) out += ',';
    if (!tableText(path.schema(), *def, {blob.data(), blob.size()}, out))
      return false;
  }
  out += ']';
  return true;
}

std::expected<RequestDescription, Error> describeOperation(
    const reflection::Schema& schema, const reflection::Object* scope,
    std::string prefix, Operation type, const void* op) {
  RequestDescription result{type, {}, {}, {}};
  const auto* offsets =
      type == Operation::Put      ? static_cast<const Put*>(op)->offsets()
      : type == Operation::Delete ? static_cast<const Delete*>(op)->offsets()
                                  : static_cast<const Patch*>(op)->offsets();
  auto target = validatePath(&schema, scope, type, operationPath(offsets),
                             nullptr, &result.path);
  if (!target) return std::unexpected(target.error());
  if (!result.path.empty()) {
    if (!prefix.empty()) prefix += '.';
    prefix += result.path;
  }
  if (type == Operation::Put) {
    auto path = resolvePath(schema, prefix);
    if (!path || result.path.empty())
      return std::unexpected(
          Error{ErrorCode::InvalidPath, "put needs a named target"});
    if (!putText(*path, *static_cast<const Put*>(op), result.value)) {
      Error error{
          ErrorCode::InvalidValue,
          "invalid payload or value cannot be represented without loss"};
      error.path = result.path;
      return std::unexpected(std::move(error));
    }
  } else if (type == Operation::Patch) {
    const auto* patch = static_cast<const Patch*>(op);
    for (uoffset_t i = 0; i < patch->updates()->size(); ++i) {
      auto child = describeOperation(schema, *target, prefix,
                                     patch->updates_type()->Get(i),
                                     patch->updates()->Get(i));
      if (!child) {
        child.error().operations.insert(child.error().operations.begin(), i);
        return std::unexpected(std::move(child.error()));
      }
      result.children.push_back(std::move(*child));
    }
  }
  return result;
}
}  // namespace

std::string RequestDescription::format() const {
  std::string result;
  appendText(*this, result);
  return result;
}

std::expected<RequestDescription, Error> describe(
    const reflection::Schema& schema, RequestView request) {
  if (!schema.root_table() || schema.root_table()->is_struct())
    return std::unexpected(
        Error{ErrorCode::InvalidSchema, "schema needs a root table"});
  if (auto check = checkRequestLimits(schema, request, {}); !check)
    return std::unexpected(check.error());
  std::optional<Error> error;
  if (!detail::wellFormed(&schema, schema.root_table(), request.operation(),
                          request.serialized().operation(), &error)) {
    if (!error) error.emplace(ErrorCode::InvalidRequest, "malformed operation");
    detail::locateError(schema, request, *error);
    return std::unexpected(std::move(*error));
  }
  return describeOperation(schema, schema.root_table(), {}, request.operation(),
                           request.serialized().operation());
}
}  // namespace fbrequest
