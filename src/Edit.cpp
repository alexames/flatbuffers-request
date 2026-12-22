#include "fbrequest/Edit.hpp"

#include <algorithm>
#include <utility>

#include "ApplyInternal.hpp"
#include "ElementIndex.hpp"
#include "RequestApply.hpp"
#include "TableCopy.hpp"
#include "fbrequest/Buffer.hpp"
#include "fbrequest/Inspect.hpp"
#include "fbrequest/Parse.hpp"

namespace fbrequest {
namespace {
// Only replay paths after successful application. At this point every
// deletion removed its target and every insert shifted exactly one suffix.
void trackChanges(layout::FieldIndex& lookup, const reflection::Schema& schema,
                  const reflection::Object* scope, Operation operation,
                  const void* data, detail::IndexChanges* changes) {
  if (operation == Operation::Put && changes->children.empty()
      && changes->shifts.empty())
    return;
  const auto node = detail::decodeOperation(operation, data);
  auto path = detail::operationPath(node.offsets);
  while (!path.empty()) {
    if (scope->is_struct()) return;
    const auto* field = layout::fieldAtOffset(scope, path.front(), &lookup);
    const auto* type = field->type();
    auto kind = type->base_type();
    if (kind != reflection::Obj && kind != reflection::Union
        && kind != reflection::Vector)
      return;
    changes = &changes->children[path.front()];
    path = path.subspan(1);
    if (kind == reflection::Vector && !path.empty()) {
      kind = type->element();
      if (kind != reflection::Obj && kind != reflection::Union) return;
      const auto index = path.front();
      path = path.subspan(1);
      if ((operation == Operation::Insert || operation == Operation::Delete)
          && (path.empty()
              || (kind == reflection::Union && path.size() == 1))) {
        changes->shifts.push_back({index, operation == Operation::Insert});
        return;
      }
      auto old = changes->original(index);
      if (!old) return;  // An inserted parent has no inherited key sequences.
      changes = &changes->children[*old];
    }
    if (kind == reflection::Union && !path.empty()) {
      type = layout::unionMemberType(&schema, type->index(), path.front());
      changes = &changes->children[path.front()];
      path = path.subspan(1);
      kind = type->base_type();
    }
    if (kind == reflection::Obj) scope = layout::objectOf(&schema, type);
  }
  if (!node.patch) {
    // A replacement discards prior shifts within the replaced subtree.
    *changes = {};
    return;
  }
  for (flatbuffers::uoffset_t i = 0; i < node.patch->updates()->size(); ++i)
    trackChanges(lookup, schema, scope, node.patch->updates_type()->Get(i),
                 node.patch->updates()->Get(i), changes);
}
}  // namespace

static std::expected<void, Error> buildEdit(
    flatbuffers::FlatBufferBuilder& destination, DocumentView view,
    RequestView request, EditOptions options, detail::BuilderBudget* storage,
    detail::PatchMode mode) try {
  const auto& schema = view.schema();
  const auto source = view.bytes();
  if (auto check = detail::checkRequestLimits(schema, request, options.limits);
      !check)
    return std::unexpected(std::move(check.error()));
  destination.Clear();
  std::optional<Error> failure;
  detail::VectorUsage usage{options.limits.maxOutputBytes};
  const detail::VectorLimit limit{
      std::min<uint64_t>(options.limits.maxVectorBytes,
                         options.limits.maxOutputBytes),
      &usage};
  auto applied = detail::tryApplyRequestGrowingWithin(
      destination, &schema, flatbuffers::GetAnyRoot(source.data()),
      &request.serialized(), options.useStringPooling,
      detail::kLargestGrownVectorBytes, &failure, &limit, storage, mode);
  if (applied.outcome != ApplyOutcome::Applied || usage.exceeded) {
    if (!failure) failure = detail::applicationError(applied.outcome);
    if (usage.pastEnd) {
      failure->code = ErrorCode::InvalidPath;
      failure->message = "insertion index exceeds vector length";
    } else if (usage.exceeded) {
      failure->code = ErrorCode::ResourceLimit;
      failure->message = "vector storage exceeds configured byte limit";
    }
    detail::locateError(schema, request, *failure);
    return std::unexpected(std::move(*failure));
  }
  finishBuffer(destination, schema, applied.root);
  if (destination.GetSize() > options.limits.maxOutputBytes)
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, "finished output exceeds byte limit"});
  detail::IndexChanges changes;
  layout::FieldIndex lookup;
  trackChanges(lookup, schema, schema.root_table(), request.operation(),
               request.serialized().operation(), &changes);
  detail::OutputChecks output{flatbuffers::GetAnyRoot(source.data()),
                              changes.children.empty() ? nullptr : &changes};
  if (!detail::verifyTableStructure(
          &schema, schema.root_table(),
          {destination.GetBufferPointer(), destination.GetSize()}, {},
          &output)) {
    if (output.exceeded())
      return std::unexpected(Error{ErrorCode::ResourceLimit,
                                   "edited output exceeds verifier limits"});
    return std::unexpected(
        Error{ErrorCode::Refused, "edited output failed verification"});
  }
  if (output.unordered)
    return std::unexpected(
        Error{ErrorCode::Refused,
              "changed vector keys must be in nondecreasing order"});
  return {};
} catch (detail::TableTooWide& failure) {
  // The patch shortcuts cannot tell which operation overflowed. Repeat the
  // patch in order, which also reports a limit the shortcut avoided.
  if (mode == detail::PatchMode::Optimized
      && request.operation() == Operation::Patch) {
    // Return the failed build's capacity to the budget first.
    if (storage) destination.Reset();
    return buildEdit(destination, view, request, options, storage,
                     detail::PatchMode::Sequential);
  }
  // Do not leave the caller's builder inside the table.
  destination.Clear();
  Error error{ErrorCode::ResourceLimit, detail::tableSizeError(*failure.table)};
  error.operations = std::move(failure.operations);
  detail::locateError(view.schema(), request, error);
  return std::unexpected(std::move(error));
} catch (detail::BuilderBudget::Exceeded& failure) {
  Error error{ErrorCode::ResourceLimit, "builder storage exceeds byte limit"};
  error.operations = std::move(failure.operations);
  detail::locateError(view.schema(), request, error);
  return std::unexpected(std::move(error));
}

