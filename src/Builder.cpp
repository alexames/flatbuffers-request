#include "fbrequest/Builder.hpp"

#include <algorithm>
#include <span>
#include <type_traits>
#include <utility>

#include "ApplyInternal.hpp"
#include "PatchRequest.hpp"
#include "PayloadPolicy.hpp"
#include "PayloadValue.hpp"
#include "SchemaPath.hpp"

namespace fbrequest {
struct Value::Composite {
  using Members = std::vector<std::pair<std::string, Value>>;
  std::variant<Members, std::vector<Value>> contents;
};

Value Value::structure(std::vector<std::pair<std::string, Value>> members) {
  return Value(
      std::make_shared<const Composite>(Composite{std::move(members)}));
}
Value Value::structures(std::vector<Value> elements) {
  return Value(
      std::make_shared<const Composite>(Composite{std::move(elements)}));
}

struct detail::ValueEncoder {
  template <class T>
  static void scalar(flexbuffers::Builder& b, const T& value) {
    if constexpr (std::same_as<T, bool>)
      b.Bool(value);
    else if constexpr (std::signed_integral<T>)
      b.Int(value);
    else if constexpr (std::unsigned_integral<T>)
      b.UInt(value);
    else if constexpr (std::floating_point<T>)
      b.Double(value);
    else
      b.String(value);
  }

  // Reject large values before copying them into the payload. Each scalar
  // vector slot occupies at least one byte. Encoding may add more overhead.
  static bool fits(const Value& input, size_t& bytes, int depth = 0) {
    return std::visit(
        [&](const auto& value) {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::same_as<T, std::vector<ByteBuffer>>
                        || std::same_as<T, std::vector<std::string>>) {
            for (const auto& item : value) {
              if (item.size() >= bytes) return false;
              bytes -= item.size() + 1;
            }
          } else if constexpr (std::same_as<T, Value::OwnedComposite>) {
            // Leave invalid values to emit. Charge at least one slot per
            // entry before descending, even for repeated owned children.
            if (!value || depth >= kMaxPayloadDepth) return true;
            if (const auto* items =
                    std::get_if<std::vector<Value>>(&value->contents)) {
              if (items->size() > bytes) return false;
              bytes -= items->size();
              for (const auto& item : *items)
                if (!fits(item, bytes, depth + 1)) return false;
            } else {
              const auto& members =
                  std::get<Value::Composite::Members>(value->contents);
              if (members.size() > bytes) return false;
              bytes -= members.size();
              // FlexBuffers can pool member names across the entire payload.
              for (const auto& member : members)
                if (!fits(member.second, bytes, depth + 1)) return false;
            }
          } else if constexpr (!std::is_arithmetic_v<T>) {
            if (value.size() > bytes) return false;
            bytes -= value.size();
          }
          return true;
        },
        input.data_);
  }

