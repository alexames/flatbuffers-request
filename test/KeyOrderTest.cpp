#include "TestSchema.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"
#include "test_schema_generated.h"

namespace {
using namespace fbrequest;
using matcher_test::GetTestSchema;

class KeyOrderTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(fbrequest::test::loadTestSchema(bfbs_));
    schema_ = reflection::GetSchema(bfbs_.data());
    flatbuffers::Parser parser;
    ASSERT_TRUE(parser.Deserialize(schema_));
    ASSERT_TRUE(parser.Parse(R"({
    by_id:[{id:1},{id:2}], by_name:[{name:"a"},{name:"c"}],
    by_code:[{code:1},{code:2}]
  })"));
    input.assign(
        parser.builder_.GetBufferPointer(),
        parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  }
  std::string bfbs_;
  const reflection::Schema* schema_ = nullptr;
  ByteBuffer input;
};

TEST_F(KeyOrderTest, CheckedEditsPreserveGeneratedKeyLookup) {
  // A later operation still addresses the original index, even while the
  // vector is temporarily out of order.
  auto result = edit(*schema_, input, R"(patch {
    put by_id[0].id 3; put by_id[0].value 7; put by_id[1].id 4;
    put by_id[2] {id:5}; put by_name[0].name "b";
    put by_name[0].value 8; put by_code[1].code 18446744073709551615
  })");
  ASSERT_TRUE(result);
  auto* root = GetTestSchema(result->data());
  ASSERT_NE(root->by_id()->LookupByKey(3), nullptr);
  EXPECT_EQ(root->by_id()->LookupByKey(3)->value(), 7);
  EXPECT_NE(root->by_id()->LookupByKey(5), nullptr);
  ASSERT_NE(root->by_name()->LookupByKey("b"), nullptr);
  EXPECT_EQ(root->by_name()->LookupByKey("b")->value(), 8);
  EXPECT_NE(root->by_code()->LookupByKey(UINT64_MAX), nullptr);

  result = edit(
      *schema_, input,
      R"(patch {put by_id [{id:-1},{id:2}]; delete by_id[1]; put by_name [{name:"d"}]})");
  ASSERT_TRUE(result);
  root = GetTestSchema(result->data());
  EXPECT_NE(root->by_id()->LookupByKey(-1), nullptr);
  EXPECT_EQ(root->by_id()->LookupByKey(2), nullptr);
  EXPECT_NE(root->by_name()->LookupByKey("d"), nullptr);
}

TEST_F(KeyOrderTest, CheckedEditsRefuseInvalidFinalKeyOrder) {
  const auto before = input;
  for (auto text :
       {"put by_id[0].id 3", "put by_id[0] {id:3}", "put by_id[4] {id:9}",
        "delete by_id[1].id", "put by_id [{id:3},{id:1}]",
        R"(put by_name[0].name "z")", R"(put by_name [{name:"c"},{name:"b"}])",
        "put by_code[1].code 0", "patch {put i32 6; put by_id[1].id -1}"}) {
    SCOPED_TRACE(text);
    auto request = parse(*schema_, text);
    ASSERT_TRUE(request);
    auto result = edit(*schema_, input, request->view());
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::Refused);
    EXPECT_EQ(input, before);
  }
}
TEST_F(KeyOrderTest, CanRepairUnsortedInputWithoutImplicitSorting) {
  auto request = parse(*schema_, "put by_id[0].id 4");
  ASSERT_TRUE(request);
  flatbuffers::FlatBufferBuilder raw;
  const auto result =
      tryApplyRequest(raw, schema_, flatbuffers::GetAnyRoot(input.data()),
                      &request->view().serialized());
  ASSERT_EQ(result.outcome, ApplyOutcome::Applied);
  finishBuffer(raw, *schema_, result.root);
  input.assign(raw.GetBufferPointer(), raw.GetBufferPointer() + raw.GetSize());
  ASSERT_TRUE(verifyBuffer(*schema_, input));
  auto unchanged = edit(*schema_, input, "put i32 1");
  ASSERT_TRUE(unchanged);
  EXPECT_EQ(GetTestSchema(unchanged->data())->by_id()->Get(0)->id(), 4);
  EXPECT_EQ(GetTestSchema(unchanged->data())->by_id()->Get(1)->id(), 2);
  EXPECT_TRUE(edit(*schema_, input, "put by_id[0].value 6"));
  EXPECT_FALSE(edit(*schema_, input, "put by_id[0].id 5"));
  auto repaired = edit(*schema_, input, "put by_id[1].id 5");
  ASSERT_TRUE(repaired);
  EXPECT_NE(GetTestSchema(repaired->data())->by_id()->LookupByKey(4), nullptr);
}
TEST_F(KeyOrderTest, AcceptsNondecreasingKeysAndPreservesDuplicates) {
  auto duplicates = edit(*schema_, input, R"(patch {
    put by_id [{id:4},{id:4}]; put by_name[1].name "a"; put by_code[1].code 1
  })");
  ASSERT_TRUE(duplicates);
  auto updated = edit(*schema_, *duplicates, "put i32 1");
  ASSERT_TRUE(updated);
  const auto* root = GetTestSchema(updated->data());
  ASSERT_EQ(root->by_id()->size(), 2U);
  EXPECT_NE(root->by_id()->LookupByKey(4), nullptr);
  EXPECT_NE(root->by_name()->LookupByKey("a"), nullptr);
  EXPECT_NE(root->by_code()->LookupByKey(uint64_t{1}), nullptr);
}
TEST_F(KeyOrderTest, TablePayloadsKeepSuppliedIndicesUntilCompletion) {
  for (auto request : {"put object {by_id:[{id:3},{id:1}]}",
                       "put object_vector [{by_id:[{id:3},{id:1}]}]"}) {
    auto result = edit(*schema_, input, request);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::Refused);
  }
  auto patch = parse(*schema_, R"(patch {
    put object {by_id:[{id:3},{id:1}]};
    put object.by_id[0].value 42;
    put object.by_id[1].id 5;
    put object_vector [{by_id:[{id:2,value:1},{id:2,value:2}]},
                       {by_id:[{id:8},{id:4}]}];
    put object_vector[1].by_id[0].value 7;
    put object_vector[1].by_id[1].id 9
  })");
  ASSERT_TRUE(patch);
  auto description = describe(*schema_, patch->view());
  ASSERT_TRUE(description) << description.error().message;
  auto result = edit(*schema_, input, description->format());
  ASSERT_TRUE(result) << result.error().message;
  const auto* root = GetTestSchema(result->data());
  ASSERT_NE(root->object()->by_id()->LookupByKey(3), nullptr);
  EXPECT_EQ(root->object()->by_id()->LookupByKey(3)->value(), 42);
  const auto* objects = root->object_vector();
  EXPECT_EQ(objects->Get(0)->by_id()->Get(0)->value(), 1);
  EXPECT_EQ(objects->Get(0)->by_id()->Get(1)->value(), 2);
  ASSERT_NE(objects->Get(1)->by_id()->LookupByKey(8), nullptr);
  EXPECT_EQ(objects->Get(1)->by_id()->LookupByKey(8)->value(), 7);
}

