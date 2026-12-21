#pragma once
#include <cstdint>
#include <string>

#include "flatbuffers/reflection.h"
#include "flatbuffers/util.h"
#include "gtest/gtest.h"

namespace fbrequest::test {
// The caller owns the verified bytes for as long as it uses GetSchema.
inline ::testing::AssertionResult loadTestSchema(std::string& bytes) {
  constexpr auto path = FBREQUEST_TEST_SCHEMA_PATH;
  if (!flatbuffers::LoadFile(path, true, &bytes))
    return ::testing::AssertionFailure()
           << "Cannot load " << path << ". Rebuild the TestSchemas target.";
  flatbuffers::Verifier verifier(reinterpret_cast<const uint8_t*>(bytes.data()),
                                 bytes.size());
  if (!reflection::VerifySchemaBuffer(verifier)
      || !reflection::GetSchema(bytes.data())->root_table())
    return ::testing::AssertionFailure()
           << "Invalid reflection schema at " << path
           << ". Regenerate test_schema.bfbs.";
  return ::testing::AssertionSuccess();
}
}  // namespace fbrequest::test
