#include "SchemaPath.hpp"

#include <concepts>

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

// Names and offsets differ in token acquisition and diagnostics only.
// The walk owns traversal, terminal metadata and inherited permissions.
template <class Input>
std::expected<Destination, Error> walk(const reflection::Schema& schema,
                                       const reflection::Object& scope,
                                       Input& text,
                                       std::vector<uint32_t>* offsets,
                                       size_t* tableDepth,
                                       std::string* spelling) {
  constexpr bool named = std::same_as<Input, std::string_view>;
  const auto input = text;
  auto invalid = [&](Input segment,
                     const char* message = "invalid path segment") {
    if constexpr (named) {
      const auto start = input.size() - segment.size();
      const auto end = segment.find_first_of(". \t\r\n{;}", 0);
      Error error{ErrorCode::InvalidPath, message, start};
      error.path = input.substr(0, start + std::min(segment.size(), end));
      return std::unexpected(std::move(error));
    } else
      return std::unexpected(
          Error{ErrorCode::InvalidPath, "invalid edit path"});
  };
  auto step = [&](const char* delimiter) {
    if constexpr (named)
      return advanceOver(text, delimiter);
    else
      return !text.empty();
  };
  Destination result;
  result.object = &scope;
  if constexpr (!named)
    if (text.empty()) return result;
  do {
    if (!result.object) return invalid(text);
    const auto start = text;
    result.insideStruct |= result.object->is_struct();
    const reflection::Field* field = nullptr;
    if constexpr (named) {
      const auto key = name(text);
      if (key.empty() || key.contains('\0')) return invalid(start);
      field = result.object->fields()->LookupByKey(std::string(key).c_str());
    } else {
      field = fieldAtOffset(result.object, text.front());
      text = text.subspan(1);
    }
    if (!field || layout::isDiscriminant(field)) {
      if constexpr (!named)
        if (spelling)
          *spelling += "<offset " + std::to_string(start.front()) + ">";
      return invalid(start);
    }
    if constexpr (named) offsets->push_back(field->offset());
    if (spelling) {
      if (!spelling->empty()) *spelling += '.';
      *spelling += field->name()->string_view();
    }
    result.field = field;
    result.selected = nullptr;
    result.element = false;
    result.object = nullptr;
    const auto* type = field->type();
    auto kind = type->base_type();
    if (kind == reflection::Array || kind == reflection::Vector
        || kind == reflection::Vector64) {
      const auto before = text;
      const bool array = kind == reflection::Array;
      if (array && type->element() == reflection::Obj) result.readOnly = true;
      if (!step("[")) {
        if (type->element() == reflection::Obj)
          result.object = layout::objectOf(&schema, type);
        if constexpr (named)
          if (text.starts_with("."))
            return invalid(text, "sequence field requires an index");
        break;
      }
      uint32_t index;
      if constexpr (named) {
        const auto parsed = advanceOverIndex(text);
        if (!parsed || !advanceOver(text, "]")) return invalid(before);
        index = *parsed;
        offsets->push_back(index);
      } else {
        index = text.front();
        text = text.subspan(1);
      }
      if (spelling) *spelling += "[" + std::to_string(index) + "]";
      if (array) {
        if (index >= type->fixed_length()) return invalid(before);
      } else if (kind == reflection::Vector64 || isWideOffsetField(field))
        result.readOnly = true;
      else {
        const auto* def = type->element() == reflection::Obj
                              ? layout::objectOf(&schema, type)
                              : nullptr;
        result.exceedsGrowth |= !(
            def && def->is_struct() ? structVectorCanGrowTo(def, index)
                                    : vectorCanGrowTo(type->element(), index));
      }
      result.element = true;
      kind = type->element();
    }
    if (kind == reflection::Union && step(".")) {
      const auto before = text;
      const auto* members = schema.enums()->Get(type->index())->values();
      if constexpr (named) {
        const auto selector = name(text);
        for (auto* member : *members)
          if (selector == member->name()->string_view()) {
            result.selected = member;
            break;
          }
      } else {
        result.selected = members->LookupByKey(text.front());
        text = text.subspan(1);
      }
      if (!result.selected || !result.selected->value()) return invalid(before);
      type = result.selected->union_type();
      if (!type || type->base_type() == reflection::None)
        return invalid(before);
      if constexpr (named)
        offsets->push_back(static_cast<uint32_t>(result.selected->value()));
      if (spelling) {
        *spelling += '.';
        *spelling += result.selected->name()->string_view();
      }
      kind = type->base_type();
      if (kind != reflection::Obj
          || layout::objectOf(&schema, type)->is_struct())
        result.readOnly = true;
    }
    if (kind == reflection::Obj) {
      result.object = layout::objectOf(&schema, type);
      if (tableDepth && !result.object->is_struct()) ++*tableDepth;
    }
  } while (step("."));
  if constexpr (named)
    if (text.starts_with("[")) return invalid(text);
  return result;
}
}  // namespace

