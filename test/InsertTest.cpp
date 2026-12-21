#include <algorithm>
#include <cmath>

#include "TestSchema.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"
#include "test_schema_generated.h"

namespace {
using namespace fbrequest;
using matcher_test::GetTestSchema;
class InsertTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(test::loadTestSchema(bfbs));
    schema = reflection::GetSchema(bfbs.data());
    flatbuffers::Parser parser;
    ASSERT_TRUE(parser.Deserialize(schema));
    ASSERT_TRUE(parser.Parse(R"({
      i32_vector:[10,30],string_vector:["x","z"],object_vector:[{i32:1},{i32:3}],
      number_vector_type:["Integer","Fraction"],number_vector:[{value:1},{numerator:3}],
      aligned_vector:[{x:1,y:2}],by_id:[{id:1},{id:3}]
    })"))
        << parser.error_;
    input.assign(
        parser.builder_.GetBufferPointer(),
        parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  }
  std::string bfbs;
  const reflection::Schema* schema = nullptr;
  ByteBuffer input;
};

TEST_F(InsertTest, PreservesExplicitTableScalarsThroughReplay) {
  const std::string json =
      "{tiny:0,tinyf:0,fz:-0.0,ordinary:7,high:0,maximum:0}";
  for (const auto& text :
       {"put defaults " + json, "put default_list [" + json + "]",
        "insert default_list[0] " + json,
        "put object {defaults:" + json + "}"}) {
    SCOPED_TRACE(text);
    auto request = parse(*schema, text);
    ASSERT_TRUE(request) << request.error().message;
    auto description = describe(*schema, request->view());
    ASSERT_TRUE(description) << description.error().message;
    auto result = edit(*schema, input, request->view());
    ASSERT_TRUE(result) << result.error().message;
    auto replay = edit(*schema, input, description->format());
    ASSERT_TRUE(replay);
    EXPECT_EQ(*replay, *result);
    const auto* root = GetTestSchema(result->data());
    const bool nested = text.starts_with("put object");
    const bool list = text.find("default_list") != std::string::npos;
    const std::string prefix = nested ? "object.defaults."
                               : list ? "default_list[0]."
                                      : "defaults.";
    if (nested) ASSERT_NE(root->object(), nullptr);
    if (list) ASSERT_NE(root->default_list(), nullptr);
    const auto* box = nested ? root->object()->defaults()
                      : list ? root->default_list()->Get(0)
                             : root->defaults();
    ASSERT_NE(box, nullptr);
    EXPECT_EQ(box->tiny(), 0);
    EXPECT_EQ(box->tinyf(), 0);
    EXPECT_EQ(box->fz(), 0);
    EXPECT_TRUE(std::signbit(box->fz()));
    EXPECT_EQ(box->ordinary(), 7);
    EXPECT_EQ(box->high(), 0u);
    EXPECT_EQ(box->maximum(), 0u);
    for (std::string_view name :
         {"tiny", "tinyf", "fz", "ordinary", "high", "maximum"}) {
      auto field = get(*schema, *result, prefix + std::string(name));
      ASSERT_TRUE(field);
      EXPECT_TRUE(field->stored) << name;
      if (name == "high" || name == "maximum")
        EXPECT_EQ(std::get<uint64_t>(field->value), 0u);
      else if (name == "ordinary")
        EXPECT_EQ(std::get<int64_t>(field->value), 7);
      else {
        auto value = std::get<double>(field->value);
        EXPECT_EQ(value, 0);
        EXPECT_EQ(std::signbit(value), name == "fz");
      }
    }
  }
}

TEST_F(InsertTest, ExplicitUnsignedDefaultsAgreeWithGeneratedReaders) {
  auto result = edit(
      *schema, input,
      "put defaults {high:9223372036854775808,maximum:18446744073709551615}");
  ASSERT_TRUE(result);
  const auto* box = GetTestSchema(result->data())->defaults();
  ASSERT_NE(box, nullptr);
  EXPECT_EQ(box->high(), uint64_t{1} << 63);
  EXPECT_EQ(box->maximum(), UINT64_MAX);
  auto high = get(*schema, *result, "defaults.high");
  auto maximum = get(*schema, *result, "defaults.maximum");
  ASSERT_TRUE(high && maximum);
  EXPECT_TRUE(high->stored);
  EXPECT_TRUE(maximum->stored);
  EXPECT_EQ(std::get<uint64_t>(high->value), box->high());
  EXPECT_EQ(std::get<uint64_t>(maximum->value), box->maximum());
}

