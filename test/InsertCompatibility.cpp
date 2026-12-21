// Also compiled against the frozen pre-insertion reader (54119d5).
#include <filesystem>

#include "TestSchema.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "gtest/gtest.h"
#include "test_schema_generated.h"
namespace {
using namespace fbrequest;

TEST(WireCompatibility, ReplaysFrozenOperationsWithKnownTagsOnly) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  const auto load = [](const char* file) {
    auto path = std::filesystem::path(__FILE__).parent_path() / "golden" / file;
    std::string data;
    EXPECT_TRUE(flatbuffers::LoadFile(path.string().c_str(), true, &data));
    return ByteBuffer(data.begin(), data.end());
  };
  auto input = load("input.bin");
  auto original = input;
  constexpr bool supportsInsert = static_cast<int>(Operation::MAX) >= 4;
  for (const auto& [file, text] :
       {std::pair{"put-i8.fbrq", "put i8 99"},
        {"insert.fbrq", "insert i32_vector[0] 7"},
        {"insert-patch.fbrq",
         "patch {put i32 21; patch {insert i32_vector[0] 9}}"},
        {"insert-union.fbrq", "insert number_vector[0].Integer {value:11}"}}) {
    SCOPED_TRACE(file);
    auto bytes = load(file);
    ASSERT_FALSE(bytes.empty());
    auto mismatch = readBound(bytes, "other");
    ASSERT_FALSE(mismatch);
    EXPECT_EQ(mismatch.error().code, ErrorCode::SchemaMismatch);
    flatbuffers::Verifier outer(bytes.data(), bytes.size());
    ASSERT_TRUE(outer.VerifyBuffer<wire::BoundRequest>("FBRQ"));
    const auto* envelope =
        flatbuffers::GetRoot<wire::BoundRequest>(bytes.data());
    const auto* request = envelope->request();
    auto raw = RequestView::fromBytes({request->data(), request->size()});
    auto bound = readBound(bytes, "matcher/1");
    const bool supported =
        supportsInsert || std::string_view(file) == "put-i8.fbrq";
    if (!supported && std::string_view(file) != "insert-patch.fbrq") {
      EXPECT_FALSE(bound);
      EXPECT_FALSE(raw);
      continue;
    }
    ASSERT_TRUE(bound && raw);
    for (auto view : {*raw, *bound}) {
      auto result = edit(schema, input, view);
      auto description = describe(schema, view);
      if (supported) {
        ASSERT_TRUE(result && description);
        auto expected = edit(schema, input, text);
        ASSERT_TRUE(expected);
        EXPECT_EQ(*result, *expected);
        auto replay = edit(schema, input, description->format());
        ASSERT_TRUE(replay);
        EXPECT_EQ(*result, *replay);
        flatbuffers::Verifier verifier(result->data(), result->size());
        EXPECT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier));
      } else {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code, ErrorCode::InvalidRequest);
        EXPECT_FALSE(description);
        flatbuffers::FlatBufferBuilder b;
        EXPECT_EQ(tryApplyRequest(b, schema,
                                  *flatbuffers::GetAnyRoot(input.data()), view)
                      .outcome,
                  ApplyOutcome::Refused);
        EXPECT_EQ(b.GetSize(), 0);
      }
      EXPECT_EQ(input, original);
    }
  }
}
}  // namespace
