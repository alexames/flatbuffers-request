#include "fbrequest/SchemaBuffer.hpp"

#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "SchemaPath.hpp"

namespace fbrequest {
namespace {
// Structural verification does not check that a type's index names an
// existing object or enum, and the editing code indexes those vectors
// directly. Check every index once here so a malformed .bfbs is refused
// instead of read out of bounds. Field offsets and sizes stay trusted.
class IndexCheck {
 public:
  explicit IndexCheck(const reflection::Schema& schema)
      : objects_(schema.objects()->size()),
        enums_(schema.enums()->size()),
        schema_(schema) {}

  std::optional<Error> run() {
    // flatc stores the root as one of the objects. A separate root table
    // would escape the field checks below, and paths start at it.
    if (const auto* root = schema_.root_table()) {
      bool member = false;
      for (const auto* object : *schema_.objects()) member |= object == root;
      if (!member)
        return invalid(root->name(), "is not one of the schema's objects");
    }
    for (const auto* object : *schema_.objects()) {
      for (const auto* field : *object->fields()) {
        if (!typeValid(*field->type()))
          return invalid(object, field, "names a missing type");
        if (object->is_struct() && !structMemberValid(*field->type()))
          return invalid(object, field, "is not a scalar or struct");
      }
    }
    for (const auto* enumDef : *schema_.enums()) {
      if (!typeValid(*enumDef->underlying_type()))
        return invalid(enumDef->name(), "has a missing underlying type");
      for (const auto* value : *enumDef->values()) {
        const auto* member = value->union_type();
        if (member && !typeValid(*member))
          return invalid(enumDef->name(), "has a member of a missing type");
      }
    }
    // Struct members are laid out recursively, so they must not form a cycle.
    std::vector<uint8_t> state(objects_);
    for (size_t i = 0; i < objects_; ++i)
      if (schema_.objects()->Get(static_cast<uoffset_t>(i))->is_struct()
          && !acyclic(i, state))
        return invalid(
            schema_.objects()->Get(static_cast<uoffset_t>(i))->name(),
            "contains itself");
    return std::nullopt;
  }

 private:
  using uoffset_t = flatbuffers::uoffset_t;

  bool objectIndex(int32_t index) const {
    return index >= 0 && static_cast<size_t>(index) < objects_;
  }
  bool enumIndex(int32_t index) const {
    return index >= 0 && static_cast<size_t>(index) < enums_;
  }
  // Scalars may carry an enum index or -1.
  bool kindValid(reflection::BaseType kind, int32_t index) const {
    switch (kind) {
      case reflection::Obj:
        return objectIndex(index);
      case reflection::Union:
      case reflection::UType:
        return enumIndex(index);
      default:
        return !flatbuffers::IsInteger(kind) || index == -1 || enumIndex(index);
    }
  }
  bool typeValid(const reflection::Type& type) const {
    const auto base = type.base_type();
    const bool sequence = base == reflection::Vector
                          || base == reflection::Vector64
                          || base == reflection::Array;
    return kindValid(sequence ? type.element() : base, type.index());
  }
  bool structMemberValid(const reflection::Type& type) const {
    auto kind = type.base_type();
    if (kind == reflection::Array) kind = type.element();
    if (kind == reflection::Obj)
      return schema_.objects()
          ->Get(static_cast<uoffset_t>(type.index()))
          ->is_struct();
    return flatbuffers::IsScalar(kind) && kind != reflection::UType;
  }
  // Depth-first with an explicit stack, so a long crafted chain of structs
  // cannot exhaust the call stack. 0 unvisited, 1 on the path, 2 done.
  bool acyclic(size_t start, std::vector<uint8_t>& state) const {
    std::vector<std::pair<size_t, uoffset_t>> stack{{start, 0}};
    if (state[start] == 2) return true;
    state[start] = 1;
    while (!stack.empty()) {
      auto& [index, next] = stack.back();
      const auto* fields =
          schema_.objects()->Get(static_cast<uoffset_t>(index))->fields();
      if (next == fields->size()) {
        state[index] = 2;
        stack.pop_back();
        continue;
      }
      const auto* type = fields->Get(next++)->type();
      const auto kind = type->base_type() == reflection::Array
                            ? type->element()
                            : type->base_type();
      if (kind != reflection::Obj) continue;
      const auto child = static_cast<size_t>(type->index());
      if (state[child] == 1) return false;
      if (state[child] == 0) {
        state[child] = 1;
        stack.emplace_back(child, 0);
      }
    }
    return true;
  }
  static Error invalid(const flatbuffers::String* name, const char* problem) {
    return Error{ErrorCode::InvalidSchema,
                 "invalid binary schema: " + name->str() + " " + problem};
  }
  static Error invalid(const reflection::Object* object,
                       const reflection::Field* field, const char* problem) {
    return Error{ErrorCode::InvalidSchema,
                 "invalid binary schema: field " + object->name()->str() + "."
                     + field->name()->str() + " " + problem};
  }

  size_t objects_;
  size_t enums_;
  const reflection::Schema& schema_;
};
}  // namespace

std::expected<SchemaBuffer, Error> SchemaBuffer::fromBytes(
    std::vector<uint8_t> bytes) {
  if (bytes.size() < 8 || bytes.size() >= FLATBUFFERS_MAX_BUFFER_SIZE)
    return std::unexpected(
        Error{ErrorCode::InvalidSchema, "invalid binary schema size"});
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  if (!reflection::VerifySchemaBuffer(verifier))
    return std::unexpected(
        Error{ErrorCode::InvalidSchema, "invalid binary schema (.bfbs)"});
  const auto& schema = *reflection::GetSchema(bytes.data());
  if (auto error = IndexCheck(schema).run())
    return std::unexpected(std::move(*error));
  if (auto error = detail::rootError(schema))
    return std::unexpected(std::move(*error));
  return SchemaBuffer(std::move(bytes));
}
}  // namespace fbrequest