TEST_F(InsertTest, OmittedScalarsUseDefaultsFromTheirRespectiveSchemas) {
  auto result = edit(*schema, input, "put defaults {}");
  ASSERT_TRUE(result);
  const auto* box = GetTestSchema(result->data())->defaults();
  ASSERT_NE(box, nullptr);
  EXPECT_EQ(box->high(), uint64_t{1} << 63);
  EXPECT_EQ(box->maximum(), UINT64_MAX);
  EXPECT_EQ(box->ordinary(), 7);
  for (auto name : {"high", "maximum", "ordinary", "tiny", "tinyf", "fz"}) {
    auto path = resolvePath(*schema, std::string("defaults.") + name);
    ASSERT_TRUE(path);
    auto field = get(*path, *result);
    ASSERT_TRUE(field);
    EXPECT_FALSE(field->stored) << name;
    if (path->field().type()->base_type() == reflection::ULong) {
      // Some flatc versions lose unsigned defaults above INT64_MAX in BFBS.
      EXPECT_EQ(std::get<uint64_t>(field->value),
                static_cast<uint64_t>(path->field().default_integer()));
    }
  }
}

TEST_F(InsertTest, MissingValuesPointToTheEndOrPatchDelimiter) {
  for (std::string_view text : {"insert i32_vector[0]", "put i32_vector[0]  ",
                                "patch {insert i32_vector[0]}",
                                "patch {put i32_vector[0] ; delete i32}"}) {
    SCOPED_TRACE(text);
    auto request = parse(*schema, text);
    ASSERT_FALSE(request);
    const auto& error = request.error();
    EXPECT_EQ(error.code, ErrorCode::InvalidValue);
    EXPECT_EQ(error.message, "missing value");
    EXPECT_EQ(error.path, "i32_vector[0]");
    const auto delimiter = text.find_first_of(";}");
    EXPECT_EQ(error.position, std::min(delimiter, text.size()));
    if (delimiter != text.npos)
      EXPECT_EQ(error.operations, std::vector<size_t>{0});
  }
  for (auto text : {"put unknown", "insert i32", "insert i32_vector[0]4"}) {
    auto request = parse(*schema, text);
    ASSERT_FALSE(request);
    EXPECT_EQ(request.error().code, ErrorCode::InvalidPath);
  }
}

TEST_F(InsertTest, RefusesOrphanedTagsBeforeBuildingUnionVectors) {
  for (int count : {-1, 0, 1, 2}) {
    SCOPED_TRACE(count);
    for (bool nested : {false, true}) {
      flatbuffers::FlatBufferBuilder b;
      flatbuffers::Offset<flatbuffers::Vector<matcher_test::Number>> tags;
      if (count >= 0)
        tags = b.CreateVector(std::vector<matcher_test::Number>(
            count, matcher_test::Number::Integer));
      matcher_test::TestSchemaBuilder node(b);
      if (count >= 0) node.add_number_vector_type(tags);
      auto root = node.Finish();
      if (nested) {
        matcher_test::TestSchemaBuilder parent(b);
        parent.add_object(root);
        root = parent.Finish();
      }
      b.Finish(root);
      const std::span<const uint8_t> source(b.GetBufferPointer(), b.GetSize());
      ASSERT_TRUE(verifyBuffer(*schema, source));
      for (std::string_view action : {"put", "insert", "grow"}) {
        if (action == "grow" && count <= 0) continue;
        const std::string target = action == "grow"
                                       ? "number_vector[3].Integer"
                                       : "number_vector[0].Integer";
        const auto leaf =
            (action == "insert" ? "insert " : "put ") + target + " {value:9}";
        auto request =
            parse(*schema, nested ? "patch object {" + leaf + "}" : leaf);
        ASSERT_TRUE(request);
        flatbuffers::FlatBufferBuilder dest;
        dest.CreateString("retained");
        const auto before = dest.GetSize();
        auto applied = tryApplyRequest(dest, *schema,
                                       *flatbuffers::GetAnyRoot(source.data()),
                                       request->view());
        auto checked = edit(*schema, source, request->view());
        if (count > 0) {
          EXPECT_EQ(applied.outcome, ApplyOutcome::Refused);
          EXPECT_EQ(dest.GetSize(), before);
          ASSERT_FALSE(checked);
          EXPECT_EQ(checked.error().code, ErrorCode::Refused);
          EXPECT_EQ(checked.error().path, target);
          if (nested)
            EXPECT_EQ(checked.error().operations, std::vector<size_t>{0});
        } else {
          ASSERT_TRUE(checked);
          ASSERT_EQ(applied.outcome, ApplyOutcome::Applied);
          finishBuffer(dest, *schema, applied.root);
          EXPECT_TRUE(
              verifyBuffer(*schema, {dest.GetBufferPointer(), dest.GetSize()}));
          flatbuffers::Verifier verifier(dest.GetBufferPointer(),
                                         dest.GetSize());
          EXPECT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier));
        }
      }
    }
  }
}