  static bool emit(flexbuffers::Builder& b, const Value& input,
                   const reflection::Schema& schema, const Destination& target,
                   int depth = 0) {
    if (depth > kMaxPayloadDepth) return false;
    const auto* type = target.field->type();
    return std::visit(
        [&](const auto& value) {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::same_as<T, Value::OwnedComposite>) {
            if (!value || !target.object || !target.object->is_struct())
              return false;
            const bool list =
                !target.element && type->base_type() == reflection::Vector;
            if (auto* elements =
                    std::get_if<std::vector<Value>>(&value->contents)) {
              if (!list) return false;
              auto element = target;
              element.element = true;
              const auto start = b.StartVector();
              for (const auto& item : *elements)
                if (!emit(b, item, schema, element, depth + 1)) return false;
              b.EndVector(start, false, false);
            } else {
              if (list) return false;
              const auto start = b.StartMap();
              for (const auto& [key, item] :
                   std::get<Value::Composite::Members>(value->contents)) {
                if (key.contains('\0')) return false;
                const auto* field =
                    target.object->fields()->LookupByKey(key.c_str());
                if (!field) return false;
                Destination member;
                member.field = field;
                if (field->type()->base_type() == reflection::Obj)
                  member.object = layout::objectOf(&schema, field->type());
                b.Key(key.c_str());
                if (!emit(b, item, schema, member, depth + 1)) return false;
              }
              b.EndMap(start);
              if (b.HasDuplicateKeys()) return false;
            }
          } else if constexpr (std::same_as<T, ByteBuffer>) {
            return false;
          } else if constexpr (std::same_as<T, std::vector<ByteBuffer>>) {
            if (target.payloadKind() != PayloadKind::TableVector) return false;
            const auto start = b.StartVector();
            for (const auto& bytes : value) {
              if (!verifyTableBuffer(&schema, target.object, bytes, {}))
                return false;
              b.Blob(bytes.data(), bytes.size());
            }
            b.EndVector(start, false, false);
          } else if constexpr (std::same_as<T, std::string>
                               || std::is_arithmetic_v<T>) {
            scalar(b, value);
          } else {
            if (target.element
                || (type->base_type() != reflection::Vector
                    && type->base_type() != reflection::Array))
              return false;
            const bool strings =
                std::same_as<typename T::value_type, std::string>;
            if (strings ? type->element() != reflection::String
                        : !flatbuffers::IsScalar(type->element()))
              return false;
            const auto start = b.StartVector();
            // libc++ may expose a proxy even for a const vector<bool>.
            for (const auto& item : value)
              scalar<typename T::value_type>(b, item);
            b.EndVector(start, false, false);
          }
          return true;
        },
        input.data_);
  }

  static bool encode(const Value& input, const reflection::Schema& schema,
                     const Destination& target, ByteBuffer& payload,
                     bool inserting) {
    if (const auto* table = std::get_if<ByteBuffer>(&input.data_)) {
      if (target.payloadKind() != PayloadKind::Table
          || !verifyTableBuffer(&schema, target.object, *table, {}))
        return false;
      payload = *table;
      return true;
    }
    flexbuffers::Builder b;
    if (!emit(b, input, schema, target)) return false;
    b.Finish();
    // The wire verifier also counts nested vectors, including scalar
    // spans emitted without a recursive call. Check before publication.
    if (std::holds_alternative<Value::OwnedComposite>(input.data_)
        && !detail::verifyFlexBuffer(b.GetBuffer()))
      return false;
    // Keep the operation kind through conversion. Struct inserts require
    // complete images, unlike a put that merges selected members.
    if (!std::holds_alternative<std::vector<ByteBuffer>>(input.data_)
        && !valueFits(schema, target, flexbuffers::GetRoot(b.GetBuffer()),
                      inserting))
      return false;
    payload = b.GetBuffer();
    return true;
  }
};

