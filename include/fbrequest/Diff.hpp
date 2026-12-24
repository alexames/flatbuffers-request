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

// Build a request that turns `before` into `after`. The result is a patch at
// the root, with no operations for equal documents. Both views must use the
// same schema instance, or the result is a SchemaMismatch.
//
// Documents are equal when they store the same fields with the same values,
// union members, and vector lengths and order. Layout, sharing, struct
// padding and the file identifier do not count. A stored default differs from
// an omitted field, except that a union stored as NONE equals an omitted one.
// 0.0 differs from -0.0. NaNs compare by sign and payload, but a signaling
// float32 NaN equals its quiet form.
//
// A vector is edited by element where that makes a smaller request than
// replacing it. The request can then contain Insert, which readers older than
// 0.7 refuse.
//
// A request with operations is applied to `before` and compared with `after`
// before it is returned. An edit can rebuild the document once per operation,
// so many small changes to a large document are slow. Failures:
//  - Refused: either document stores content that a copy cannot reproduce,
//    such as fields the schema does not declare. Or `after` has a keyed vector
//    whose keys an edit would refuse, usually because they are out of order.
//  - ResourceLimit: even a replacement of the whole document exceeds a limit.
// Error::path names the table, vector or field where one applies.
//
// The request assumes the exact contents of `before`. Applying it to another
// document can succeed with a meaningless result.
[[nodiscard]] std::expected<Request, Error> diff(DocumentView before,
                                                 DocumentView after,
                                                 DiffOptions options = {});
[[nodiscard]] std::expected<Request, Error> diff(
    const reflection::Schema& schema, std::span<const uint8_t> before,
    std::span<const uint8_t> after, DiffOptions options = {});
}  // namespace fbrequest
