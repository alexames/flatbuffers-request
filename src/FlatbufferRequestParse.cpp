#include <algorithm>
#include <optional>
#include <span>
#include <string>

#include "PayloadValue.hpp"
#include "RequestApply.hpp"
#include "SchemaPath.hpp"
#include "StringScan.hpp"
#include "TableJson.hpp"
#include "fbrequest/Parse.hpp"
#include "fbrequest/Tokens.hpp"
#include "flatbuffers/flatbuffers.h"
#include "flatbuffers/reflection.h"

using fbrequest::detail::advanceOver;
using fbrequest::detail::advanceOverIndex;
using fbrequest::detail::checkRequestLimits;
using fbrequest::detail::parseFlexValue;
using fbrequest::detail::payloadFits;
using fbrequest::detail::skipWhitespace;
using fbrequest::detail::TableParser;
using fbrequest::detail::takeItems;
using fbrequest::wire::CreateDelete;
using fbrequest::wire::CreatePatch;
using fbrequest::wire::CreateRequest;
using fbrequest::wire::Delete;
using fbrequest::wire::FinishRequestBuffer;
using fbrequest::wire::Operation;
using fbrequest::wire::Patch;
using flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;
using flatbuffers::Vector;

namespace {

struct ParseContext {
  const char* begin;
  const fbrequest::Limits& limits;
  TableParser tables;
  size_t operations = 0;
  fbrequest::Error error{fbrequest::ErrorCode::InvalidRequest,
                         "invalid request"};
  void at(std::string_view rest, fbrequest::ErrorCode code,
          const char* message) {
    error.position = static_cast<size_t>(rest.data() - begin);
    error.code = code;
    error.message = message;
  }
};

// Forward declarations for the mutual recursion between patch parsing and the
// generic operation parser (a patch's updates are themselves operations).
std::optional<Offset<void>> parseFlatbufferOperation(
    FlatBufferBuilder& fbb, std::string_view* requestString,
    Operation operation, const reflection::Schema* schema,
    ParseContext& context, const reflection::Object* startObject = nullptr);
std::optional<Operation> parseFlatbufferOperationEnum(
    std::string_view* requestString);

std::optional<fbrequest::detail::SchemaPath> parseEditPath(
    const reflection::Schema& schema, const reflection::Object* start,
    std::string_view& text, Operation operation, ParseContext& context) {
  skipWhitespace(text);
  const auto* scope = start ? start : schema.root_table();
  const auto pathText = text;
  auto path = fbrequest::detail::resolveSteps(schema, *scope, text);
  if (!path) {
    context.error.path = std::move(path.error().path);
    context.at(pathText.substr(path.error().position.value_or(0)),
               fbrequest::ErrorCode::InvalidPath, path.error().message.c_str());
    return std::nullopt;
  }
  auto target =
      fbrequest::detail::validatePath(&schema, scope, operation, path->offsets);
  if (!target) {
    context.error.code = target.error().code;
    context.error.message = target.error().message;
    return std::nullopt;
  }
  return std::move(*path);
}

std::optional<Offset<Vector<uint8_t>>> parseFlatbufferPut_ParseVector(
    FlatBufferBuilder& fbb, std::string_view* requestString,
    TableParser& parser, const reflection::Object& root) {
  if (!advanceOver(*requestString, "[")) return std::nullopt;
  auto flexBuilder = flexbuffers::Builder{};
  auto start = flexBuilder.StartVector();
  const auto parsed = takeItems(*requestString, ']', [&] {
    if (!parser.parse(root, *requestString)) return false;
    requestString->remove_prefix(parser.consumed());
    auto span = parser.bytes();
    flexBuilder.Blob(span.data(), span.size());
    return true;
  });
  if (!parsed) return std::nullopt;
  flexBuilder.EndVector(start, false, false);
  flexBuilder.Finish();
  return fbb.CreateVector(flexBuilder.GetBuffer());
}

std::optional<Offset<Vector<uint8_t>>> parseFlatbufferPut_ParseTable(
    FlatBufferBuilder& fbb, std::string_view* requestString,
    TableParser& parser, const reflection::Object& root) {
  if (!parser.parse(root, *requestString)) return std::nullopt;
  requestString->remove_prefix(parser.consumed());
  auto bytes = parser.bytes();
  return fbb.CreateVector(bytes.data(), bytes.size());
}

std::optional<Offset<Vector<uint8_t>>> parseFlatbufferPut_ParsePrimitive(
    FlatBufferBuilder& fbb, std::string_view* requestString,
    const reflection::Schema* schema, const reflection::Type* type,
    bool elementInVector, bool inserting) {
  auto flexBuilder = flexbuffers::Builder{};
  // Advances past the payload so a caller (e.g. a patch's update list) can
  // continue parsing after it.
  if (not parseFlexValue(*requestString, flexBuilder, *schema, *type,
                         elementInVector)) {
    return std::nullopt;
  }
  flexBuilder.Finish();
  const auto& payload = flexBuilder.GetBuffer();
  // The payload has to be a value of the kind its target holds, in its
  // range, and a struct or an array in one has to take it whole. An enum
  // name was already replaced by its value, since apply would read a string
  // as a number, which answers 0 for every name.
  if (not payloadFits(schema, type, elementInVector,
                      flexbuffers::GetRoot(payload), inserting)) {
    return std::nullopt;
  }
  return fbb.CreateVector(payload);
}

std::optional<Offset<void>> parseWrite(FlatBufferBuilder& fbb,
                                       std::string_view* requestString,
                                       const reflection::Schema* schema,
                                       const reflection::Object* startObject,
                                       ParseContext& context,
                                       Operation operation) {
  auto path =
      parseEditPath(*schema, startObject, *requestString, operation, context);
  if (!path) return std::nullopt;
  const auto before = requestString->size();
  skipWhitespace(*requestString);
  if (requestString->empty() || requestString->starts_with(';')
      || requestString->starts_with('}')) {
    context.at(*requestString, fbrequest::ErrorCode::InvalidValue,
               "missing value");
    return std::nullopt;
  }
  if (requestString->size() == before) return std::nullopt;
  auto offsets = fbb.CreateVector(path->offsets);
  const auto* type = path->field->type();
  const auto* typeObject = path->object;
  const bool elementInVector = path->element;
  context.at(*requestString, fbrequest::ErrorCode::InvalidValue,
             "value does not match the field type or range");
  assert(not elementInVector or type->base_type() == reflection::Vector
         or type->base_type() == reflection::Array);

  // The payload is parsed AGAINST the schema exactly when the path resolved
  // to a table: a table, a union member, or a vector of either. Reading
  // `type->index()` instead would say yes for an enum-typed scalar as well,
  // since its type names the enum, and the path parser leaves no object for
  // one to be parsed against. Everything else -- scalars, enums, strings,
  // structs, and vectors of any of them -- is a flexbuffer payload. A struct
  // is carried as a flexbuffer map: it has no vtable to build, the apply
  // writes its members into a fixed-size image by name, and the table parser
  // would need it as a root type, which a struct cannot be.
  std::optional<Offset<Vector<uint8_t>>> payload;
  if (typeObject && !typeObject->is_struct()) {
    if (type->base_type() == reflection::Vector && !elementInVector)
      payload = parseFlatbufferPut_ParseVector(fbb, requestString,
                                               context.tables, *typeObject);
    else
      payload = parseFlatbufferPut_ParseTable(fbb, requestString,
                                              context.tables, *typeObject);
  } else {
    payload = parseFlatbufferPut_ParsePrimitive(fbb, requestString, schema,
                                                type, elementInVector,
                                                operation == Operation::Insert);
  }
  if (!payload) return std::nullopt;
  if (operation == Operation::Insert)
    return fbrequest::wire::CreateInsert(fbb, offsets, *payload).Union();
  return fbrequest::wire::CreatePut(fbb, offsets, *payload).Union();
}

// Parses `<path> { <op> ; <op> ; ... }`, where each <op> is a
// put/insert/patch/delete whose path is relative to the object <path> points
// at. An empty path ("{" immediately) patches the base object directly.
std::optional<Offset<Patch>> parseFlatbufferPatch(
    FlatBufferBuilder& fbb, std::string_view* requestString,
    const reflection::Schema* schema, ParseContext& context,
    const reflection::Object* startObject = nullptr) {
  const auto* baseObject =
      (startObject != nullptr) ? startObject : schema->root_table();

  skipWhitespace(*requestString);

  Offset<Vector<uint32_t>> offsets;
  const reflection::Object* targetObject = baseObject;
  if (requestString->starts_with("{")) {
    offsets = fbb.CreateVector(std::vector<uint32_t>{});
  } else {
    auto path = parseEditPath(*schema, baseObject, *requestString,
                              Operation::Patch, context);
    if (!path) return std::nullopt;
    targetObject = path->object;
    offsets = fbb.CreateVector(path->offsets);
  }

  skipWhitespace(*requestString);
  if (not advanceOver(*requestString, "{")) {
    return std::nullopt;
  }

  auto types = std::vector<Operation>{};
  auto values = std::vector<Offset<void>>{};
  skipWhitespace(*requestString);
  if (not requestString->starts_with("}")) {
    do {
      skipWhitespace(*requestString);
      // A verb has no path yet. Keep the scope for separator diagnostics,
      // but leave the child's context intact on failure.
      std::string scope;
      scope.swap(context.error.path);
      context.error.operations.push_back(types.size());
      context.at(*requestString, fbrequest::ErrorCode::UnknownOperation,
                 "expected put, insert, patch or delete");
      auto operation = parseFlatbufferOperationEnum(requestString);
      if (not operation) {
        return std::nullopt;
      }
      auto value = parseFlatbufferOperation(fbb, requestString, *operation,
                                            schema, context, targetObject);
      if (not value) {
        return std::nullopt;
      }
      context.error.operations.pop_back();
      context.error.path.swap(scope);
      skipWhitespace(*requestString);
      context.at(*requestString, fbrequest::ErrorCode::InvalidRequest,
                 "expected a semicolon or closing brace");
      types.push_back(*operation);
      values.push_back(*value);
    } while (advanceOver(*requestString, ";"));
  }
  if (not advanceOver(*requestString, "}")) {
    return std::nullopt;
  }

  return CreatePatch(fbb, offsets, fbb.CreateVector(types),
                     fbb.CreateVector(values));
}

std::optional<Offset<Delete>> parseFlatbufferDelete(
    FlatBufferBuilder& fbb, std::string_view* requestString,
    const reflection::Schema* schema, const reflection::Object* startObject,
    ParseContext& context) {
  auto path = parseEditPath(*schema, startObject, *requestString,
                            Operation::Delete, context);
  if (!path) return std::nullopt;
  return CreateDelete(fbb, fbb.CreateVector(path->offsets));
}

std::optional<Offset<void>> parseFlatbufferOperation(
    FlatBufferBuilder& fbb, std::string_view* requestString,
    Operation operation, const reflection::Schema* schema,
    ParseContext& context, const reflection::Object* startObject) {
  if (++context.operations > context.limits.maxOperations
      || (operation == Operation::Patch
          && context.error.operations.size()
                 >= std::min<size_t>(60, context.limits.maxPatchDepth))) {
    context.at(*requestString, fbrequest::ErrorCode::ResourceLimit,
               context.operations > context.limits.maxOperations
                   ? fbrequest::detail::kOperationLimit
                   : fbrequest::detail::kPatchLimit);
    return std::nullopt;
  }
  auto path = *requestString;
  skipWhitespace(path);
  path = path.substr(0, path.find_first_of(" \t\r\n{;}"));
  context.error.path = path;
  context.at(path, fbrequest::ErrorCode::InvalidPath,
             "path is missing or unsupported by the schema");
  switch (operation) {
    case Operation::Put:
    case Operation::Insert:
      return parseWrite(fbb, requestString, schema, startObject, context,
                        operation);
    case Operation::Patch: {
      auto result = parseFlatbufferPatch(fbb, requestString, schema, context,
                                         startObject);
      if (not result) {
        return std::nullopt;
      }
      return result->Union();
    }
    case Operation::Delete: {
      auto result = parseFlatbufferDelete(fbb, requestString, schema,
                                          startObject, context);
      if (not result) {
        return std::nullopt;
      }
      return result->Union();
    }
    default: {
      return std::nullopt;
    }
  }
}

std::optional<Operation> parseFlatbufferOperationEnum(
    std::string_view* requestString) {
  const auto end =
      requestString->find_first_of(fbrequest::detail::requestBoundaries);
  if (end == std::string_view::npos) return std::nullopt;
  const auto keyword = requestString->substr(0, end);
  if (keyword == "patch") {
    requestString->remove_prefix(end);
    return Operation::Patch;
  }
  if ((*requestString)[end] == '{'
      || (keyword != "put" && keyword != "insert" && keyword != "delete"))
    return std::nullopt;
  requestString->remove_prefix(end);
  if (keyword == "insert") return Operation::Insert;
  return keyword == "put" ? Operation::Put : Operation::Delete;
}

}  // namespace