namespace {
using Update = fbrequest::wire::OperationUnion;
std::expected<Update, Error> makeUpdate(const Path& path, const Value* value,
                                        std::span<const uint32_t> prefix = {},
                                        bool inserting = false) {
  const auto& schema = path.schema();
  if (prefix.size() >= path.offsets().size()
      || !std::equal(prefix.begin(), prefix.end(), path.offsets().begin()))
    return std::unexpected(
        Error{ErrorCode::InvalidPath,
              "edit must target a descendant of the patch scope"});
  const auto target = detail::Destination::from(path);
  if (auto error = target.denied(inserting ? Operation::Insert
                                 : value   ? Operation::Put
                                           : Operation::Delete))
    return std::unexpected(std::move(*error));
  const auto offsets = path.offsets().subspan(prefix.size());
  Update update;
  if (value) {
    fbrequest::wire::PutT p;
    p.offsets.assign(offsets.begin(), offsets.end());
    if (!detail::ValueEncoder::encode(*value, schema, target, p.payload,
                                      inserting))
      return std::unexpected(
          Error{ErrorCode::InvalidValue, "value does not match the field"});
    if (inserting) {
      wire::InsertT insert;
      insert.offsets = std::move(p.offsets);
      insert.payload = std::move(p.payload);
      update.Set(std::move(insert));
    } else
      update.Set(std::move(p));
  } else {
    fbrequest::wire::DeleteT d;
    d.offsets.assign(offsets.begin(), offsets.end());
    update.Set(std::move(d));
  }
  return update;
}
std::expected<Update, Error> makeUpdate(const reflection::Schema& schema,
                                        std::string_view name,
                                        const Value* value,
                                        bool inserting = false) {
  auto path = resolvePath(schema, name);
  if (!path) return std::unexpected(std::move(path.error()));
  return makeUpdate(*path, value, {}, inserting);
}
std::expected<Request, Error> finishRequest(
    flatbuffers::FlatBufferBuilder& b, Operation type,
    flatbuffers::Offset<void> op,
    size_t maxBytes = FLATBUFFERS_MAX_BUFFER_SIZE - 1) {
  fbrequest::wire::FinishRequestBuffer(
      b, fbrequest::wire::CreateRequest(b, type, op));
  if (b.GetSize() > maxBytes)
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, detail::kRequestBytes});
  return Request::fromBytes(
      ByteBuffer(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize()));
}
std::expected<Request, Error> single(std::expected<Update, Error> update,
                                     std::string_view name) {
  if (!update) {
    if (!update.error().position) update.error().path = name;
    return std::unexpected(std::move(update.error()));
  }
  flatbuffers::FlatBufferBuilder b;
  return finishRequest(b, update->type, update->Pack(b));
}
// The generated object packer omits empty vectors. The request contract
// distinguishes a missing path/update list from a present empty one.
flatbuffers::Offset<wire::Patch> packPatch(flatbuffers::FlatBufferBuilder& b,
                                           const std::vector<uint32_t>& prefix,
                                           const std::vector<Update>& updates) {
  std::vector<Operation> types;
  std::vector<flatbuffers::Offset<void>> operations;
  for (const auto& update : updates) {
    types.push_back(update.type);
    if (const auto* patch = update.AsPatch())
      operations.push_back(
          packPatch(b, patch->offsets, patch->updates).Union());
    else if (const auto* put = update.AsPut())
      operations.push_back(
          wire::CreatePutDirect(b, &put->offsets, &put->payload).Union());
    else
      operations.push_back(update.Pack(b));
  }
  return wire::CreatePatch(b, b.CreateVector(prefix), b.CreateVector(types),
                           b.CreateVector(operations));
}
// Match the verifier budget that finishing the child on its own would
// enforce. Every operation occupies one table, even an empty patch.
bool fitsEnvelope(const std::vector<Update>& updates, size_t depthLeft,
                  size_t& tablesLeft) {
  if (updates.empty()) return true;
  if (!depthLeft || updates.size() > tablesLeft) return false;
  tablesLeft -= updates.size();
  for (const auto& op : updates)
    if (const auto* patch = op.AsPatch();
        patch && !fitsEnvelope(patch->updates, depthLeft - 1, tablesLeft))
      return false;
  return true;
}

// Inspect a builder snapshot before deep-copying it. The child's outer
// path is already absolute, and descendants store relative offsets.
std::optional<Error> chargeChildren(Limits& remaining,
                                    const std::vector<Update>& updates,
                                    size_t pathDepth, size_t depth) {
  for (size_t i = 0; i < updates.size(); ++i) {
    const auto& op = updates[i];
    std::optional<Error> error;
    if (auto* patch = op.AsPatch()) {
      const auto path = pathDepth + patch->offsets.size();
      error = detail::chargeOperation(remaining, path, depth + 1, 0);
      if (!error)
        error = chargeChildren(remaining, patch->updates, path, depth + 1);
    } else if (auto* insert = op.AsInsert())
      error =
          detail::chargeOperation(remaining, pathDepth + insert->offsets.size(),
                                  depth, insert->payload.size());
    else if (auto* put = op.AsPut())
      error =
          detail::chargeOperation(remaining, pathDepth + put->offsets.size(),
                                  depth, put->payload.size());
    else
      error = detail::chargeOperation(
          remaining, pathDepth + op.AsDelete()->offsets.size(), depth, 0);
    if (error) {
      error->operations.insert(error->operations.begin(), i);
      return error;
    }
  }
  return {};
}