std::expected<DocumentView, Error> editInto(
    flatbuffers::FlatBufferBuilder& destination,
    const reflection::Schema& schema, std::span<const uint8_t> source,
    RequestView request, EditOptions options) {
  auto view = DocumentView::fromBytes(schema, source);
  if (!view) return std::unexpected(std::move(view.error()));
  return editInto(destination, *view, request, options);
}

std::expected<DocumentView, Error> editInto(
    flatbuffers::FlatBufferBuilder& destination, DocumentView view,
    RequestView request, EditOptions options) {
  auto result = detail::editIntoWithMode(destination, view, request, options,
                                         detail::PatchMode::Optimized);
  if (!result) return std::unexpected(std::move(result.error()));
  return DocumentView(view.schema(),
                      {destination.GetBufferPointer(), destination.GetSize()});
}

std::expected<void, Error> detail::editIntoWithMode(
    flatbuffers::FlatBufferBuilder& destination, DocumentView view,
    RequestView request, EditOptions options, PatchMode mode) {
  const auto source = view.bytes();
  if (destination.GetSize()
      && destination.GetCurrentBufferPointer() == source.data())
    return std::unexpected(Error{ErrorCode::InvalidArgument,
                                 "source and destination must be independent"});
  // A caller's builder may have an arbitrary allocator and retained capacity.
  // Publish a bounded build only after the completed bytes pass verification.
  detail::BuilderBudget storage(options.limits);
  flatbuffers::FlatBufferBuilder staged(1024, storage.active());
  auto& builder = storage.active() ? staged : destination;
  auto result =
      buildEdit(builder, view, request, options, storage.active(), mode);
  if (!result) return std::unexpected(std::move(result.error()));
  if (storage.active()) {
    destination.Clear();
    destination.TrackMinAlign(staged.GetBufferMinAlignment());
    destination.PushFlatBuffer(staged.GetBufferPointer(), staged.GetSize());
  }
  return {};
}

std::expected<ByteBuffer, Error> edit(const reflection::Schema& schema,
                                      std::span<const uint8_t> source,
                                      RequestView request,
                                      EditOptions options) {
  auto view = DocumentView::fromBytes(schema, source);
  if (!view) return std::unexpected(std::move(view.error()));
  return edit(*view, request, options);
}

std::expected<ByteBuffer, Error> edit(DocumentView source, RequestView request,
                                      EditOptions options) {
  return detail::editWithMode(source, request, options,
                              detail::PatchMode::Optimized);
}

std::expected<ByteBuffer, Error> detail::editWithMode(DocumentView source,
                                                      RequestView request,
                                                      EditOptions options,
                                                      PatchMode mode) {
  detail::BuilderBudget storage(options.limits);
  flatbuffers::FlatBufferBuilder dest(1024, storage.active());
  auto result =
      buildEdit(dest, source, request, options, storage.active(), mode);
  if (!result) return std::unexpected(std::move(result.error()));
  return ByteBuffer(dest.GetBufferPointer(),
                    dest.GetBufferPointer() + dest.GetSize());
}

std::expected<ByteBuffer, Error> edit(DocumentView source,
                                      std::string_view text,
                                      EditOptions options) {
  auto request = parse(source.schema(), text, options.limits);
  if (!request) return std::unexpected(std::move(request.error()));
  return edit(source, request->view(), options);
}

std::expected<ByteBuffer, Error> edit(const reflection::Schema& schema,
                                      std::span<const uint8_t> source,
                                      std::string_view text,
                                      EditOptions options) {
  auto request = parse(schema, text, options.limits);
  if (!request) return std::unexpected(std::move(request.error()));
  return edit(schema, source, request->view(), options);
}
}  // namespace fbrequest