std::expected<fbrequest::RequestParts, fbrequest::Error> fbrequest::split(
    std::string_view text) {
  const auto length = text.size();
  if (auto pos = text.find('\0'); pos != std::string_view::npos)
    return std::unexpected(
        Error{ErrorCode::InvalidRequest, "embedded NUL", pos});
  auto operation = parseFlatbufferOperationEnum(&text);
  if (!operation)
    return std::unexpected(Error{ErrorCode::UnknownOperation,
                                 "expected put, insert, patch or delete", 0});
  const auto path = detail::takeWord(text);
  const auto pathStart = length - text.size() - path.size();
  const bool writes =
      *operation == Operation::Put || *operation == Operation::Insert;
  if (path.empty() && *operation != Operation::Patch)
    return std::unexpected(
        Error{ErrorCode::InvalidPath, "missing path", pathStart});
  auto invalid = [&](size_t offset) {
    Error e{ErrorCode::InvalidPath, "invalid path segment", offset};
    const auto end = path.find('.', offset - pathStart);
    e.path = path.substr(0, end);
    return std::unexpected(std::move(e));
  };
  // A path consists of identifiers with optional decimal subscripts.
  auto rest = path;
  while (!rest.empty()) {
    const auto name = rest.substr(0, rest.find_first_of(".["));
    if (name.empty()
        || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQR"
                                  "STUVWXYZ_0123456789")
               != std::string_view::npos
        || (name.front() >= '0' && name.front() <= '9'))
      return invalid(pathStart + path.size() - rest.size());
    rest.remove_prefix(name.size());
    const auto indexStart = pathStart + path.size() - rest.size();
    if (advanceOver(rest, "[")
        && (!advanceOverIndex(rest) || !advanceOver(rest, "]")))
      return invalid(indexStart);
    if (!rest.empty() && (!advanceOver(rest, ".") || rest.empty()))
      return invalid(pathStart + path.size() - rest.size());
  }

  auto error = [&](ErrorCode code, const char* message, size_t position) {
    Error e{code, message, position};
    e.path = path;
    return std::unexpected(std::move(e));
  };
  if (writes && text.starts_with("{"))
    return error(ErrorCode::InvalidValue, "expected whitespace before value",
                 length - text.size());
  skipWhitespace(text);
  const auto valueStart = length - text.size();
  text = text.substr(0, text.find_last_not_of(detail::requestWhitespace) + 1);
  if (*operation == Operation::Patch) {
    if (!text.starts_with("{"))
      return error(ErrorCode::InvalidRequest, "expected patch braces",
                   valueStart);
    // Locate the matching outer brace without interpreting child values.
    size_t depth = 0;
    char quote = 0;
    for (size_t i = 0; i < text.size(); ++i) {
      const char ch = text[i];
      if (quote) {
        if (ch == '\\')
          ++i;
        else if (ch == quote)
          quote = 0;
      } else if (ch == '"' || ch == '\'')
        quote = ch;
      else if (ch == '{')
        ++depth;
      else if (ch == '}' && --depth == 0) {
        auto suffix = text.substr(i + 1);
        skipWhitespace(suffix);
        if (!suffix.empty())
          return error(ErrorCode::TrailingInput, "unexpected trailing input",
                       valueStart + text.size() - suffix.size());
        break;
      }
    }
    if (depth)
      return error(ErrorCode::InvalidRequest, "expected patch braces", length);
  } else if (writes && text.empty())
    return error(ErrorCode::InvalidValue, "missing value", valueStart);
  else if (!writes && !text.empty())
    return error(ErrorCode::TrailingInput, "unexpected trailing input",
                 valueStart);
  return RequestParts{*operation, path, text};
}

