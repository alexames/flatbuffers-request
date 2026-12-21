#include <cstdint>
#include <optional>
#include <random>
#include <string>

#include "TestSchema.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"
#include "test_schema_generated.h"

namespace {
TEST(RequestProperties, ReplayedBatchesMatchTypedAndSequentialEdits) {
  std::string bfbs;
  ASSERT_TRUE(fbrequest::test::loadTestSchema(bfbs));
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

using namespace fbrequest;
using Result = std::expected<ByteBuffer, Error>;

struct Step {
  std::string path;
  std::string literal = {};
  // Composite values are currently available only via text.
  std::optional<Value> value = {};

  std::string text() const {
    return literal.empty() ? "delete " + path : "put " + path + " " + literal;
  }
  bool typed() const { return literal.empty() || value.has_value(); }
};

struct Scenario {
  std::vector<Step> steps;
  std::optional<ErrorCode> failure = {};
  uint64_t vectorBytes = Limits{}.maxVectorBytes;
  bool repeatedStrings = false;
};

void expectSame(const Result& expected, const Result& actual) {
  ASSERT_EQ(expected.has_value(), actual.has_value());
  if (expected) {
    EXPECT_EQ(*expected, *actual);
  } else {
    EXPECT_EQ(expected.error().code, actual.error().code);
  }
}

void checkRequest(const reflection::Schema& schema, const ByteBuffer& input,
                  const EditOptions& options, const Result& expected,
                  const std::expected<Request, Error>& request,
                  flatbuffers::FlatBufferBuilder& scratch) {
  if (!request) {
    ASSERT_FALSE(expected);
    EXPECT_EQ(request.error().code, expected.error().code);
    return;
  }
  auto raw = RequestView::fromBytes(request->bytes());
  ASSERT_TRUE(raw);
  auto envelope = bindSchema(request->view(), "corpus");
  ASSERT_TRUE(envelope);
  auto replay = readBound(*envelope, "corpus");
  ASSERT_TRUE(replay);
  for (auto view : {request->view(), *raw, *replay}) {
    expectSame(expected, edit(schema, input, view, options));
    auto into = editInto(scratch, schema, input, view, options);
    ASSERT_EQ(expected.has_value(), into.has_value());
    if (into) {
      EXPECT_TRUE(std::ranges::equal(
          *expected, std::span{scratch.GetBufferPointer(), scratch.GetSize()}));
    } else {
      EXPECT_EQ(into.error().code, expected.error().code);
    }
  }
}

TEST(RequestProperties, EntryPointsAgreeAcrossReflectedShapes) {
  flatbuffers::IDLOptions opts;
  opts.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser(opts);
  ASSERT_TRUE(parser.Parse(R"(
    struct Point { x:int; cells:[int:2]; }
    table Item { id:int (key); name:string; }
    table Required { name:string (required); n:int; }
    union Choice { Item }
    table Root {
      child:Item; items:[Item]; nums:[int]; names:[string]; points:[Point];
      point:Point; choice:Choice; required_name:string (required);
      constrained:[Required];
    }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse(R"({required_name:"keep",child:{id:1},
      items:[{id:1},{id:2}], nums:[1,2], choice_type:"Item", choice:{id:2}})"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const std::vector<Scenario> cases{
      {{{"child.name", R"("one")", "one"}}},
      {{{"nums[4]", "42", 42}}},
      {{{"nums[1]", "7", 7}}, {}, 8},
      {{{"nums[2]", "7", 7}}, ErrorCode::ResourceLimit, 8},
      {{{"nums", "[1,2,3]"}}},
      {{{"names", R"([ "repeat", "repeat", "repeat" ])"}},
       {},
       Limits{}.maxVectorBytes,
       true},
      {{{"items", "[ {id:3}, {id:5}  ]"}}},
      {{{"items[1].id", "4", 4}}},
      {{{"point.x", "9", 9}}},
      {{{"point.cells[1]", "3", 3}}},
      {{{"points[2].x", "8", 8}}},
      {{{"choice.Item.name", R"("member")", "member"}}},
      {{{"items[0]"}, {"items[0].name", R"("later")", "later"}}},
      {{{"child.id", "2", 2}, {"nums[1]", "5", 5}}, {}, 8},
      {{{"names[0]", R"("same")", "same"}, {"names[1]", R"("same")", "same"}}},
      {{{"nums[0]"}}},
      {{{"names"}}, ErrorCode::NotStored},
      {{{"child.id", "4", 4}, {"names"}}, ErrorCode::NotStored},
      {{{"required_name"}}, ErrorCode::RequiredField},
      {{{"constrained[2].n", "1", 1}}, ErrorCode::Refused},
  };
  flatbuffers::FlatBufferBuilder scratch;
  for (const auto& scenario : cases) {
    std::string body;
    PatchBuilder builder(schema);
    bool typed = true;
    for (const auto& step : scenario.steps) {
      if (!body.empty()) body += "; ";
      body += step.text();
      typed &= step.typed();
      if (step.value)
        builder.put(step.path, *step.value);
      else if (step.literal.empty())
        builder.remove(step.path);
    }
    SCOPED_TRACE(body);
    const auto patch = "patch {" + body + "}";
    std::string plain;
    size_t bytes = 0;
    size_t patchBytes = 0;
    for (bool pooling : {false, true}) {
      SCOPED_TRACE(pooling);
      EditOptions options;
      options.useStringPooling = pooling;
      options.limits.maxVectorBytes = scenario.vectorBytes;
      Result expected = input;
      for (const auto& step : scenario.steps) {
        expected = edit(schema, *expected, step.text(), options);
        if (!expected) break;
      }
      ASSERT_EQ(expected.has_value(), !scenario.failure);
      const auto patched = edit(schema, input, patch, options);
      ASSERT_EQ(expected.has_value(), patched.has_value());
      if (!expected) {
        EXPECT_EQ(expected.error().code, *scenario.failure);
        expectSame(expected, patched);
      } else {
        ASSERT_TRUE(verifyBuffer(&schema, *expected));
        ASSERT_TRUE(verifyBuffer(&schema, *patched));
        // The patch executor copies its last intermediate. This can change
        // field layout. Compare the bytes in a common traversal order here
        // and require exact output bytes within each execution route below.
        if (*expected != *patched) {
          auto ordered = copyBuffer(schema, *expected, pooling);
          ASSERT_TRUE(ordered);
          EXPECT_EQ(ordered, copyBuffer(schema, *patched, pooling));
        }
        std::string json, patchJson;
        ASSERT_EQ(flatbuffers::GenText(parser, expected->data(), &json),
                  nullptr);
        ASSERT_EQ(flatbuffers::GenText(parser, patched->data(), &patchJson),
                  nullptr);
        EXPECT_EQ(json, patchJson);
        if (pooling) {
          EXPECT_EQ(json, plain);
          EXPECT_LE(expected->size(), bytes);
          EXPECT_LE(patched->size(), patchBytes);
          if (scenario.repeatedStrings) {
            EXPECT_LT(expected->size(), bytes);
            EXPECT_LT(patched->size(), patchBytes);
          }
        } else {
          plain = json;
          bytes = expected->size();
          patchBytes = patched->size();
        }
      }
      const auto check = [&](const Result& baseline, const auto& request) {
        checkRequest(schema, input, options, baseline, request, scratch);
      };
      const auto spaced = "patch \t {\n " + body + " \r\n}";
      expectSame(patched, edit(schema, input, spaced, options));
      check(patched, parse(schema, patch, options.limits));
      check(patched, parse(schema, spaced, options.limits));
      if (typed) check(patched, builder.finish());
      if (scenario.steps.size() == 1) {
        const auto& step = scenario.steps.front();
        check(expected, parse(schema, step.text(), options.limits));
        if (typed)
          check(expected, step.value ? put(schema, step.path, *step.value)
                                     : fbrequest::remove(schema, step.path));
      }
    }
  }
}
}  // namespace