TEST_F(KeyOrderTest, ComparesNestedKeysAtTheirOriginalLocation) {
  const auto request = parse(*schema_, R"(patch {
    put object.by_id [{id:3},{id:2}];
    put object_vector[0].by_id [{id:5},{id:1}]
  })");
  ASSERT_TRUE(request);
  flatbuffers::FlatBufferBuilder raw;
  auto result =
      tryApplyRequest(raw, schema_, flatbuffers::GetAnyRoot(input.data()),
                      &request->serialized());
  ASSERT_EQ(result.outcome, ApplyOutcome::Applied);
  finishBuffer(raw, *schema_, result.root);
  const std::span<const uint8_t> source(raw.GetBufferPointer(), raw.GetSize());
  EXPECT_TRUE(edit(*schema_, source, "put object_vector[0].by_id[0].value 6"));
  EXPECT_FALSE(edit(*schema_, source, "put object_vector[0].by_id[0].id 7"));
  EXPECT_FALSE(edit(*schema_, source, "put object.by_id[0].id 5"));
}
TEST_F(KeyOrderTest, RemovingElementsPreservesLegacyOrdering) {
  const auto request = parse(*schema_, R"(patch {
    put by_id [{id:5},{id:3},{id:1}];
    put object_vector[1].by_id [{id:4},{id:3}]
  })");
  ASSERT_TRUE(request);
  flatbuffers::FlatBufferBuilder raw;
  auto result =
      tryApplyRequest(raw, schema_, flatbuffers::GetAnyRoot(input.data()),
                      &request->serialized());
  ASSERT_EQ(result.outcome, ApplyOutcome::Applied);
  finishBuffer(raw, *schema_, result.root);
  const std::span<const uint8_t> source(raw.GetBufferPointer(), raw.GetSize());
  EXPECT_TRUE(edit(*schema_, source, "delete by_id[2]"));
  EXPECT_TRUE(edit(*schema_, source, "patch {delete by_id[1]; put i32 4}"));
  EXPECT_FALSE(
      edit(*schema_, source, "patch {delete by_id[1]; put by_id[1].id 2}"));
  auto shifted = edit(*schema_, source, "delete object_vector[0]");
  ASSERT_TRUE(shifted);
  EXPECT_TRUE(edit(*schema_, source, "patch {delete object_vector[0]}"));
  const auto* kept =
      GetTestSchema(shifted->data())->object_vector()->Get(0)->by_id();
  EXPECT_EQ(kept->Get(0)->id(), 4);
  EXPECT_EQ(kept->Get(1)->id(), 3);
}
}  // namespace