// Render only the failing branch of a native snapshot. Each child is
// already schema-checked and stores a path relative to its parent.
void locateChild(const reflection::Schema& schema,
                 std::span<const uint32_t> prefix,
                 const std::vector<Update>& updates, Error& error) {
  layout::FieldIndex lookup;
  auto scope =
      detail::validatePath(&schema, schema.root_table(), Operation::Patch,
                           prefix, nullptr, nullptr, &lookup);
  auto* children = &updates;
  for (auto index : error.operations) {
    if (!scope || !scope->object) return;
    const auto& child = (*children)[index];
    const auto* patch = child.AsPatch();
    const auto& offsets = patch              ? patch->offsets
                          : child.AsInsert() ? child.AsInsert()->offsets
                          : child.AsPut()    ? child.AsPut()->offsets
                                             : child.AsDelete()->offsets;
    error.path.clear();
    scope = detail::validatePath(&schema, scope->object, child.type, offsets,
                                 nullptr, &error.path, &lookup);
    if (!patch) break;
    children = &patch->updates;
  }
}

// Old requests may contain a put replacing its enclosing patch. Such
// bytes remain replayable, but have no relative path to spell in text.
std::optional<Error> checkChildren(const wire::PatchT& patch) {
  for (size_t i = 0; i < patch.updates.size(); ++i) {
    const auto& child = patch.updates[i];
    if (const auto* nested = child.AsPatch()) {
      if (auto error = checkChildren(*nested)) {
        error->operations.insert(error->operations.begin(), i);
        return error;
      }
    } else if ((child.AsPut() && child.AsPut()->offsets.empty())
               || (child.AsDelete() && child.AsDelete()->offsets.empty())) {
      Error error{ErrorCode::InvalidPath, "put and delete need a named target"};
      error.operations.push_back(i);
      return error;
    }
  }
  return std::nullopt;
}
}  // namespace

std::expected<Request, Error> detail::finishPatch(
    const std::vector<uint32_t>& scope,
    const std::vector<wire::OperationUnion>& updates, size_t maxBytes) {
  flatbuffers::FlatBufferBuilder b;
  const auto patch = packPatch(b, scope, updates);
  return finishRequest(b, Operation::Patch, patch.Union(), maxBytes);
}

std::expected<Request, Error> insert(const reflection::Schema& schema,
                                     std::string_view path,
                                     const Value& value) {
  return single(makeUpdate(schema, path, &value, true), path);
}
std::expected<Request, Error> insert(const Path& path, const Value& value) {
  return single(makeUpdate(path, &value, {}, true), path.text());
}
std::expected<Request, Error> put(const reflection::Schema& schema,
                                  std::string_view path, const Value& value) {
  return single(makeUpdate(schema, path, &value), path);
}
std::expected<Request, Error> remove(const reflection::Schema& schema,
                                     std::string_view path) {
  return single(makeUpdate(schema, path, nullptr), path);
}
std::expected<Request, Error> put(const Path& path, const Value& value) {
  return single(makeUpdate(path, &value), path.text());
}
std::expected<Request, Error> remove(const Path& path) {
  return single(makeUpdate(path, nullptr), path.text());
}