TEST_F(InsertTest, MatchesVectorModelAtEachBoundary) {
  for (size_t index = 0; index <= 3; ++index) {
    auto name = "i32_vector[" + std::to_string(index) + "]";
    auto text = "insert " + name + " 20";
    auto parts = split(text);
    ASSERT_TRUE(parts);
    ASSERT_EQ(parts->operation, Operation::Insert);
    auto path = resolvePath(*schema, name);
    ASSERT_TRUE(path);
    auto typed = fbrequest::insert(*path, 20);
    auto byName = fbrequest::insert(*schema, name, 20);
    auto parsed = parse(*schema, text);
    ASSERT_TRUE(typed && byName && parsed);
    for (auto view : {typed->view(), byName->view(), parsed->view()}) {
      EXPECT_EQ(view.operation(), Operation::Insert);
      auto description = describe(*schema, view);
      ASSERT_TRUE(description);
      EXPECT_EQ(description->format(), text);
      auto result = edit(*schema, input, view);
      if (index > 2) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code, ErrorCode::InvalidPath);
        EXPECT_EQ(result.error().path, name);
        continue;
      }
      ASSERT_TRUE(result) << toString(result.error());
      auto* xs = GetTestSchema(result->data())->i32_vector();
      std::vector<int> expected{10, 30};
      expected.insert(expected.begin() + index, 20);
      ASSERT_TRUE(xs);
      EXPECT_TRUE(
          std::equal(xs->begin(), xs->end(), expected.begin(), expected.end()));
    }
  }
}

TEST_F(InsertTest, PreservesGeneratedLookupsAlignmentAndPooling) {
  auto request = R"(patch {
    insert string_vector[1] "x"; insert aligned_vector[0] {x:4,y:5};
    insert by_id[1] {id:2,value:7}; insert object_vector[1] {i32:2};
    insert object_vector[1].i32_vector[0] 6;
    insert number_vector[1].Integer {value:2};
    insert number_vector[1].Integer.inner_vector[0] {a:1,arr:[2,3,4]}
  })";
  for (bool pooled : {false, true}) {
    auto result = edit(*schema, input, request, {.useStringPooling = pooled});
    ASSERT_TRUE(result) << toString(result.error());
    flatbuffers::Verifier verifier(result->data(), result->size());
    ASSERT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier));
    auto* root = GetTestSchema(result->data());
    ASSERT_NE(root->by_id()->LookupByKey(2), nullptr);
    EXPECT_EQ(root->by_id()->LookupByKey(2)->value(), 7);
    auto strings = root->string_vector();
    ASSERT_EQ(strings->size(), 3u);
    EXPECT_EQ(strings->Get(0) == strings->Get(1), pooled);
    EXPECT_EQ(strings->Get(2)->str(), "z");
    EXPECT_EQ(root->object_vector()->size(), 3u);
    EXPECT_EQ(root->object_vector()->Get(1)->i32_vector()->Get(0), 6);
    EXPECT_EQ(root->object_vector()->Get(2)->i32(), 3);
    auto aligned = root->aligned_vector();
    EXPECT_EQ(reinterpret_cast<uintptr_t>(aligned->Data()) % 16, 0u);
    EXPECT_EQ(aligned->Get(0)->x(), 4);
    EXPECT_EQ(aligned->Get(1)->x(), 1);
    ASSERT_EQ(root->number_vector_type()->size(), 3u);
    ASSERT_EQ(root->number_vector()->size(), 3u);
    EXPECT_EQ(root->number_vector_type()->Get(2),
              matcher_test::Number::Fraction);
    auto* second = static_cast<const matcher_test::Integer*>(
        root->number_vector()->Get(1));
    EXPECT_EQ(second->value(), 2);
    EXPECT_EQ(second->inner_vector()->size(), 1u);
    auto* last = static_cast<const matcher_test::Fraction*>(
        root->number_vector()->Get(2));
    EXPECT_EQ(last->numerator(), 3);
  }
  EXPECT_FALSE(edit(*schema, input, "insert by_id[0] {id:4}"));
  EXPECT_TRUE(edit(*schema, input,
                   "patch {insert by_id[0] {id:4}; put by_id[0].id 1}"));
}

