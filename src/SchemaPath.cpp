#include "SchemaPath.hpp"

#include "ApplyInternal.hpp"
#include "StringScan.hpp"
#include "fbrequest/Path.hpp"

namespace fbrequest::detail {
namespace {
std::string_view name(std::string_view& text) {
  auto word = text.substr(0, text.find_first_of(".[ \t\r\n{;}"));
  text.remove_prefix(word.size());
  return word;
}
}  // namespace

std::expected<SchemaPath, Error> resolveSteps(const reflection::Schema& schema,
                                              const reflection::Object& scope,
                                              std::string_view& text,
                                              bool diagnose) {
  const auto input = text;
  auto invalid = [&](std::string_view segment,
                     const char* message = "invalid path segment") {
    if (!diagnose) return std::unexpected(Error{ErrorCode::InvalidPath, {}});
    const auto start = input.size() - segment.size();
    const auto end = segment.find_first_of(". \t\r\n{;}", 0);
    Error error{ErrorCode::InvalidPath, message, start};
    error.path = input.substr(0, start + std::min(segment.size(), end));
    return std::unexpected(std::move(error));
  };
  SchemaPath result;
  result.object = &scope;
  do {
    if (!result.object) return invalid(text);
    const auto fieldStart = text;
    result.insideStruct |= result.object->is_struct();
    const auto key = name(text);
    if (key.empty() || key.contains('\0')) return invalid(fieldStart);
    const auto* field =
        result.object->fields()->LookupByKey(std::string(key).c_str());
    if (!field || layout::isDiscriminant(field)) return invalid(fieldStart);
    result.field = field;
    result.element = false;
    result.selected = nullptr;
    result.object = nullptr;
    result.offsets.push_back(field->offset());

    const auto* type = field->type();
    auto kind = type->base_type();
    if (kind == reflection::Vector || kind == reflection::Vector64
        || kind == reflection::Array) {
      const auto indexStart = text;
      if (!advanceOver(text, "[")) {
        if (type->element() == reflection::Obj)
          result.object = layout::objectOf(&schema, type);
        if (text.starts_with("."))
          return invalid(text, "sequence field requires an index");
        break;
      }
      const auto index = advanceOverIndex(text);
      if (!index || !advanceOver(text, "]")
          || (kind == reflection::Array && *index >= type->fixed_length()))
        return invalid(indexStart);
      result.element = true;
      result.offsets.push_back(*index);
      kind = type->element();
    }
    if (kind == reflection::Union && advanceOver(text, ".")) {
      const auto selectorStart = text;
      const auto selector = name(text);
      for (auto* member : *schema.enums()->Get(type->index())->values()) {
        if (selector == member->name()->string_view()) {
          result.selected = member;
          break;
        }
      }
      if (!result.selected) return invalid(selectorStart);
      const auto tag = static_cast<uint32_t>(result.selected->value());
      type = layout::unionMemberType(&schema, type->index(), tag);
      if (!type) return invalid(selectorStart);
      result.offsets.push_back(tag);
      kind = type->base_type();
    }
    if (kind == reflection::Obj)
      result.object = layout::objectOf(&schema, type);
  } while (advanceOver(text, "."));
  if (text.starts_with("[")) return invalid(text);
  return result;
}

// Check the same schema-only rules for parsed, typed and replayed paths.
// Presence, padding, the remaining growth budget and payload validity are
// decided separately against the running source during classification.
std::expected<Destination, Error> validatePath(const reflection::Schema* schema,
                                               const reflection::Object* scope,
                                               Operation operation,
                                               std::span<const uint32_t> path,
                                               size_t* tableDepth,
                                               std::string* spelling) {
  const auto invalid = [] {
    return std::unexpected(Error{ErrorCode::InvalidPath, "invalid edit path"});
  };
  const bool removing = operation == Operation::Delete;
  const bool inserting = operation == Operation::Insert;
  if (path.empty() && (removing || inserting)) return invalid();
  Destination result;
  result.object = scope;
  while (!path.empty()) {
    if (removing && scope->is_struct()) return invalid();
    const auto* field = fieldAtOffset(scope, path.front());
    if (!field || layout::isDiscriminant(field)) {
      if (spelling)
        *spelling += "<offset " + std::to_string(path.front()) + ">";
      return invalid();
    }
    result.insideStruct |= scope->is_struct();
    result.field = field;
    result.element = false;
    result.selected = nullptr;
    result.object = nullptr;
    if (spelling) {
      if (!spelling->empty()) *spelling += '.';
      *spelling += field->name()->string_view();
    }
    path = path.subspan(1);
    if (removing && path.empty() && field->required())
      return std::unexpected(
          Error{ErrorCode::RequiredField, "cannot delete required field"});

    const auto* type = field->type();
    auto kind = type->base_type();
    // Insert must end at an indexed vector, with one extra selector for
    // union elements. A vector in a stored ancestor remains traversable.
    if (inserting
        && (path.empty() || kind == reflection::Array
            || (kind == reflection::Union && path.size() == 1)))
      return invalid();
    if (kind == reflection::Vector64) {
      if (!removing || !path.empty()) return invalid();
      if (type->element() == reflection::Obj)
        result.object = layout::objectOf(schema, type);
      return result;
    }
    if (kind == reflection::Vector || kind == reflection::Array) {
      const bool array = kind == reflection::Array;
      kind = type->element();
      if (array && kind == reflection::Obj) return invalid();
      if (path.empty()) {
        if (operation == Operation::Patch
            || (!removing && kind == reflection::Union))
          return invalid();
        if (kind == reflection::Obj)
          result.object = layout::objectOf(schema, type);
        return result;
      }
      result.element = true;
      const auto index = path.front();
      if (spelling) *spelling += "[" + std::to_string(index) + "]";
      path = path.subspan(1);
      if (array) {
        if (index >= type->fixed_length()) return invalid();
      } else {
        if (isWideOffsetField(field)) return invalid();
        if (!removing) {
          const auto* def = kind == reflection::Obj
                                ? schema->objects()->Get(type->index())
                                : nullptr;
          if (!(def && def->is_struct() ? structVectorCanGrowTo(def, index)
                                        : vectorCanGrowTo(kind, index)))
            return invalid();
        }
      }
    }
    if (kind == reflection::Union) {
      if (path.empty()) {
        if (removing) return result;
        return invalid();
      }
      scope = getUnionTableDefFromEnumIndex(schema, field, path.front());
      if (!scope) return invalid();
      result.selected = schema->enums()
                            ->Get(type->index())
                            ->values()
                            ->LookupByKey(path.front());
      if (spelling) {
        *spelling += '.';
        *spelling += result.selected->name()->string_view();
      }
      path = path.subspan(1);
      // Removing the selected member clears a scalar union. For a vector
      // of unions it only removes one element, leaving the field stored.
      if (removing && path.empty() && type->base_type() == reflection::Union
          && field->required())
        return std::unexpected(
            Error{ErrorCode::RequiredField, "cannot delete required field"});
    } else if (kind == reflection::Obj) {
      scope = schema->objects()->Get(type->index());
    } else {
      if (!path.empty() || operation == Operation::Patch) return invalid();
      return result;
    }
    result.object = scope;
    if (tableDepth && !scope->is_struct()) ++*tableDepth;
  }
  return result;
}

}  // namespace fbrequest::detail

