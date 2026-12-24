#pragma once
#include <cstdint>
#include <expected>
#include <span>

#include "fbrequest/Error.hpp"
#include "fbrequest/Inspect.hpp"
#include "fbrequest/Limits.hpp"
#include "fbrequest/RequestTypes.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest {
struct DiffOptions {
  // Caps the request as parsing does, and the check described below as an
  // edit does. Editing under stricter limits can refuse the request.
  Limits limits{};
};

// Build a patch that turns `before` into `after`. Equal documents give a
// patch with no operations. Both views must use the same schema instance, or
// the result is a SchemaMismatch.
//
// Documents are equal when they store the same fields with the same values,
// union members, and vector lengths and order. Layout, sharing, struct
// padding and the file identifier do not count. A stored default differs from
// an omitted field, and 0.0 differs from -0.0. NaNs compare by sign and
// payload, but a signaling float32 NaN equals its quiet form.
//
// The patch is applied to `before` and compared with `after` before it is
// returned, so this costs at least one edit. Failures:
//  - Refused: a document stores content the schema does not describe, or
//    `after` has a keyed vector whose changed keys are out of order.
//  - ResourceLimit: the request or the edited document exceeds a limit.
// Error::path names the field where one applies.
//
// The patch assumes the exact contents of `before`. Applying it to another
// document can succeed with a meaningless result.
[[nodiscard]] std::expected<Request, Error> diff(DocumentView before,
                                                 DocumentView after,
                                                 DiffOptions options = {});
[[nodiscard]] std::expected<Request, Error> diff(
    const reflection::Schema& schema, std::span<const uint8_t> before,
    std::span<const uint8_t> after, DiffOptions options = {});
}  // namespace fbrequest