TEST_F(InsertTest, InsertFirstKeepsShiftedIndicesInOrder) {
  const std::string first = "insert i32_vector[0] 7";
  auto shifted = edit(*schema, input, first);
  ASSERT_TRUE(shifted);
  for (auto next : {"put i32_vector[1] 11", "delete i32_vector[1]"}) {
    auto sequential = edit(*schema, *shifted, next);
    auto patch = edit(*schema, input, "patch {" + first + "; " + next + "}");
    ASSERT_TRUE(sequential && patch);
    const auto* expected = GetTestSchema(sequential->data())->i32_vector();
    const auto* actual = GetTestSchema(patch->data())->i32_vector();
    ASSERT_TRUE(expected && actual);
    EXPECT_TRUE(std::equal(expected->begin(), expected->end(), actual->begin(),
                           actual->end()));
  }
}

TEST_F(InsertTest, PreservesOrderAndChecksLimitsBeforeCommitting) {
  auto request = PatchBuilder(*schema)
                     .insert("i32_vector[1]", 20)
                     .put("i32_vector[2]", 31)
                     .remove("i32_vector[0]")
                     .finish();
  ASSERT_TRUE(request);
  EditOptions options;
  options.limits.maxVectorBytes = 12;
  options.limits.maxOperations = 4;
  auto result = edit(*schema, input, request->view(), options);
  ASSERT_TRUE(result);
  auto* xs = GetTestSchema(result->data())->i32_vector();
  ASSERT_EQ(xs->size(), 2u);
  EXPECT_EQ(xs->Get(0), 20);
  EXPECT_EQ(xs->Get(1), 31);
  --options.limits.maxOperations;
  EXPECT_EQ(edit(*schema, input, request->view(), options).error().code,
            ErrorCode::ResourceLimit);
  ++options.limits.maxOperations;
  --options.limits.maxVectorBytes;
  EXPECT_EQ(edit(*schema, input, request->view(), options).error().code,
            ErrorCode::ResourceLimit);
  auto failed = parse(*schema,
                      "patch {put i32 10; patch {insert i32_vector[1] 2; "
                      "insert i32_vector[4] 0}}");
  ASSERT_TRUE(failed);
  auto original = input;
  auto error = edit(*schema, input, failed->view());
  ASSERT_FALSE(error);
  EXPECT_EQ(error.error().code, ErrorCode::InvalidPath);
  EXPECT_EQ(error.error().operations, (std::vector<size_t>{1, 1}));
  EXPECT_EQ(error.error().path, "i32_vector[4]");
  flatbuffers::FlatBufferBuilder dest;
  EXPECT_EQ(
      tryApplyRequest(dest, *schema, *flatbuffers::GetAnyRoot(input.data()),
                      failed->view())
          .outcome,
      ApplyOutcome::Refused);
  EXPECT_EQ(dest.GetSize(), 0u);
  EXPECT_EQ(input, original);
}