std::expected<fbrequest::Request, fbrequest::Error> fbrequest::parse(
    const reflection::Schema& schema, std::string_view requestString,
    const Limits& limits) {
  if (requestString.size() > limits.maxRequestBytes)
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, "request text exceeds byte limit"});
  if (auto error = detail::rootError(schema))
    return std::unexpected(std::move(*error));
  if (const auto n = requestString.find('\0'); n != std::string_view::npos)
    return std::unexpected(Error{ErrorCode::InvalidRequest, "embedded NUL", n});
  // The flatbuffers JSON parser takes a C string and reads to its
  // terminator, which a view does not promise; this copy supplies one.
  const auto terminated = std::string{requestString};
  requestString = terminated;
  ParseContext context{terminated.data(), limits, {schema, false}};
  auto operation = parseFlatbufferOperationEnum(&requestString);
  if (not operation) {
    return std::unexpected(Error{ErrorCode::UnknownOperation,
                                 "expected put, insert, patch or delete", 0});
  }

  auto fbb = FlatBufferBuilder{};
  auto operationOffset = parseFlatbufferOperation(fbb, &requestString,
                                                  *operation, &schema, context);
  if (not operationOffset) {
    return std::unexpected(std::move(context.error));
  }
  // Text after the operation would name an edit nobody makes.
  skipWhitespace(requestString);
  if (not requestString.empty()) {
    return std::unexpected(Error{ErrorCode::TrailingInput,
                                 "unexpected trailing input",
                                 terminated.size() - requestString.size()});
  }
  auto requestOffset = CreateRequest(fbb, *operation, *operationOffset);

  FinishRequestBuffer(fbb, requestOffset);
  auto* buffer = fbb.GetBufferPointer();
  auto size = fbb.GetSize();

  if (size > limits.maxRequestBytes)
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, detail::kRequestBytes});
  auto result = Request::fromBytes(ByteBuffer(buffer, buffer + size));
  if (!result) return std::unexpected(std::move(result.error()));
  if (auto check = checkRequestLimits(schema, result->view(), limits); !check)
    return std::unexpected(std::move(check.error()));
  return std::move(*result);
}