std::expected<fbrequest::Path, fbrequest::Error> fbrequest::Path::resolve(
    const reflection::Schema& schema, std::string_view text, bool diagnose) {
  if (!schema.root_table() || schema.root_table()->is_struct()) {
    if (!diagnose) return std::unexpected(Error{ErrorCode::InvalidSchema, {}});
    return std::unexpected(std::move(*detail::rootError(schema)));
  }
  auto remaining = text;
  auto path =
      detail::resolveSteps(schema, *schema.root_table(), remaining, diagnose);
  if (!path) return std::unexpected(std::move(path.error()));
  if (!remaining.empty()) {
    if (!diagnose) return std::unexpected(Error{ErrorCode::InvalidPath, {}});
    Error error{ErrorCode::InvalidPath, "unexpected text after path",
                text.size() - remaining.size()};
    error.path = text;
    return std::unexpected(std::move(error));
  }
  Path result;
  result.schema_ = &schema;
  result.text_ = text;
  result.field_ = path->field;
  result.object_ = path->object;
  result.selected_ = path->selected;
  result.element_ = path->element;
  result.insideStruct_ = path->insideStruct;
  result.offsets_ = std::move(path->offsets);
  return result;
}

std::optional<fbrequest::Path> fbrequest::resolvePath(
    const reflection::Schema& schema, std::string_view text) {
  auto result = Path::resolve(schema, text, false);
  if (!result) return std::nullopt;
  return std::move(*result);
}

std::expected<fbrequest::Path, fbrequest::Error> fbrequest::resolvePathChecked(
    const reflection::Schema& schema, std::string_view text) {
  return Path::resolve(schema, text, true);
}

std::optional<fbrequest::Path> fbrequest::Path::append(
    std::string_view relative) const {
  if (relative.empty()) return std::nullopt;
  auto combined = text_;
  if (!relative.starts_with("[")) combined += '.';
  combined.append(relative);
  return resolvePath(*schema_, combined);
}