TEST_F(InsertTest, RejectsInvalidTargetsAndPartialStructs) {
  for (auto text :
       {"insert i32 7", "insert i32_vector [1]", "insert i32_vector[-1] 0",
        "insert object_vector[0].i32 3", "insert number.Integer {value:1}",
        "insert scalars.i32_array[0] 7", "insert aligned_vector[0] {x:3}",
        "insert number_vector[0].Integer.inner_vector[0] {a:1,arr:[2]}",
        "insert number_vector_type[0] 1", "insert number_vector[0] {}",
        "insert i8_vector[0] 128"}) {
    EXPECT_FALSE(parse(*schema, text)) << text;
  }
  for (auto text :
       {"insert object.i32_vector[0] 3",
        "insert object_vector[2].i32_vector[0] 3",
        "insert number_vector[1].Integer.inner_vector[0] {a:1,arr:[1,2,3]}"}) {
    auto result = edit(*schema, input, text);
    ASSERT_FALSE(result) << text;
    EXPECT_EQ(result.error().code, ErrorCode::NotStored) << text;
  }
}
TEST_F(InsertTest, AppendsTypedWritesWithinScopeAndPreservesUnionMembers) {
  flatbuffers::FlatBufferBuilder b;
  b.Finish(matcher_test::CreateInteger(b, 42));
  auto value = Value::table({b.GetBufferPointer(), b.GetSize()});
  auto member = fbrequest::insert(*schema, "number_vector[0].Integer", value);
  ASSERT_TRUE(member);
  auto child = fbrequest::insert(*schema, "object_vector[1].i32_vector[0]", 3);
  ASSERT_TRUE(child);
  PatchBuilder scoped(*schema, "object_vector[1]");
  auto indexed = resolvePath(*schema, "object_vector[1].i32_vector[0]");
  ASSERT_TRUE(indexed);
  scoped.append(child->view()).insert(*indexed, 2);
  auto sibling =
      PatchBuilder(*schema, "object_vector[0]").insert(*indexed, 4).finish();
  ASSERT_FALSE(sibling);
  EXPECT_EQ(sibling.error().code, ErrorCode::InvalidPath);
  auto request =
      PatchBuilder(*schema).append(member->view()).append(scoped).finish();
  ASSERT_TRUE(request);
  auto result = edit(*schema, input, request->view());
  ASSERT_TRUE(result) << toString(result.error());
  auto text = describe(*schema, request->view());
  ASSERT_TRUE(text);
  auto replay = edit(*schema, input, text->format());
  ASSERT_TRUE(replay);
  EXPECT_EQ(*result, *replay);
  auto* root = GetTestSchema(result->data());
  auto* nested = root->object_vector()->Get(1)->i32_vector();
  ASSERT_EQ(nested->size(), 2u);
  EXPECT_EQ(nested->Get(0), 2);
  EXPECT_EQ(nested->Get(1), 3);
  EXPECT_EQ(
      static_cast<const matcher_test::Integer*>(root->number_vector()->Get(0))
          ->value(),
      42);
  EXPECT_EQ(
      static_cast<const matcher_test::Integer*>(root->number_vector()->Get(1))
          ->value(),
      1);
}

TEST_F(InsertTest, RejectsMalformedWireAndChargesTablePayloads) {
  auto request = fbrequest::insert(*schema, "i32_vector[1]", 2);
  ASSERT_TRUE(request);
  auto bytes = std::move(*request).release();
  const auto* insert = wire::GetRequest(bytes.data())->operation_as_Insert();
  auto* offsets = const_cast<flatbuffers::Vector<uint32_t>*>(insert->offsets());
  offsets->Mutate(0, 0xffff);
  auto view = RequestView::fromBytes(bytes);
  ASSERT_TRUE(view);
  auto result = edit(*schema, input, *view);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, ErrorCode::InvalidPath);
  EXPECT_FALSE(describe(*schema, *view));
  auto* table = reinterpret_cast<const flatbuffers::Table*>(insert);
  auto* vtable = const_cast<uint8_t*>(table->GetVTable());
  flatbuffers::WriteScalar<flatbuffers::voffset_t>(
      vtable + wire::Insert::VT_PAYLOAD, 0);
  EXPECT_FALSE(RequestView::fromBytes(bytes));

  EditOptions options;
  options.limits.maxVectorBytes = 16;
  const auto text = "insert object_vector[0] {i32_vector:[1,2,3,4]}";
  EXPECT_TRUE(edit(*schema, input, text, options));
  --options.limits.maxVectorBytes;
  auto limited = edit(*schema, input, text, options);
  ASSERT_FALSE(limited);
  EXPECT_EQ(limited.error().code, ErrorCode::ResourceLimit);
}
}  // namespace
