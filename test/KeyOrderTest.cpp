#include <random>

#include "TestSchema.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"
#include "src/IndexChanges.hpp"
#include "test_schema_generated.h"

namespace {
using namespace fbrequest;
using fbrequest::detail::IndexChanges;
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
  for (auto text :
       {"patch {delete object_vector[0]; put i32 4}",
        "insert object_vector[0] {}", "insert object_vector[1] {}",
        "insert object_vector[2] {}",
        "patch {insert object_vector[0] {}; delete object_vector[1]; patch "
        "object_vector[1] {put by_id[1].value 8}}",
        "patch {delete object_vector[0]; patch object_vector[0] {put "
        "by_id[0].id 5; put by_id[1].id 6}}"}) {
    SCOPED_TRACE(text);
    auto edited = edit(*schema_, source, text);
    ASSERT_TRUE(edited) << toString(edited.error());
    EXPECT_TRUE(verifyBuffer(*schema_, *edited));
  }
  for (auto text :
       {"insert object_vector[1] {by_id:[{id:4},{id:3}]}",
        "patch {delete object_vector[0]; put object_vector[0].by_id[0].id 9}",
        "patch {insert object_vector[1] {}; put object_vector[1].by_id "
        "[{id:4},{id:3}]}"}) {
    SCOPED_TRACE(text);
    auto refused = edit(*schema_, source, text);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ErrorCode::Refused);
  }
  const auto* kept =
      GetTestSchema(shifted->data())->object_vector()->Get(0)->by_id();
  EXPECT_EQ(kept->Get(0)->id(), 4);
  EXPECT_EQ(kept->Get(1)->id(), 3);
}

TEST(KeyOrderUnion, FollowsShiftsAtMultipleLevelsAndComparesOriginalTags) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Entry { id:int (key); }
    table Row { keys:[Entry]; }
    table Group { rows:[Row]; }
    table Other { x:int; }
    union Choice { Group, Other }
    table Root { groups:[Choice]; }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse("{}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto seed =
      parse(schema, "put groups[0].Group {rows:[{},{keys:[{id:4},{id:3}]}]}");
  ASSERT_TRUE(seed);
  flatbuffers::FlatBufferBuilder raw;
  auto result = tryApplyRequest(
      raw, schema, *flatbuffers::GetAnyRoot(input.data()), seed->view());
  ASSERT_EQ(result.outcome, ApplyOutcome::Applied);
  finishBuffer(raw, schema, result.root);
  const std::span<const uint8_t> source(raw.GetBufferPointer(), raw.GetSize());
  const std::string prefix =
      "patch {patch groups[0].Group {delete rows[0]}; insert groups[0].Other "
      "{x:2}; ";
  auto shifted = edit(
      schema, source,
      prefix + "patch groups[1].Group {insert rows[0] {}; insert rows[0] {}}}");
  ASSERT_TRUE(shifted) << toString(shifted.error());
  EXPECT_TRUE(verifyBuffer(schema, *shifted));
  EXPECT_EQ(
      std::get<int64_t>(
          get(schema, *shifted, "groups[1].Group.rows[2].keys[1].id")->value),
      3);
  EXPECT_TRUE(edit(schema, source, prefix + "delete groups[0]}"));
  auto refused = edit(schema, source,
                      prefix + "put groups[1].Group.rows[0].keys[1].id 1}");
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().code, ErrorCode::Refused);
}

void expectMatchesReplay(const IndexChanges& changes, uint32_t length) {
  const auto mapped = changes.currentOriginals(length);
  ASSERT_EQ(mapped.size(), length);
  for (uint32_t i = 0; i < length; ++i) {
    const auto expected = changes.original(i);
    ASSERT_EQ(mapped[i], expected ? *expected : IndexChanges::kInserted) << i;
  }
}

TEST(KeyOrderShifts, BulkMappingMatchesPerElementReplay) {
  std::mt19937 random(207);
  for (int trial = 0; trial < 500; ++trial) {
    IndexChanges changes;
    // Long trials cross many blocks and split and empty some of them.
    uint32_t length = trial % 5 == 0 ? 1200 + random() % 600 : random() % 40;
    const int count = trial % 5 == 0 ? 1500 : static_cast<int>(random() % 60);
    for (int i = 0; i < count; ++i) {
      const bool insert = length == 0 || random() % 2;
      const uint32_t index = random() % (length + (insert ? 1 : 0));
      changes.shifts.push_back({index, insert});
      length += insert ? 1 : -1;
    }
    SCOPED_TRACE(trial);
    expectMatchesReplay(changes, length);
  }
  IndexChanges inconsistent;
  inconsistent.shifts.push_back({5, false});
  EXPECT_TRUE(inconsistent.currentOriginals(0).empty());
}

TEST(KeyOrderShifts, BulkMappingSplitsAndEmptiesBlocks) {
  // 512 inserts at the front split the first block repeatedly. Deleting
  // them again from the front empties and removes those blocks, and further
  // deletes cross into the original blocks.
  IndexChanges front;
  for (int i = 0; i < 512; ++i) front.shifts.push_back({0, true});
  expectMatchesReplay(front, 1024);
  for (int i = 0; i < 600; ++i) front.shifts.push_back({0, false});
  expectMatchesReplay(front, 424);

  // Appends grow and split the last block, then deletes at the end empty
  // it and continue across the boundary into original elements.
  IndexChanges back;
  uint32_t length = 512;
  for (int i = 0; i < 700; ++i) back.shifts.push_back({length++, true});
  expectMatchesReplay(back, length);
  for (int i = 0; i < 800; ++i) back.shifts.push_back({--length, false});
  expectMatchesReplay(back, length);

  // Edits at an interior position stay at one block boundary as blocks
  // split around it.
  IndexChanges middle;
  for (int i = 0; i < 300; ++i) middle.shifts.push_back({256, i % 3 != 2});
  expectMatchesReplay(middle, 512 + 100);

  // Every original element removed, then rebuilt entirely from inserts.
  IndexChanges replaced;
  for (int i = 0; i < 64; ++i) replaced.shifts.push_back({0, false});
  for (uint32_t i = 0; i < 64; ++i) replaced.shifts.push_back({i, true});
  expectMatchesReplay(replaced, 64);
}

}  // namespace