PatchBuilder::PatchBuilder(const reflection::Schema& schema,
                           std::string_view scope, std::optional<Limits> limits)
    : schema_(&schema),
      scope_(scope),
      remaining_(limits),
      maxBytes_(limits ? limits->maxRequestBytes
                       : FLATBUFFERS_MAX_BUFFER_SIZE - 1) {
  if (auto error = detail::rootError(schema)) {
    error_ = std::move(error);
    return;
  }
  if (remaining_) {
    error_ = detail::chargeOperation(*remaining_, 0, 1, 0);
    if (error_) return;
  }
  if (scope.empty()) return;
  auto path = resolvePath(schema, scope);
  if (!path) {
    error_ = std::move(path.error());
    return;
  }
  if (detail::Destination::from(*path).denied(Operation::Patch)) {
    error_.emplace(ErrorCode::InvalidPath, "invalid patch scope");
    error_->path = scope;
    return;
  }
  if (remaining_ && path->offsets().size() > remaining_->maxPathDepth) {
    error_.emplace(ErrorCode::ResourceLimit, detail::kPathLimit);
    error_->path = scope;
    return;
  }
  prefix_.assign(path->offsets().begin(), path->offsets().end());
}
PatchBuilder& PatchBuilder::add(std::string_view path, const Value* value,
                                bool inserting) {
  if (error_) return *this;
  if (remaining_ && !remaining_->maxOperations)
    return fail({ErrorCode::ResourceLimit, detail::kOperationLimit});
  auto full = scope_;
  if (!full.empty()) full += '.';
  full.append(path);
  auto resolved = resolvePath(*schema_, full);
  if (!resolved) {
    auto error = std::move(resolved.error());
    const auto prefix = full.size() - path.size();
    error.path.erase(0, prefix);
    if (error.position) *error.position -= std::min(prefix, *error.position);
    return fail(std::move(error));
  }
  return add(*resolved, value, path, inserting);
}
PatchBuilder& PatchBuilder::add(const Path& path, const Value* value,
                                std::string_view spelling, bool inserting) {
  if (error_) return *this;
  if (&path.schema() != schema_) {
    Error error{ErrorCode::SchemaMismatch, "path belongs to another schema"};
    error.path = spelling;
    return fail(std::move(error));
  }
  if (remaining_) {
    auto error =
        detail::chargeOperation(*remaining_, path.offsets().size(), 1, 0);
    auto available = remaining_->maxRequestBytes;
    if (!error && value && !detail::ValueEncoder::fits(*value, available))
      error.emplace(ErrorCode::ResourceLimit, detail::kRequestBytes);
    if (error) {
      error->path = spelling;
      return fail(std::move(*error));
    }
  }
  auto op = makeUpdate(path, value, prefix_, inserting);
  if (!op) {
    op.error().path = spelling;
    return fail(std::move(op.error()));
  }
  if (remaining_ && value) {
    const auto bytes = inserting ? op->AsInsert()->payload.size()
                                 : op->AsPut()->payload.size();
    if (bytes > remaining_->maxRequestBytes) {
      Error error{ErrorCode::ResourceLimit, detail::kRequestBytes};
      error.path = spelling;
      return fail(std::move(error));
    }
    remaining_->maxRequestBytes -= bytes;
  }
  updates_.push_back(std::move(*op));
  return *this;
}
PatchBuilder& PatchBuilder::put(std::string_view path, const Value& value) {
  return add(path, &value);
}
PatchBuilder& PatchBuilder::insert(std::string_view path, const Value& value) {
  return add(path, &value, true);
}
PatchBuilder& PatchBuilder::remove(std::string_view path) {
  return add(path, nullptr);
}
PatchBuilder& PatchBuilder::put(const Path& path, const Value& value) {
  return add(path, &value, path.text());
}
PatchBuilder& PatchBuilder::insert(const Path& path, const Value& value) {
  return add(path, &value, path.text(), true);
}
PatchBuilder& PatchBuilder::remove(const Path& path) {
  return add(path, nullptr, path.text());
}
PatchBuilder& PatchBuilder::fail(Error error) {
  error.operations.insert(error.operations.begin(), updates_.size());
  error_ = std::move(error);
  return *this;
}

