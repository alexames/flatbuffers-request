#pragma once
#include "fbrequest/RequestTypes.hpp"

// Source compatibility for consumers of the original umbrella header.
// New applications may opt out when they have their own serialized types.
#ifndef FBREQUEST_NO_LEGACY_NAMES
namespace serialized {
using namespace ::fbrequest::wire;
}
#endif
