#pragma once
#include <cstddef>
#include <cstdint>
#include <expected>
#include <vector>

#include "fbrequest/Error.hpp"
#include "fbrequest/RequestTypes.hpp"

namespace fbrequest::detail {
// Serialize a patch at the offset path `scope`. Returns ResourceLimit if the
// request takes more than `maxBytes`.
std::expected<Request, Error> finishPatch(
    const std::vector<uint32_t>& scope,
    const std::vector<wire::OperationUnion>& updates, size_t maxBytes);
}  // namespace fbrequest::detail