std::optional<Error> Destination::denied(Operation operation) const {
  const auto invalid = [] {
    return Error{ErrorCode::InvalidPath, "invalid edit path"};
  };
  const bool removing = operation == Operation::Delete;
  const bool inserting = operation == Operation::Insert;
  if (!field) {
    if (removing || inserting) return invalid();
    return {};
  }
  const auto* type = field->type();
  if (removing) {
    if (insideStruct) return invalid();
    if (!element && field->required())
      return Error{ErrorCode::RequiredField, "cannot delete required field"};
    if (readOnly) return invalid();
    return {};
  }
  const auto base = type->base_type();
  if (readOnly || exceedsGrowth || base == reflection::Vector64)
    return invalid();
  if (inserting && (!element || base != reflection::Vector)) return invalid();
  if (operation == Operation::Patch
      && (!object || (!element && base == reflection::Vector)))
    return invalid();
  if ((base == reflection::Union || type->element() == reflection::Union)
      && !selected)
    return invalid();
  return {};
}

std::expected<SchemaPath, Error> resolveSteps(const reflection::Schema& schema,
                                              const reflection::Object& scope,
                                              std::string_view& text) {
  SchemaPath path;
  auto target = walk(schema, scope, text, &path.offsets, nullptr, nullptr);
  if (!target) return std::unexpected(std::move(target.error()));
  static_cast<Destination&>(path) = *target;
  return path;
}

std::expected<Destination, Error> validatePath(const reflection::Schema* schema,
                                               const reflection::Object* scope,
                                               Operation operation,
                                               std::span<const uint32_t> path,
                                               size_t* tableDepth,
                                               std::string* spelling) {
  auto target = walk(*schema, *scope, path, nullptr, tableDepth, spelling);
  if (target)
    if (auto error = target->denied(operation))
      return std::unexpected(std::move(*error));
  return target;
}

}  // namespace fbrequest::detail

std::expected<fbrequest::Path, fbrequest::Error> fbrequest::resolvePath(
    const reflection::Schema& schema, std::string_view text) {
  if (auto error = detail::rootError(schema))
    return std::unexpected(std::move(*error));
  auto remaining = text;
  auto path = detail::resolveSteps(schema, *schema.root_table(), remaining);
  if (!path) return std::unexpected(std::move(path.error()));
  if (!remaining.empty()) {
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
  result.readOnly_ = path->readOnly;
  result.exceedsGrowth_ = path->exceedsGrowth;
  result.offsets_ = std::move(path->offsets);
  return result;
}

std::expected<fbrequest::Path, fbrequest::Error> fbrequest::Path::append(
    std::string_view relative) const {
  if (relative.empty())
    return std::unexpected(
        Error{ErrorCode::InvalidPath, "empty relative path", 0});
  auto combined = text_;
  if (!relative.starts_with("[")) combined += '.';
  const auto prefix = combined.size();
  combined.append(relative);
  auto result = resolvePath(*schema_, combined);
  if (!result) {
    auto& error = result.error();
    // An error on the separator we inserted belongs to the first
    // relative segment, e.g. a field name on an unindexed vector.
    if (error.position && *error.position < prefix)
      error.path = relative.substr(0, relative.find_first_of(". \t\r\n{;}"));
    else
      error.path.erase(0, prefix);
    if (error.position) *error.position -= std::min(prefix, *error.position);
  }
  return result;
}
