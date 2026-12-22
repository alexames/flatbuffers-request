#include "PayloadText.hpp"

#include <string>

#include "PayloadLexer.hpp"
#include "PayloadNumber.hpp"
#include "ReflectionLayout.hpp"
#include "StringScan.hpp"

namespace fbrequest::detail {
namespace {
// How deeply maps and lists may nest in a payload, as the FlatBuffers parser
// bounds it, so that a hostile request cannot exhaust the stack.
constexpr int kMaxPayloadDepth = 64;

// A direct payload can contain nested struct maps and scalar arrays.
// Table JSON defers field selection until all union tags are available.
struct TokenTarget {
  const reflection::Schema* schema = nullptr;
  const reflection::Type* type = nullptr;
  bool element = false;
  reflection::BaseType kind() const {
    if (!type) return reflection::None;
    return element ? type->element() : type->base_type();
  }
  // The enum an integer destination is declared with, if any. Union tags
  // are never written directly.
  const reflection::Enum* enumType() const {
    const auto base = kind();
    if (!flatbuffers::IsInteger(base) || base == reflection::UType
        || type->index() < 0
        || static_cast<flatbuffers::uoffset_t>(type->index())
               >= schema->enums()->size())
      return nullptr;
    return schema->enums()->Get(
        static_cast<flatbuffers::uoffset_t>(type->index()));
  }
  TokenTarget member(const std::string& key) const {
    if (kind() != reflection::Obj) return {};
    const auto* object = fbrequest::layout::objectOf(schema, type);
    const auto* field = object->fields()->LookupByKey(key.c_str());
    return field ? TokenTarget{schema, field->type()} : TokenTarget{};
  }
};

bool takeValue(std::string_view& text, flexbuffers::Builder& builder, int depth,
               bool tableJson = false, TokenTarget target = {}) {
  skipWhitespace(text);
  if (text.empty() or depth > kMaxPayloadDepth) {
    return false;
  }
  const auto c = text.front();
  if (c == '{') {
    text.remove_prefix(1);
    const auto start = builder.StartMap();
    auto key = std::string{};
    const auto read = takeItems(text, '}', [&] {
      if (text.starts_with("\"") or text.starts_with("'")) {
        if (not takeString(text, key)) {
          return false;
        }
      } else {
        key = takeIdentifier(text);
      }
      skipWhitespace(text);
      if (key.empty() or key.find('\0') != std::string::npos
          or not text.starts_with(":")) {
        return false;
      }
      text.remove_prefix(1);
      builder.Key(key);
      return takeValue(text, builder, depth + 1, tableJson, target.member(key));
    });
    if (not read) {
      return false;
    }
    builder.EndMap(start);
    return not builder.HasDuplicateKeys();
  }
  if (c == '[') {
    text.remove_prefix(1);
    const auto start = builder.StartVector();
    if (not takeItems(text, ']', [&] {
          return takeValue(text, builder, depth + 1, tableJson,
                           {target.schema, target.type, true});
        })) {
      return false;
    }
    builder.EndVector(start, false, false);
    return true;
  }
  // Direct puts read an enum name as its value, quoted or bare. Table JSON
  // leaves names to the FlatBuffers parser.
  const auto* enumDef = tableJson ? nullptr : target.enumType();
  if (c == '"' or c == '\'') {
    auto string = std::string{};
    if (not takeString(text, string)) {
      return false;
    }
    if (enumDef) return takeEnumName(*enumDef, string, builder);
    builder.String(string);
    return true;
  }
  if (isDigit(c) or c == '-' or c == '+' or c == '.') {
    return takeNumber(text, builder, target.kind(), tableJson);
  }
  auto rest = text;
  const auto name = takeIdentifier(rest);
  if (enumDef && !name.empty()) {
    if (!takeEnumName(*enumDef, name, builder)) return false;
    text = rest;
    return true;
  }
  if (name == "true" or name == "false") {
    builder.Bool(name == "true");
    text = rest;
    return true;
  }
  if (tableJson && !name.empty() && name != "inf" && name != "infinity"
      && name != "nan") {
    // A table can omit an optional value with null, and union tags can
    // be unquoted. ParseJson still checks the original token syntax.
    if (name == "null")
      builder.Null();
    else
      builder.String(name.data(), name.size());
    text = rest;
    return true;
  }
  return takeNumber(text, builder, target.kind(), tableJson);
}

}  // namespace

bool parseFlexValue(std::string_view& text, flexbuffers::Builder& builder,
                    const reflection::Schema& schema,
                    const reflection::Type& type, bool element) {
  return takeValue(text, builder, 0, false, {&schema, &type, element});
}

bool parseTableTokens(std::string_view text, flexbuffers::Builder& tokens) {
  return takeValue(text, tokens, 0, true);
}

}  // namespace fbrequest::detail
