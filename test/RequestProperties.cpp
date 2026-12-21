#include <cstdint>
#include <random>
#include <string>

#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/util.h"
#include "gtest/gtest.h"
#include "test_schema_generated.h"

namespace {
TEST(RequestProperties, ReplayedBatchesMatchTypedAndSequentialEdits) {
  std::string bfbs;
  ASSERT_TRUE(flatbuffers::LoadFile("test_schema.bfbs", true, &bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder fbb;
  matcher_test::FinishTestSchemaBuffer(fbb,
                                       matcher_test::CreateTestSchema(fbb));
  fbrequest::ByteBuffer input(fbb.GetBufferPointer(),
                              fbb.GetBufferPointer() + fbb.GetSize());
  std::mt19937 rng(0xFEEDU);
  for (int i = 0; i < 100; ++i) {
    SCOPED_TRACE(i);
    const auto a = static_cast<int32_t>(rng());
    const auto b = static_cast<uint32_t>(rng());
    const auto first = "put i32 " + std::to_string(a);
    const auto second = "put ui32 " + std::to_string(b);
    const auto text = "patch { " + first + "; " + second + " }";
    auto typed =
        fbrequest::PatchBuilder(schema).put("i32", a).put("ui32", b).finish();
    ASSERT_TRUE(typed);
    auto replay = fbrequest::RequestView::fromBytes(typed->bytes());
    ASSERT_TRUE(replay);
    auto viaWire = fbrequest::edit(schema, input, *replay);
    auto viaText = fbrequest::edit(schema, input, text);
    auto intermediate = fbrequest::edit(schema, input, first);
    ASSERT_TRUE(intermediate);
    auto sequential = fbrequest::edit(schema, *intermediate, second);
    ASSERT_TRUE(viaWire);
    ASSERT_TRUE(viaText);
    ASSERT_TRUE(sequential);
    EXPECT_EQ(*viaText, *viaWire);
    flatbuffers::Verifier verifier(viaWire->data(), viaWire->size());
    ASSERT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier));
    auto* actual = matcher_test::GetTestSchema(viaWire->data());
    auto* expected = matcher_test::GetTestSchema(sequential->data());
    EXPECT_EQ(actual->i32(), a);
    EXPECT_EQ(actual->ui32(), b);
    EXPECT_EQ(actual->i32(), expected->i32());
    EXPECT_EQ(actual->ui32(), expected->ui32());
    const auto before = input;
    auto rollback =
        fbrequest::PatchBuilder(schema).put("i32", a).remove("string").finish();
    ASSERT_TRUE(rollback);
    auto failed = fbrequest::edit(schema, input, rollback->view());
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().code, fbrequest::ErrorCode::NotStored);
    EXPECT_EQ(input, before);
    input = std::move(*viaWire);
  }
}
}  // namespace
