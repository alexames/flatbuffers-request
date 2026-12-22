// Also compiled against the released v0.6.0 reader in test/compatibility.
#include <filesystem>

#include "TestSchema.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"
#ifndef FBREQUEST_READER_060
#include "test_schema_generated.h"
#endif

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
#ifdef FBREQUEST_READER_060
  static_assert(static_cast<int>(Operation::MAX) == 3);
  constexpr bool supportsInsert = false;
#else
  static_assert(static_cast<int>(Operation::MAX) >= 4);
  constexpr bool supportsInsert = true;
#endif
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
      ASSERT_FALSE(bound);
      EXPECT_EQ(bound.error().code, ErrorCode::InvalidRequest);
      EXPECT_FALSE(raw);
      continue;
    }
    ASSERT_TRUE(bound && raw);
    for (auto view : {*raw, *bound}) {
      auto result = edit(schema, input, view);
#ifdef FBREQUEST_READER_060
      if (!supported) {
        // v0.6 reports unknown nested tags during its limits walk.
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
        flatbuffers::FlatBufferBuilder b;
        auto applied =
            tryApplyRequest(b, &schema, flatbuffers::GetAnyRoot(input.data()),
                            &view.serialized());
        EXPECT_EQ(applied.outcome, ApplyOutcome::Refused);
        EXPECT_EQ(b.GetSize(), 0);
        EXPECT_EQ(input, original);
        continue;
      }
#endif
      ASSERT_TRUE(result);
      if (std::string_view(file) == "put-i8.fbrq")
        EXPECT_EQ(*result, load("expected.bin"));
      auto expected = edit(schema, input, text);
      ASSERT_TRUE(expected);
      EXPECT_EQ(*result, *expected);
#ifndef FBREQUEST_READER_060
      auto description = describe(schema, view);
      ASSERT_TRUE(description);
      auto replay = edit(schema, input, description->format());
      ASSERT_TRUE(replay);
      EXPECT_EQ(*result, *replay);
      flatbuffers::Verifier verifier(result->data(), result->size());
      EXPECT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier));
#endif
      EXPECT_EQ(input, original);
    }
  }
}

// Frozen at 1877600 with FlatBuffers 25.12.19.
// bindSchema(parse(schema, "patch {put xs[1] 7; delete xs[0]}"), "xs-v1").
// Keep these bytes independent of the current writer.
TEST(WireCompatibility, ReadsPreInsertionPatchAndEnvelope) {
  alignas(8) static constexpr uint8_t fixture[] = {
      16,  0,   0,   0,   70, 66, 82, 81, 8,  0, 12,  0, 4,  0, 8,  0, 8,  0,
      0,   0,   156, 0,   0,  0,  4,  0,  0,  0, 144, 0, 0,  0, 12, 0, 0,  0,
      8,   0,   14,  0,   7,  0,  8,  0,  8,  0, 0,   0, 0,  0, 0,  2, 16, 0,
      0,   0,   0,   0,   10, 0,  16, 0,  4,  0, 8,   0, 12, 0, 10, 0, 0,  0,
      100, 0,   0,   0,   8,  0,  0,  0,  12, 0, 0,   0, 2,  0, 0,  0, 1,  3,
      0,   0,   2,   0,   0,  0,  44, 0,  0,  0, 12,  0, 0,  0, 0,  0, 6,  0,
      8,   0,   4,   0,   6,  0,  0,  0,  4,  0, 0,   0, 2,  0, 0,  0, 4,  0,
      0,   0,   0,   0,   0,  0,  8,  0,  12, 0, 4,   0, 8,  0, 8,  0, 0,  0,
      16,  0,   0,   0,   4,  0,  0,  0,  3,  0, 0,   0, 7,  4, 1,  0, 2,  0,
      0,   0,   4,   0,   0,  0,  1,  0,  0,  0, 0,   0, 0,  0, 5,  0, 0,  0,
      120, 115, 45,  118, 49, 0,  0,  0,
  };
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { xs:[int]; } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{xs:[10,20,30]}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto bound = readBound(fixture, "xs-v1");
  ASSERT_TRUE(bound);
  auto raw = RequestView::fromBytes(bound->bytes());
  ASSERT_TRUE(raw);
  for (auto request : {*bound, *raw}) {
    auto result = edit(schema, input, request);
    ASSERT_TRUE(result);
    auto first = fbrequest::get(schema, *result, "xs[0]");
    auto second = fbrequest::get(schema, *result, "xs[1]");
    ASSERT_TRUE(first && second);
    EXPECT_EQ(std::get<int64_t>(first->value), 7);
    EXPECT_EQ(std::get<int64_t>(second->value), 30);
    auto end = exists(schema, *result, "xs[2]");
    ASSERT_TRUE(end);
    EXPECT_FALSE(*end);
  }
}

}  // namespace
