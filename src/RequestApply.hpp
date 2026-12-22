#pragma once
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>

#include "fbrequest/Apply.hpp"
#include "fbrequest/Edit.hpp"
#include "fbrequest/Error.hpp"
#include "fbrequest/Inspect.hpp"
#include "fbrequest/Limits.hpp"
#include "fbrequest/RequestTypes.hpp"

// Internal to the library; not part of the installed public headers. The
// function below is an external symbol of the library all the same, reached
// only by code that includes this header from src/, which the tests do to
// name a bound small enough to reach.

namespace fbrequest::detail {
struct VectorLimit;
class BuilderBudget;

// The reference mode threads the same request through ordinary scratch
// rebuilds. It is private so callers cannot depend on a particular strategy.
enum class PatchMode { Optimized, Sequential };
std::expected<ByteBuffer, Error> editWithMode(DocumentView source,
                                              RequestView request,
                                              EditOptions options,
                                              PatchMode mode);

std::expected<void, Error> editIntoWithMode(
    flatbuffers::FlatBufferBuilder& destination, DocumentView source,
    RequestView request, EditOptions options, PatchMode mode);

// Validate offsets relative to a patch scope. A successful result names
// the target object, or nullptr for a non-object endpoint.
std::expected<const reflection::Object*, Error> validatePath(
    const reflection::Schema* schema, const reflection::Object* scope,
    Operation operation, std::span<const uint32_t> path,
    size_t* tableDepth = nullptr, std::string* spelling = nullptr);
// Recover a canonical path relative to the failing operation's patch.
void locateError(const reflection::Schema& schema, RequestView request,
                 Error& error);

inline Error applicationError(ApplyOutcome outcome) {
  if (outcome == ApplyOutcome::NotStored)
    return {ErrorCode::NotStored,
            "the input does not store what the request deletes"};
  return {ErrorCode::Refused, "the request cannot be applied faithfully"};
}

std::expected<void, Error> checkRequestLimits(const reflection::Schema& schema,
                                              RequestView request,
                                              const Limits& limits);

// `tryApplyRequest`, with the most bytes the vectors a request grows may take,
// counting what `fbb` already holds, given as `largestGrownVectorBytes`
// rather than kLargestGrownVectorBytes. The bound is decided once, against
// the size of `fbb` on entry, before anything is built: a request it refuses
// is Refused, and every vector a request it accepts grows is grown. What the
// rest of the table copies beside them is not counted.
//
// @param fbb As for `tryApplyRequest`.
// @param schema As for `tryApplyRequest`.
// @param sourceTable As for `tryApplyRequest`.
// @param request As for `tryApplyRequest`.
// @param useStringPooling As for `tryApplyRequest`.
// @param largestGrownVectorBytes The most bytes `fbb` may hold on entry and
//     in the vectors a request grows, or builds whole, together. A value
//     above kLargestGrownVectorBytes is taken as kLargestGrownVectorBytes.
// @return As for `tryApplyRequest`.
[[nodiscard]] ApplyResult tryApplyRequestGrowingWithin(
    flatbuffers::FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const flatbuffers::Table* sourceTable,
    const fbrequest::wire::Request* request, bool useStringPooling,
    uint64_t largestGrownVectorBytes, std::optional<Error>* error = nullptr,
    const VectorLimit* limit = nullptr, BuilderBudget* storage = nullptr,
    detail::PatchMode mode = detail::PatchMode::Optimized);

}  // namespace fbrequest::detail
