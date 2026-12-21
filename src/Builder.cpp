#include "fbrequest/Builder.hpp"

#include <type_traits>
#include <utility>

#include "PayloadValue.hpp"
#include "RequestApply.hpp"

namespace fbrequest {
struct detail::ValueEncoder {
  static ByteBuffer encode(const Value& input) {
    flexbuffers::Builder b;
    std::visit(
        [&b](const auto& value) {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::same_as<T, bool>)
            b.Bool(value);
          else if constexpr (std::same_as<T, int64_t>)
            b.Int(value);
          else if constexpr (std::same_as<T, uint64_t>)
            b.UInt(value);
          else if constexpr (std::same_as<T, double>)
            b.Double(value);
          else
            b.String(value);
        },
        input.data_);
    b.Finish();
    return b.GetBuffer();
  }
};

ByteBuffer Value::encode() const { return detail::ValueEncoder::encode(*this); }

namespace {
using Update = fbrequest::wire::OperationUnion;
std::expected<Update, Error> makeUpdate(const Path& path, const Value* value,
                                        size_t skip = 0) {
  const auto& schema = path.schema();
  if (skip >= path.offsets().size())
    return std::unexpected(Error{ErrorCode::InvalidPath, "invalid edit path"});
  const auto target = detail::validatePath(
      &schema, schema.root_table(), value ? Operation::Put : Operation::Delete,
      path.offsets());
  if (!target) return std::unexpected(target.error());
  const auto offsets = path.offsets().subspan(skip);
  Update update;
  if (value) {
    fbrequest::wire::PutT p;
    p.offsets.assign(offsets.begin(), offsets.end());
    p.payload = detail::ValueEncoder::encode(*value);
    if (!payloadFits(&schema, path.field().type(), path.isElement(),
                     flexbuffers::GetRoot(p.payload)))
      return std::unexpected(
          Error{ErrorCode::InvalidValue, "value does not match the field"});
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
                                        const Value* value, size_t skip = 0) {
  auto path = resolvePath(schema, name);
  if (!path)
    return std::unexpected(Error{ErrorCode::InvalidPath, "invalid edit path"});
  return makeUpdate(*path, value, skip);
}
std::expected<Request, Error> finishRequest(flatbuffers::FlatBufferBuilder& b,
                                            Operation type,
                                            flatbuffers::Offset<void> op) {
  fbrequest::wire::FinishRequestBuffer(
      b, fbrequest::wire::CreateRequest(b, type, op));
  auto req = Request::fromBytes(
      ByteBuffer(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize()));
  if (!req)
    return std::unexpected(Error{ErrorCode::InvalidRequest, "invalid request"});
  return std::move(*req);
}
std::expected<Request, Error> single(std::expected<Update, Error> update,
                                     std::string_view name) {
  if (!update) {
    update.error().path = name;
    return std::unexpected(std::move(update.error()));
  }
  flatbuffers::FlatBufferBuilder b;
  return finishRequest(b, update->type, update->Pack(b));
}
}  // namespace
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
                           std::string_view scope)
    : schema_(&schema), scope_(scope) {
  if (!schema.root_table() || schema.root_table()->is_struct()) {
    error_.emplace(ErrorCode::InvalidSchema, "schema needs a root table");
    return;
  }
  if (scope.empty()) return;
  auto path = resolvePath(schema, scope);
  if (!path
      || !detail::validatePath(&schema, schema.root_table(), Operation::Patch,
                               path->offsets())) {
    error_.emplace(ErrorCode::InvalidPath, "invalid patch scope");
    error_->path = scope;
    return;
  }
  prefix_.assign(path->offsets().begin(), path->offsets().end());
}
PatchBuilder& PatchBuilder::add(std::string_view path, const Value* value) {
  if (error_) return *this;
  auto full = scope_;
  if (!full.empty()) full += '.';
  full.append(path);
  auto op = makeUpdate(*schema_, full, value, prefix_.size());
  if (!op) {
    error_ = std::move(op.error());
    error_->path = path;
    error_->operations.push_back(updates_.size());
  } else
    updates_.push_back(std::move(*op));
  return *this;
}
PatchBuilder& PatchBuilder::put(std::string_view path, const Value& value) {
  return add(path, &value);
}
PatchBuilder& PatchBuilder::remove(std::string_view path) {
  return add(path, nullptr);
}
std::expected<Request, Error> PatchBuilder::finish() const {
  if (error_) return std::unexpected(*error_);
  flatbuffers::FlatBufferBuilder b;
  std::vector<Operation> types;
  std::vector<flatbuffers::Offset<void>> operations;
  for (const auto& update : updates_) {
    types.push_back(update.type);
    operations.push_back(update.Pack(b));
  }
  auto patch = fbrequest::wire::CreatePatch(b, b.CreateVector(prefix_),
                                            b.CreateVector(types),
                                            b.CreateVector(operations));
  return finishRequest(b, Operation::Patch, patch.Union());
}
}  // namespace fbrequest