PatchBuilder& PatchBuilder::appendRoot(Update update) {
  auto& path = update.AsPatch()    ? update.AsPatch()->offsets
               : update.AsInsert() ? update.AsInsert()->offsets
               : update.AsPut()    ? update.AsPut()->offsets
                                   : update.AsDelete()->offsets;
  if (path.size() < prefix_.size()
      || !std::equal(prefix_.begin(), prefix_.end(), path.begin())) {
    return fail({ErrorCode::InvalidPath,
                 "operation must target the patch scope or a descendant"});
  }
  // Only patch has a spelling for an empty relative path.
  if (!update.AsPatch() && path.size() == prefix_.size()) {
    Error error{ErrorCode::InvalidPath,
                "put and delete must target a descendant of the patch scope"};
    error.path = scope_;
    return fail(std::move(error));
  }
  if (const auto* patch = update.AsPatch()) {
    if (auto error = checkChildren(*patch)) return fail(std::move(*error));
  }
  path.erase(path.begin(), path.begin() + prefix_.size());
  updates_.push_back(std::move(update));
  return *this;
}

PatchBuilder& PatchBuilder::append(RequestView request) {
  if (error_) return *this;
  if (remaining_) {
    if (auto check = detail::chargeRequest(*schema_, request, *remaining_, 1);
        !check)
      return fail(std::move(check.error()));
  }
  const auto& wireRequest = request.serialized();
  std::optional<Error> error;
  layout::FieldIndex lookup;
  if (!detail::wellFormed(lookup, schema_, schema_->root_table(),
                          request.operation(), wireRequest.operation(),
                          detail::ValidationPhase::Construction, &error)) {
    detail::locateError(*schema_, request, *error);
    return fail(std::move(*error));
  }
  wire::RequestT child;
  wireRequest.UnPackTo(&child);
  return appendRoot(std::move(child.operation));
}

PatchBuilder& PatchBuilder::append(const PatchBuilder& child) {
  if (error_) return *this;
  if (schema_ != child.schema_)
    return fail(
        {ErrorCode::SchemaMismatch, "nested builder uses a different schema"});
  if (child.error_) return fail(*child.error_);
  if (remaining_) {
    if (auto error =
            detail::chargeOperation(*remaining_, child.prefix_.size(), 2, 0)) {
      error->path = child.scope_;
      return fail(std::move(*error));
    }
    if (auto error = chargeChildren(*remaining_, child.updates_,
                                    child.prefix_.size(), 2)) {
      locateChild(*schema_, child.prefix_, child.updates_, *error);
      return fail(std::move(*error));
    }
  }
  // The charges made while building are a lower bound. Only serializing the
  // child tells whether it meets its own byte limit. Leave a child outside
  // this scope to appendRoot, since no limit would make it fit.
  const bool inScope =
      child.prefix_.size() >= prefix_.size()
      && std::equal(prefix_.begin(), prefix_.end(), child.prefix_.begin());
  if (inScope && child.maxBytes_ < Limits{}.maxRequestBytes) {
    if (auto finished = child.finish(); !finished) {
      finished.error().path = child.scope_;
      return fail(std::move(finished.error()));
    }
  }
  const flatbuffers::Verifier::Options limits;
  // Reserve the child's Request and its root Patch.
  size_t tablesLeft = limits.max_tables - 2;
  if (!fitsEnvelope(child.updates_, limits.max_depth - 2, tablesLeft))
    return fail({ErrorCode::InvalidRequest, "invalid request"});
  // Snapshot before modifying updates_, including when child is *this.
  wire::PatchT snapshot;
  snapshot.offsets = child.prefix_;
  snapshot.updates = child.updates_;
  Update update;
  update.Set(std::move(snapshot));
  return appendRoot(std::move(update));
}

std::expected<Request, Error> PatchBuilder::finish() const {
  if (error_) return std::unexpected(*error_);
  return detail::finishPatch(prefix_, updates_, maxBytes_);
}
}  // namespace fbrequest
