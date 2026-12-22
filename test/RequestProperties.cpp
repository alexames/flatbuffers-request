#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <future>
#include <limits>
#include <optional>
#include <random>
#include <string>

#include "TestSchema.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"
#include "src/PayloadLexer.hpp"
#include "src/RequestApply.hpp"
#include "test_schema_generated.h"

namespace {
TEST(PayloadLexer, PreservesNumericSpellingAndStopsAtDelimiters) {
  for (std::string_view spelling :
       {"-0.0", "+1e-3", "0xff", "-inf", "nan", "18446744073709551615"}) {
    const auto input = std::string(spelling) + ", next";
    std::string_view rest = input;
    auto number = fbrequest::detail::takeNumeral(rest);
    ASSERT_TRUE(number);
    EXPECT_EQ(number->spelling, spelling);
    EXPECT_EQ(number->hex, spelling == "0xff");
    EXPECT_EQ(number->fractional, spelling == "-0.0" || spelling == "+1e-3");
    EXPECT_EQ(rest, ", next");
  }
  for (std::string_view bad : {"0x", "1e+", "5..", "5abc", "-", "+.", "infX"}) {
    auto remaining = bad;
    EXPECT_FALSE(fbrequest::detail::takeNumeral(remaining));
    EXPECT_EQ(remaining, bad);
  }
}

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
  // Omit the typed value when this scenario exercises the text path only.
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
  const auto description = describe(schema, request->view());
  ASSERT_TRUE(description) << description.error().message;
  const auto text = description->format();
  SCOPED_TRACE(text);
  auto reparsed = parse(schema, text);
  ASSERT_TRUE(reparsed);
  expectSame(expected, edit(schema, input, reparsed->view(), options));
  EXPECT_EQ(describe(schema, reparsed->view()).value().format(), text);
  auto raw = RequestView::fromBytes(request->bytes());
  ASSERT_TRUE(raw);
  auto envelope = bindSchema(request->view(), "corpus");
  ASSERT_TRUE(envelope);
  auto replay = readBound(*envelope, "corpus");
  ASSERT_TRUE(replay);
  for (auto view : {request->view(), *raw, *replay}) {
    auto inPlace = input;
    auto changed = editInPlace(schema, inPlace, view, options.limits);
    if (changed && *changed) {
      auto result = edit(schema, input, view);
      ASSERT_TRUE(result);
      auto normalized = copyBuffer(schema, inPlace);
      auto rebuilt = copyBuffer(schema, *result);
      ASSERT_TRUE(normalized && rebuilt);
      EXPECT_EQ(*normalized, *rebuilt);
    } else
      EXPECT_EQ(inPlace, input);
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

TEST(RequestProperties, TypedStructDepthMatchesWireVerification) {
  for (int depth : {64, 65, 70}) {
    SCOPED_TRACE(depth);
    std::string definition = "struct L0 { x:int; }";
    auto value = Value::structure({{"x", 1}});
    std::string text = "{x:1}";
    for (int i = 1; i < depth; ++i) {
      definition += "struct L" + std::to_string(i) + " { a:L"
                    + std::to_string(i - 1) + "; }";
      value = Value::structure({{"a", value}});
      text = "{a:" + text + "}";
    }
    auto name = "L" + std::to_string(depth - 1);
    definition +=
        "table R { s:" + name + "; items:[" + name + "]; } root_type R;";
    flatbuffers::Parser parser;
    ASSERT_TRUE(parser.Parse(definition.c_str()));
    ASSERT_TRUE(parser.Parse("{}"));
    ByteBuffer input(
        parser.builder_.GetBufferPointer(),
        parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
    parser.Serialize();
    const auto& schema =
        *reflection::GetSchema(parser.builder_.GetBufferPointer());
    for (bool inserting : {false, true}) {
      auto typed = inserting ? insert(schema, "items[0]", value)
                             : put(schema, "s", value);
      auto parsed =
          parse(schema, (inserting ? "insert items[0] " : "put s ") + text);
      ASSERT_EQ(typed.has_value(), depth == 64);
      ASSERT_EQ(typed.has_value(), parsed.has_value());
      if (typed) {
        EXPECT_TRUE(edit(schema, input, typed->view()));
        EXPECT_TRUE(describe(schema, typed->view()));
      } else
        EXPECT_EQ(typed.error().code, ErrorCode::InvalidValue);
    }
  }
}

TEST(RequestProperties, OwnedStructsMergeAndReplaceWithoutNativeLayout) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "struct Pair { data:[byte:2]; } struct P { n:short; pair:Pair; } table R "
      "{ ps:[P]; p:P; xs:[int]; } root_type R;"));
  ASSERT_TRUE(parser.Parse("{}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto make = [] {
    std::string key = "n";
    int values[]{2, 3};
    auto item = Value::structure(
        {{key, 1}, {"pair", Value::structure({{"data", std::span{values}}})}});
    key.clear();
    values[0] = 99;
    return item;
  };
  const auto item = make();
  const std::array prefix{7};
  auto merge = Value::structure(
      {{"pair", Value::structure({{"data", std::span{prefix}}})}});
  auto typed = PatchBuilder(schema)
                   .put("p", item)
                   .put("ps", Value::structures({item}))
                   .put("ps[0]", merge)
                   .insert("ps[0]", item)
                   .finish();
  ASSERT_TRUE(typed);
  auto expected = edit(
      schema, input,
      "patch {put p {n:1,pair:{data:[2,3]}}; put ps [{n:1,pair:{data:[2,3]}}]; "
      "put ps[0] {pair:{data:[7]}}; insert ps[0] {n:1,pair:{data:[2,3]}}}");
  ASSERT_TRUE(expected);
  flatbuffers::FlatBufferBuilder scratch;
  checkRequest(schema, input, {}, expected, typed, scratch);
  checkRequest(schema, input, {}, expected,
               PatchBuilder(schema).append(typed->view()).finish(), scratch);
  auto empty = put(schema, "ps", Value::structures({}));
  ASSERT_TRUE(empty);
  expectSame(edit(schema, *expected, empty->view()),
             edit(schema, *expected, "put ps []"));
  EXPECT_TRUE(put(schema, "ps[0]", Value::structure({})));
  EXPECT_FALSE(put(schema, "p", Value::structure({})));
  EXPECT_FALSE(put(schema, "xs", Value::structures({})));
  EXPECT_FALSE(put(schema, "ps", Value::structures({1})));
  EXPECT_FALSE(put(schema, "ps", Value::structures({merge})));
  for (auto bad : {Value::table({}), Value::tables({})}) {
    auto member = put(schema, "p", Value::structure({{"n", 1}, {"pair", bad}}));
    ASSERT_FALSE(member);
    EXPECT_EQ(member.error().code, ErrorCode::InvalidValue);
    auto element = put(schema, "ps", Value::structures({bad, item}));
    ASSERT_FALSE(element);
    EXPECT_EQ(element.error().code, ErrorCode::InvalidValue);
  }
  EXPECT_FALSE(insert(schema, "ps[0]", merge));
  EXPECT_FALSE(
      insert(schema, "ps[0]",
             Value::structure(
                 {{"n", 1},
                  {"pair", Value::structure({{"data", std::span{prefix}}})}})));
  for (auto bad :
       {Value::structure({{"n", 1}, {"n", 2}}),
        Value::structure({{"n", 40000}}), Value::structure({{"other", 1}}),
        Value::structure({{std::string("n\0x", 3), 1}}),
        Value::structure(
            {{"pair", Value::structure({{"data", std::span{prefix}},
                                        {"data", std::span{prefix}}})}})}) {
    auto refused = put(schema, "p", bad);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ErrorCode::InvalidValue);
  }
}

TEST(RequestProperties, InPlaceRejectsOutOfRangeWireScalarsWithoutTruncating) {
  flatbuffers::Parser producer;
  ASSERT_TRUE(producer.Parse("table R { x:int; xs:[int]; } root_type R;"));
  producer.Serialize();
  const auto& wide =
      *reflection::GetSchema(producer.builder_.GetBufferPointer());
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table R { x:byte; xs:[byte]; } root_type R;"));
  ASSERT_TRUE(parser.Parse("{x:1,xs:[2]}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (auto text : {"put x 256", "put xs[0] 256"}) {
    SCOPED_TRACE(text);
    auto request = parse(wide, text);
    ASSERT_TRUE(request);
    auto result = edit(schema, input, request->view());
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::Refused);
    auto document = input;
    auto applied = editInPlace(schema, document, request->view());
    ASSERT_TRUE(applied);
    EXPECT_FALSE(*applied);
    EXPECT_EQ(document, input);
  }
}

TEST(RequestProperties, DestinationRulesMatchForTypedParsedAndAppendedWrites) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("struct P { n:short; x:[byte:2]; } table R { ps:[P]; "
                   "rows:[R]; values:[ubyte]; x:float; t:R; } root_type R;"));
  ASSERT_TRUE(parser.Parse("{ps:[{n:1,x:[2,3]}]}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const std::vector<ByteBuffer> rows{input, input};
  const std::vector<int> values{0, 255};
  const std::vector<int> prefix{-1};
  auto typed = PatchBuilder(schema)
                   .put("rows", Value::tables(rows))
                   .put("values", std::span{values})
                   .put("ps[0].x", std::span{prefix})
                   .put("x", 0.1)
                   .finish();
  auto parsed =
      parse(schema,
            "patch {put rows [{ps:[{n:1,x:[2,3]}]},{ps:[{n:1,x:[2,3]}]}]; put "
            "values [0,255]; put ps[0].x [-1]; put x 0.1}");
  ASSERT_TRUE(parsed && typed);
  auto expected = edit(schema, input, parsed->view());
  ASSERT_TRUE(expected);
  flatbuffers::FlatBufferBuilder scratch;
  checkRequest(schema, input, {}, expected, typed, scratch);
  checkRequest(schema, input, {}, expected, parsed, scratch);
  checkRequest(schema, input, {}, expected,
               PatchBuilder(schema).append(typed->view()).finish(), scratch);
  auto invalid = put(schema, "values[0]", 256);
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error().code, ErrorCode::InvalidValue);
  EXPECT_EQ(invalid.error().message, "value does not match the field");
  EXPECT_EQ(invalid.error().path, "values[0]");
  for (std::string_view text : {"put values[0] 256", "insert ps[0] {n:1}"}) {
    auto bad = parse(schema, text);
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidValue);
    EXPECT_EQ(bad.error().message,
              "value does not match the field type or range");
    EXPECT_EQ(bad.error().position, text.rfind(' ') + 1);
  }
  auto partial = parse(schema, "put ps[0] {n:1}");
  ASSERT_TRUE(partial);
  auto document = input;
  auto applied = editInPlace(schema, document, partial->view());
  ASSERT_TRUE(applied);
  EXPECT_TRUE(*applied);

  wire::RequestT native;
  partial->view().serialized().UnPackTo(&native);
  const auto* putData = native.operation.AsPut();
  flatbuffers::FlatBufferBuilder b;
  auto insert =
      wire::CreateInsertDirect(b, &putData->offsets, &putData->payload);
  wire::FinishRequestBuffer(
      b, wire::CreateRequest(b, Operation::Insert, insert.Union()));
  auto raw = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  ASSERT_TRUE(raw);
  auto envelope = bindSchema(*raw, "test");
  ASSERT_TRUE(envelope);
  auto replay = readBound(*envelope, "test");
  auto appended = PatchBuilder(schema).append(*raw).finish();
  ASSERT_TRUE(replay && appended);
  for (auto view : {*raw, *replay, appended->view()}) {
    auto failed = edit(schema, input, view);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().code, ErrorCode::Refused);
    EXPECT_EQ(failed.error().message,
              "the request cannot be applied faithfully");
    EXPECT_EQ(failed.error().path, "ps[0]");
    document = input;
    auto changed = editInPlace(schema, document, view);
    ASSERT_TRUE(changed);
    EXPECT_FALSE(*changed);
    EXPECT_EQ(input, document);
  }
  b.Clear();
  auto path = resolvePath(schema, "t");
  ASSERT_TRUE(path);
  const auto offsets = path->offsets();
  auto malformed =
      wire::CreatePut(b, b.CreateVector(offsets.data(), offsets.size()),
                      b.CreateVector(ByteBuffer{1, 2, 3, 4}));
  wire::FinishRequestBuffer(
      b, wire::CreateRequest(b, Operation::Put, malformed.Union()));
  auto table = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  ASSERT_TRUE(table);
  auto desc = describe(schema, *table);
  ASSERT_FALSE(desc);
  EXPECT_EQ(desc.error().code, ErrorCode::InvalidValue);
  EXPECT_EQ(desc.error().message,
            "invalid payload or value cannot be represented without loss");
  EXPECT_EQ(desc.error().path, "t");
}

TEST(WireCompatibility, RejectsUnknownOperationAtomically) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { xs:[int]; } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{xs:[10,20]}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  const auto original = input;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto unknown = static_cast<Operation>(255);
  const std::vector<uint32_t> path{4, 0};
  for (bool nested : {false, true}) {
    flatbuffers::FlatBufferBuilder b;
    auto tag = unknown;
    auto body = wire::CreateDeleteDirect(b, &path).Union();
    if (nested) {
      const auto sibling = wire::CreateDeleteDirect(b, &path).Union();
      body = wire::CreatePatch(
                 b, b.CreateVector(std::vector<uint32_t>{}),
                 b.CreateVector(std::vector{Operation::Delete, unknown}),
                 b.CreateVector(std::vector{sibling, body}))
                 .Union();
      tag = Operation::Patch;
    }
    wire::FinishRequestBuffer(b, wire::CreateRequest(b, tag, body));
    const auto request =
        RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
    if (!nested) {
      EXPECT_FALSE(request);
      continue;
    }
    ASSERT_TRUE(request);
    EXPECT_FALSE(describe(schema, *request));
    const auto result = edit(schema, input, *request);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::InvalidRequest);
    ASSERT_EQ(result.error().operations.size(), 1u);
    EXPECT_EQ(result.error().operations.front(), 1u);
    flatbuffers::FlatBufferBuilder output;
    const auto applied = tryApplyRequest(
        output, schema, *flatbuffers::GetRoot<flatbuffers::Table>(input.data()),
        *request);
    EXPECT_EQ(applied.outcome, ApplyOutcome::Refused);
    EXPECT_TRUE(applied.root.IsNull());
    EXPECT_EQ(output.GetSize(), 0);
    EXPECT_EQ(input, original);
  }
}

TEST(TypedComposites, OwnsSpansAndReplaysScopedReplacements) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder b;
  matcher_test::FinishTestSchemaBuffer(b, matcher_test::CreateTestSchema(b));
  const std::span<const uint8_t> input(b.GetBufferPointer(), b.GetSize());
  int numbers[]{-128, 0, 127};
  std::string first = "one";
  const std::string_view names[]{first, "two"};
  const bool flags[]{true, false};
  const double floats[]{1.25, 2.5};
  const Value numbersCopy = std::span{numbers};
  const Value namesCopy = std::span{names};
  numbers[0] = 256;
  first.clear();
  PatchBuilder child(schema, "object");
  child.put("i8_vector", numbersCopy)
      .put("string_vector", namesCopy)
      .put("b_vector", std::span{flags})
      .put("f32_vector", std::span{floats});
  auto request = PatchBuilder(schema).append(child).finish();
  ASSERT_TRUE(request) << request.error().message;
  auto replay = RequestView::fromBytes(request->bytes());
  ASSERT_TRUE(replay);
  auto actual = edit(schema, input, *replay);
  auto expected = edit(schema, input, R"(patch {patch object {
    put i8_vector [-128,0,127]; put string_vector ["one","two"];
    put b_vector [true,false]; put f32_vector [1.25,2.5]}})");
  ASSERT_TRUE(expected && actual);
  EXPECT_EQ(*actual, *expected);
  EXPECT_TRUE(put(schema, "i8_vector", std::span<const int>{}));
  EXPECT_FALSE(put(schema, "string_vector", std::span<const int>{}));
  EXPECT_FALSE(put(schema, "object_vector", std::span<const int>{}));
  EXPECT_FALSE(put(schema, "i8_vector", std::span{numbers}));
  EXPECT_FALSE(put(schema, "i32", numbersCopy));
  EXPECT_FALSE(put(schema, "i32_vector[0]", numbersCopy));
  EXPECT_FALSE(put(schema, "i32_vector", namesCopy));
  const uint64_t big[]{UINT64_MAX};
  EXPECT_TRUE(put(schema, "ui64_vector", std::span{big}));
  EXPECT_FALSE(put(schema, "i64_vector", std::span{big}));
}

TEST(TypedComposites, EnumOrdinalsAndFixedArrayPrefixesReplayLikeText) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder b;
  matcher_test::FinishTestSchemaBuffer(b, matcher_test::CreateTestSchema(b));
  auto input = edit(schema, {b.GetBufferPointer(), b.GetSize()},
                    "put object.nested.inner.arr [1,2,3]");
  ASSERT_TRUE(input);
  auto path = resolvePath(schema, "object.nested.inner.arr");
  ASSERT_TRUE(path);
  int prefix[]{-32768, 32767};
  const Value saved = std::span{prefix};
  prefix[0] = 40000;
  using matcher_test::Color;
  const Color colors[]{Color::Green, Color::Blue};
  auto request = PatchBuilder(schema, "object")
                     .put(*path, saved)
                     .put("color", Color::Blue)
                     .put("color_vector", std::span{colors})
                     .insert("color_vector[1]", Color::Red)
                     .finish();
  ASSERT_TRUE(request) << request.error().message;
  auto actual = edit(schema, *input, request->view());
  auto expected =
      edit(schema, *input,
           "patch object {put nested.inner.arr [-32768,32767]; put color 5; "
           "put color_vector [4,5]; insert color_vector[1] 0}");
  ASSERT_TRUE(actual && expected);
  EXPECT_EQ(*actual, *expected);
  EXPECT_EQ(std::get<int64_t>(
                get(schema, *actual, "object.nested.inner.arr[2]")->value),
            3);
  auto description = describe(schema, request->view());
  ASSERT_TRUE(description);
  EXPECT_EQ(*actual, edit(schema, *input, description->format()).value());
  EXPECT_FALSE(put(*path, std::span{prefix}));
  EXPECT_FALSE(put(*path, std::span<const int>{}));
  const int oversized[]{1, 2, 3, 4};
  EXPECT_FALSE(put(*path, std::span{oversized}));
  enum class Signed : int { negative = -1 };
  enum class Unsigned : uint64_t { max = UINT64_MAX };
  EXPECT_FALSE(put(schema, "color", Signed::negative));
  EXPECT_TRUE(put(schema, "i8", Signed::negative));
  EXPECT_TRUE(put(schema, "ui64", Unsigned::max));
  EXPECT_FALSE(put(schema, "i64", Unsigned::max));
}

TEST(TypedComposites, ChecksFinishedTablesAndPreservesExplicitDefaults) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder b;
  b.ForceDefaults(true);
  auto start = b.StartTable();
  b.AddElement<int32_t>(matcher_test::TestSchema::VT_I32, 0, 0);
  b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
  auto table = Value::table({b.GetBufferPointer(), b.GetSize()});
  b.Clear();
  matcher_test::FinishTestSchemaBuffer(b, matcher_test::CreateTestSchema(b));
  const std::span<const uint8_t> input(b.GetBufferPointer(), b.GetSize());
  auto path = resolvePath(schema, "object");
  ASSERT_TRUE(path);
  auto request = put(*path, table);
  ASSERT_TRUE(request);
  auto output = edit(schema, input, request->view());
  ASSERT_TRUE(output);
  auto read = get(schema, *output, "object.i32");
  ASSERT_TRUE(read);
  EXPECT_TRUE(read->stored);
  EXPECT_EQ(std::get<int64_t>(read->value), 0);
  EXPECT_TRUE(put(schema, "object_vector[1]", table));
  EXPECT_FALSE(put(schema, "i32", table));
  EXPECT_FALSE(put(schema, "object_vector", table));
  EXPECT_FALSE(put(schema, "scalars", table));
  EXPECT_FALSE(put(schema, "object", Value::table(input.first(3))));
  flatbuffers::FlatBufferBuilder leaf;
  leaf.Finish(matcher_test::CreateInteger(leaf, 7));
  auto member = put(schema, "number.Integer",
                    Value::table({leaf.GetBufferPointer(), leaf.GetSize()}));
  ASSERT_TRUE(member);
  auto byText = edit(schema, input, "put number.Integer {value:7}");
  auto byValue = edit(schema, input, member->view());
  ASSERT_TRUE(byText && byValue);
  EXPECT_EQ(*byText, *byValue);
}

TEST(TypedComposites, TableListsOwnAndVerifyEveryElementBeforeReplay) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder source;
  matcher_test::FinishTestSchemaBuffer(source,
                                       matcher_test::CreateTestSchema(source));
  const std::span<const uint8_t> input(source.GetBufferPointer(),
                                       source.GetSize());
  auto row = [](int id, int value) {
    flatbuffers::FlatBufferBuilder b;
    b.ForceDefaults(true);
    b.Finish(matcher_test::CreateById(b, id, value));
    return ByteBuffer(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
  };
  auto rows = Value::tables(std::vector{row(1, 0), row(1, 9), row(3, 1)});
  auto request = PatchBuilder(schema, "object").put("by_id", rows).finish();
  ASSERT_TRUE(request) << request.error().message;
  auto bound = bindSchema(request->view(), "test");
  ASSERT_TRUE(bound);
  auto replay = readBound(*bound, "test");
  ASSERT_TRUE(replay);
  auto out = edit(schema, input, *replay);
  ASSERT_TRUE(out) << out.error().message;
  const auto* root = matcher_test::GetTestSchema(out->data());
  ASSERT_NE(root->object(), nullptr);
  auto* values = root->object()->by_id();
  ASSERT_NE(values, nullptr);
  ASSERT_EQ(values->size(), 3u);
  EXPECT_EQ(values->Get(0)->value(), 0);
  EXPECT_EQ(values->Get(1)->value(), 9);
  EXPECT_EQ(values->Get(2)->id(), 3);
  EXPECT_TRUE(get(schema, *out, "object.by_id[0].value")->stored);
  auto expected =
      edit(schema, input,
           "put object.by_id [{id:1,value:0},{id:1,value:9},{id:3,value:1}]");
  ASSERT_TRUE(expected);
  auto* text = matcher_test::GetTestSchema(expected->data())->object()->by_id();
  ASSERT_EQ(text->size(), values->size());
  for (flatbuffers::uoffset_t i = 0; i < values->size(); ++i) {
    EXPECT_EQ(values->Get(i)->id(), text->Get(i)->id());
    EXPECT_EQ(values->Get(i)->value(), text->Get(i)->value());
  }
  EditOptions limits;
  limits.limits.maxVectorBytes = 8;
  EXPECT_EQ(edit(schema, input, *replay, limits).error().code,
            ErrorCode::ResourceLimit);
  auto clear = put(schema, "object.by_id", Value::tables({}));
  ASSERT_TRUE(clear);
  auto empty = edit(schema, *out, clear->view());
  ASSERT_TRUE(empty);
  EXPECT_EQ(
      matcher_test::GetTestSchema(empty->data())->object()->by_id()->size(),
      0u);
  auto reversed =
      put(schema, "by_id", Value::tables(std::vector{row(2, 3), row(1, 4)}));
  ASSERT_TRUE(reversed);
  EXPECT_EQ(edit(schema, input, reversed->view()).error().code,
            ErrorCode::Refused);
  auto description = describe(schema, reversed->view());
  ASSERT_TRUE(description);
  EXPECT_TRUE(parse(schema, description->format()));
  auto invalid = Value::tables(std::vector{row(1, 2), ByteBuffer{1, 2}});
  auto bad = PatchBuilder(schema).put("i32", 1).put("by_id", invalid).finish();
  ASSERT_FALSE(bad);
  EXPECT_EQ(bad.error().code, ErrorCode::InvalidValue);
  EXPECT_EQ(bad.error().operations, std::vector<size_t>{1});
  for (auto path :
       {"by_id[0]", "object", "i32_vector", "aligned_vector", "by_name"})
    EXPECT_FALSE(put(schema, path, rows)) << path;
}

TEST(RequestProperties, DecimalFloatRoundingUsesDestinationWidth) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder b;
  matcher_test::FinishTestSchemaBuffer(b, matcher_test::CreateTestSchema(b));
  const std::span<const uint8_t> input(b.GetBufferPointer(), b.GetSize());
  auto check = [&](const std::string& digits, uint32_t bits) {
    SCOPED_TRACE(digits);
    const auto text = "patch {put f32 " + digits + "; put f32_vector [" + digits
                      + "]; insert f32_vector[0] " + digits
                      + "; put scalars {f32:" + digits
                      + "}; put wide.f32_array [" + digits
                      + "]; put object {f32:" + digits + "}}";
    auto req = parse(schema, text);
    ASSERT_TRUE(req) << toString(req.error());
    auto formatted = describe(schema, req->view());
    ASSERT_TRUE(formatted) << toString(formatted.error());
    auto output = edit(schema, input, req->view());
    ASSERT_TRUE(output) << toString(output.error());
    EXPECT_EQ(*output, edit(schema, input, formatted->format()).value());
    for (auto path : {"f32", "f32_vector[0]", "f32_vector[1]", "scalars.f32",
                      "wide.f32_array[0]", "object.f32"}) {
      auto read = get(schema, *output, path);
      ASSERT_TRUE(read) << path;
      EXPECT_EQ(std::bit_cast<uint32_t>(
                    static_cast<float>(std::get<double>(read->value))),
                bits)
          << path;
    }
  };
  check("16777217.000000001", 0x4b800001u);
  check("16777217", 0x4b800000u);
  check("16777216.999999999", 0x4b800000u);
  check("-0", 0x80000000u);
  check("1e-45", 1u);
  check("-1e-100", 0x80000000u);
  check("340282356779733661637539395458142568447", 0x7f7fffffu);
  for (auto text : {"put f32 340282356779733661637539395458142568448",
                    "put object {f32:340282356779733661637539395458142568448}",
                    "put f32 0xFF", "put f64 0xFF", "put object {f64:0xFF}",
                    "put f32_vector [0x1]", "insert f32_vector[0] 0x1"}) {
    EXPECT_FALSE(parse(schema, text)) << text;
  }
  EXPECT_TRUE(parse(schema, "put i32 0xFF"));
  auto zero = edit(schema, input, "put f64 -0");
  ASSERT_TRUE(zero);
  EXPECT_TRUE(std::signbit(matcher_test::GetTestSchema(zero->data())->f64()));
}

TEST(RequestProperties, ReusesTableSchemaOnlyWithinOneCall) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table A { x:int; }
    table B { y:double; }
    table Root { a:A; b:B; rows:[A]; child:Root; }
    root_type Root;
  )"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto exercise = [&] {
    for (int i = 0; i < 8; ++i) {
      auto bad =
          parse(schema, "patch {put a {x:1}; patch child {put b {x:2}}}");
      if (bad || bad.error().code != ErrorCode::InvalidValue
          || bad.error().operations != std::vector<size_t>{1, 0})
        return false;
      auto mixed = parse(schema,
                         "patch {put a {x:0}; patch child {put b {y:-0.0}; put "
                         "rows [{x:4},{}]}; put b {y:1.25}}");
      if (!mixed) return false;
      auto description = describe(schema, mixed->view());
      if (!description) return false;
      auto replay = parse(schema, description->format());
      if (!replay || !std::ranges::equal(replay->bytes(), mixed->bytes()))
        return false;
    }
    return true;
  };
  auto concurrent = std::async(std::launch::async, exercise);
  EXPECT_TRUE(exercise());
  EXPECT_TRUE(concurrent.get());
}

TEST(RequestProperties, TypedFloatWritesRoundOnceAndSurviveFormatting) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder b;
  matcher_test::FinishTestSchemaBuffer(b, matcher_test::CreateTestSchema(b));
  const std::span<const uint8_t> input(b.GetBufferPointer(), b.GetSize());
  auto check = [&](auto n, uint32_t bits) {
    SCOPED_TRACE(bits);
    const auto values = std::array{n};
    auto typed = PatchBuilder(schema)
                     .put("f32", n)
                     .put("f32_vector", std::span{values})
                     .insert("f32_vector[0]", n)
                     .put("scalars.f32", n)
                     .put("wide.f32_array", std::span{values})
                     .finish();
    ASSERT_TRUE(typed);
    auto raw = RequestView::fromBytes(typed->bytes());
    ASSERT_TRUE(raw);
    auto envelope = bindSchema(*raw, "test");
    ASSERT_TRUE(envelope);
    auto bound = readBound(*envelope, "test");
    ASSERT_TRUE(bound);
    auto description = describe(schema, *bound);
    ASSERT_TRUE(description);
    auto text = parse(schema, description->format());
    ASSERT_TRUE(text);
    const auto replayDescription = describe(schema, text->view());
    ASSERT_TRUE(replayDescription);
    EXPECT_EQ(replayDescription->format(), description->format());
    for (auto view : {typed->view(), *raw, *bound, text->view()}) {
      auto result = edit(schema, input, view);
      ASSERT_TRUE(result);
      for (auto name : {"f32", "f32_vector[0]", "f32_vector[1]", "scalars.f32",
                        "wide.f32_array[0]"}) {
        auto read = get(schema, *result, name);
        ASSERT_TRUE(read && read->stored) << name;
        EXPECT_EQ(std::bit_cast<uint32_t>(
                      static_cast<float>(std::get<double>(read->value))),
                  bits)
            << name;
      }
    }
  };
  check(0.1, 0x3dcccccdu);
  check(1.0 + 0x1p-24, 0x3f800000u);
  check(9007199791611905LL, 0x5a000001u);
  check(9007199791611905ULL, 0x5a000001u);
  check((1ULL << 63) + (1ULL << 39) + 1, 0x5f000001u);
  check(std::numeric_limits<uint64_t>::max(), 0x5f800000u);
  check(-9007199791611905LL, 0xda000001u);
  check(-0.0, 0x80000000u);
  check(0x1p-149, 1u);
  check(std::numeric_limits<double>::infinity(), 0x7f800000u);
  for (auto name :
       {"f32", "f32_vector[0]", "scalars.f32", "wide.f32_array[0]"}) {
    auto over = put(schema, name, 1e39);
    ASSERT_FALSE(over) << name;
    EXPECT_EQ(over.error().code, ErrorCode::InvalidValue);
  }
}

TEST(RequestProperties, SignedNaNsSurviveDescriptionAndReplay) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder fbb;
  matcher_test::FinishTestSchemaBuffer(fbb,
                                       matcher_test::CreateTestSchema(fbb));
  const std::span<const uint8_t> input(fbb.GetBufferPointer(), fbb.GetSize());
  for (const double sign : {1.0, -1.0}) {
    auto typed =
        PatchBuilder(schema)
            .put("f32", std::copysign(std::numeric_limits<float>::quiet_NaN(),
                                      static_cast<float>(sign)))
            .put("f64",
                 std::copysign(std::numeric_limits<double>::quiet_NaN(), sign))
            .finish();
    ASSERT_TRUE(typed);
    auto description = describe(schema, typed->view());
    ASSERT_TRUE(description);
    auto replay = parse(schema, description->format());
    ASSERT_TRUE(replay);
    for (auto request : {typed->view(), replay->view()}) {
      auto result = edit(schema, input, request);
      ASSERT_TRUE(result);
      const auto* root = matcher_test::GetTestSchema(result->data());
      EXPECT_TRUE(std::isnan(root->f32()));
      EXPECT_TRUE(std::isnan(root->f64()));
      EXPECT_EQ(std::signbit(root->f32()), sign < 0);
      EXPECT_EQ(std::signbit(root->f64()), sign < 0);
    }
  }
}

TEST(RequestProperties, RejectsOrphanedTagsWhileConstructingTables) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  for (std::string_view value :
       {"{number_type:Integer}", "{number_type:Integer,number:null}",
        "{number_vector_type:[Integer]}", "{object:{number_type:Integer}}",
        "{sparse_type:Fraction}", "{f32:1e-45,number_type:Integer}"}) {
    SCOPED_TRACE(value);
    for (auto prefix : {"put object ", "insert object_vector[0] "}) {
      const auto text = std::string(prefix) + std::string(value);
      auto result = parse(schema, text);
      EXPECT_FALSE(result) << text;
      if (result) continue;
      EXPECT_EQ(result.error().code, ErrorCode::InvalidValue);
      EXPECT_EQ(result.error().position, text.find('{'));
    }
    const std::string batch =
        "patch {put i8 1; patch object {put object_vector [{},"
        + std::string(value) + "]}}";
    auto nested = parse(schema, batch);
    EXPECT_FALSE(nested) << batch;
    if (nested) continue;
    EXPECT_EQ(nested.error().code, ErrorCode::InvalidValue);
    EXPECT_EQ(nested.error().operations, (std::vector<size_t>{1, 0}));
    EXPECT_EQ(nested.error().path, "object_vector");
    EXPECT_EQ(nested.error().position, batch.find('['));
  }
  for (auto text :
       {"put object {}", "put object {number_type:NONE}",
        "put object {number_vector_type:[]}",
        "put object {number_vector_type:[],number_vector:[]}",
        "put object {sparse_type:Fraction,sparse:{}}",
        "put object {object:{number_type:Integer,number:{}}}",
        "put object_vector [{number_type:Integer,number:{}},{}]",
        "insert object_vector[0] {number_type:Integer,number:{}}",
        "put object {number_type:Integer,number:{value:3}}",
        "put object {number_vector_type:[Integer],number_vector:[{}]}"})
    EXPECT_TRUE(parse(schema, text)) << text;
}

TEST(RequestProperties, TableScalarsFollowDirectPutRules) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  for (
      auto text :
      {"put object.f32 1e39", "put object {f32:1e39}", "put object {f64:1e309}",
       "put object {color:Purple}", R"(put object {color:"5"})",
       "put object {color_vector:[Red,Unknown]}",
       "put object {marker_vector:[{on:true,color:Purple}]}",
       "put object {object:{b:2}}", "put object {i8:128}",
       R"(put object {i32:"21"})", "put object {ui32:-1}",
       "put object {b_vector:[true,2]}", "put object {i32:1e2}",
       "put object {i32:true}", "put object_vector [{i32:1},{f32:1e39}]",
       "put number.FloatingPoint {value:1e39}",
       R"(put object {number_type:"Integer",number:{value:"3"}})",
       R"(put object {number_vector_type:["FloatingPoint"],number_vector:[{value:1e39}]})"}) {
    SCOPED_TRACE(text);
    auto result = parse(schema, text);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::InvalidValue);
  }
  for (
      auto text :
      {"put object {i8:-128,ui64:18446744073709551615,b:1}",
       "put object {color:Blue}", R"(put object {color:"Blue"})",
       "put object {color_vector:[Red,Blue]}",
       "put object {marker_vector:[{on:true,color:Blue}]}",
       "put object_vector [{f32:3.4028235e38},{b:false}]",
       "put object {f32:-inf,f64:nan}", "put number.FloatingPoint {value:inf}",
       R"(put object {number_type:Integer,number:{value:3}})",
       R"(put object {number_vector_type:["FloatingPoint"],number_vector:[{value:1.25}]})"}) {
    SCOPED_TRACE(text);
    ASSERT_TRUE(parse(schema, text));
  }
}

TEST(RequestProperties, PreservesNegativeNaNsInsideTableJson) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder fbb;
  matcher_test::FinishTestSchemaBuffer(fbb,
                                       matcher_test::CreateTestSchema(fbb));
  const std::span<const uint8_t> input(fbb.GetBufferPointer(), fbb.GetSize());
  auto request = parse(schema, R"(patch {
    put object {f32:-nan, f64:-nan, object:{f32:-nan,f64:-nan},
                f64_vector:[nan,-nan],number_type:FloatingPoint,number:{value:-nan}};
    put object_vector [{f32:-nan,f64:-nan}];
    put number.FloatingPoint {value:-nan}
  })");
  ASSERT_TRUE(request);
  auto description = describe(schema, request->view());
  ASSERT_TRUE(description) << description.error().message;
  auto replay = parse(schema, description->format());
  ASSERT_TRUE(replay);
  for (auto view : {request->view(), replay->view()}) {
    auto result = edit(schema, input, view);
    ASSERT_TRUE(result) << result.error().message;
    const auto* root = matcher_test::GetTestSchema(result->data());
    for (const auto* table : {root->object(), root->object()->object(),
                              root->object_vector()->Get(0)}) {
      EXPECT_TRUE(std::isnan(table->f32()) && std::signbit(table->f32()));
      EXPECT_TRUE(std::isnan(table->f64()) && std::signbit(table->f64()));
    }
    for (const auto* table : {root, root->object()}) {
      const auto* number = table->number_as_FloatingPoint();
      ASSERT_NE(number, nullptr);
      EXPECT_TRUE(std::isnan(number->value()) && std::signbit(number->value()));
    }
    EXPECT_FALSE(std::signbit(root->object()->f64_vector()->Get(0)));
    EXPECT_TRUE(std::signbit(root->object()->f64_vector()->Get(1)));
  }
}

TEST(RequestProperties, DescribesNestedOperationsAndEscapesValues) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Child { value:ulong; text:string; d:double; f:float; nums:[double]; }
    struct Point { x:int; y:double; }
    union Pick { Child }
    table Nested { child:Child; pick:Pick; points:[Point]; }
    table Root { nested:Nested; child:Child; pick:Pick; list:[Child]; pt:Point; flags:[bool]; d:double; }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse(R"({child:{value:1},list:[{value:3}]})"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (
      auto text :
      {R"(patch {patch child {put value 18446744073709551615; put text "a\x00\xFF\n\"\\"}; delete list[00]})",
       R"(patch {put child.value 0xF; insert list[0] {text:"added"}})",
       R"(put pt {x:3,y:1.2345678901234567})",
       R"(put pick.Child {value:3,text:"hello"})",
       R"(put flags [true,false,1])", R"(put list [{value:1},{text:"two"}])",
       R"(put child {text:"hello"})", "put child {d:1.2345678901234567}",
       R"(put nested {pick_type:"Child",pick:{d:1.2345678901234567},child:{f:0.21},points:[{x:2,y:5e-324}]})",
       "put child {d:5e-324}", "put list [{d:0.30000000000000004}]",
       "put child {d:1e300,f:3.4028235e38}",
       "put child {nums:[1.2345678901234567,5e-324,1e300]}", "put d -0.0",
       "put d -inf", "put d nan", "patch {}"}) {
    SCOPED_TRACE(text);
    auto request = parse(schema, text);
    ASSERT_TRUE(request);
    auto description = describe(schema, request->view());
    ASSERT_TRUE(description) << description.error().message;
    auto formatted = description->format();
    SCOPED_TRACE(formatted);
    Limits limits;
    limits.maxDescriptionBytes = formatted.size();
    EXPECT_TRUE(describe(schema, request->view(), limits));
    --limits.maxDescriptionBytes;
    auto shortText = describe(schema, request->view(), limits);
    ASSERT_FALSE(shortText);
    EXPECT_EQ(shortText.error().code, ErrorCode::ResourceLimit);
    EXPECT_LT(formatted.size(), 200u);
    if (formatted.starts_with("patch {put child.value")) {
      ASSERT_EQ(description->children.size(), 2u);
      EXPECT_EQ(description->children[1].operation, Operation::Insert);
      EXPECT_NE(description->children[1].value.find("added"),
                std::string::npos);
    }
    if (formatted.starts_with("patch {patch")) {
      ASSERT_EQ(description->children.size(), 2u);
      EXPECT_EQ(description->children[0].path, "child");
      ASSERT_EQ(description->children[0].children.size(), 2u);
      EXPECT_EQ(description->children[0].children[0].value,
                "18446744073709551615");
      EXPECT_EQ(description->children[1].operation, Operation::Delete);
      EXPECT_EQ(description->children[1].path, "list[0]");
    }
    auto replay = parse(schema, formatted);
    ASSERT_TRUE(replay);
    auto before = edit(schema, input, request->view());
    ASSERT_TRUE(before) << before.error().message;
    expectSame(before, edit(schema, input, replay->view()));
    EXPECT_EQ(describe(schema, replay->view()).value().format(), formatted);
  }
}

TEST(RequestProperties, BoundsSharedDescriptionAndTableBuilders) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Child { names:[string]; } table Root { c:Child; } "
                   "root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder b;
  auto s = b.CreateString(std::string(2048, 'a'));
  auto names = b.CreateVector(std::vector(2304, s));
  auto start = b.StartTable();
  b.AddOffset(4, names);
  b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
  auto request =
      put(schema, "c", Value::table({b.GetBufferPointer(), b.GetSize()}));
  ASSERT_TRUE(request);
  auto limits = Limits::external();
  ASSERT_LT(request->bytes().size(), limits.maxRequestBytes);
  auto expanded = describe(schema, request->view(), limits);
  ASSERT_FALSE(expanded);
  EXPECT_EQ(expanded.error().code, ErrorCode::ResourceLimit);

  // Each multi-byte codepoint spans the escaping chunk boundary.
  for (const auto* escape : {"\\u00A2", "\\u20AC", "\\uD83D\\uDE03"}) {
    SCOPED_TRACE(escape);
    auto small = parse(schema, "patch {put c {names:[\""
                                   + std::string(1023, 'a') + escape + "\"]}}");
    ASSERT_TRUE(small);
    limits.maxOutputBytes = 0;
    limits.maxBuilderBytes.reset();
    auto result = describe(schema, small->view(), limits);
    ASSERT_TRUE(result);
    EXPECT_NE(result->format().find(escape), std::string::npos);
    for (size_t bytes : {0u, 4096u}) {
      limits.maxBuilderBytes = bytes;
      auto refused = describe(schema, small->view(), limits);
      ASSERT_FALSE(refused);
      EXPECT_EQ(refused.error().code, ErrorCode::ResourceLimit);
      EXPECT_EQ(refused.error().operations, std::vector<size_t>{0});
    }
  }
}

TEST(RequestProperties, DescriptionBuildersCanBindBeforeText) {
  // Scaled version of 995 empty tables shared across 1,000 parents.
  // Keep the test quick under asserting builds and sanitizers.
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table E {} table M { es:[E]; } table H { ms:[M]; } table "
                   "Root { h:H; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder b;
  using TableOffset = flatbuffers::Offset<flatbuffers::Table>;
  auto empty = TableOffset(b.EndTable(b.StartTable()));
  auto wrap = [&](TableOffset item, size_t count) {
    auto offsets = b.CreateVector(std::vector(count, item));
    auto start = b.StartTable();
    b.AddOffset(4, offsets);
    return TableOffset(b.EndTable(start));
  };
  b.Finish(wrap(wrap(empty, 99), 100));
  auto request =
      put(schema, "h", Value::table({b.GetBufferPointer(), b.GetSize()}));
  ASSERT_TRUE(request);
  auto limits = Limits::external();
  limits.maxDescriptionBytes = 32 * 1024;
  auto limited = describe(schema, request->view(), limits);
  ASSERT_FALSE(limited);
  EXPECT_EQ(limited.error().code, ErrorCode::ResourceLimit);
  EXPECT_NE(limited.error().message.find("builder"), std::string::npos);
  limits.maxBuilderBytes = 1024 * 1024;
  auto result = describe(schema, request->view(), limits);
  ASSERT_TRUE(result);
  EXPECT_LT(result->format().size(), limits.maxDescriptionBytes);
}

TEST(RequestProperties, RejectsRepeatedMembersInWireMerges) {
  std::string bfbs;
  ASSERT_TRUE(test::loadTestSchema(bfbs));
  const auto& schema = *reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder source;
  matcher_test::FinishTestSchemaBuffer(source,
                                       matcher_test::CreateTestSchema(source));
  const ByteBuffer input(source.GetBufferPointer(),
                         source.GetBufferPointer() + source.GetSize());
  auto stored = edit(schema, input,
                     "patch {put scalars.i32 7; put nested.inner.a 8; put "
                     "struct_vector[0].i32 9}");
  ASSERT_TRUE(stored);
  for (std::string_view name : {"scalars", "nested", "struct_vector[0]"}) {
    SCOPED_TRACE(name);
    auto path = resolvePath(schema, name);
    ASSERT_TRUE(path);
    const auto steps = path->offsets();
    std::vector<uint32_t> offsets(steps.begin(), steps.end());
    flexbuffers::Builder value;
    const auto outer = value.StartMap();
    if (name == "nested") {
      const auto inner = value.StartMap("inner");
      value.Int("a", 1);
      value.Int("a", 2);
      value.EndMap(inner);
    } else {
      value.Int("i32", 1);
      value.Int("i32", 2);
    }
    value.EndMap(outer);
    value.Finish();
    flatbuffers::FlatBufferBuilder b;
    auto put = wire::CreatePutDirect(b, &offsets, &value.GetBuffer());
    wire::FinishRequestBuffer(
        b, wire::CreateRequest(b, Operation::Put, put.Union()));
    auto request = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
    ASSERT_TRUE(request);
    auto bound = bindSchema(*request, "test");
    ASSERT_TRUE(bound);
    auto replay = readBound(*bound, "test");
    ASSERT_TRUE(replay);
    for (auto view : {*request, *replay}) {
      EXPECT_FALSE(describe(schema, view));
      EXPECT_FALSE(edit(schema, input, view));
      auto document = *stored;
      auto changed = editInPlace(schema, document, view);
      ASSERT_TRUE(changed);
      EXPECT_FALSE(*changed);
      EXPECT_EQ(document, *stored);
      flatbuffers::FlatBufferBuilder dest;
      auto result = tryApplyRequest(
          dest, schema, *flatbuffers::GetAnyRoot(input.data()), view);
      EXPECT_EQ(result.outcome, ApplyOutcome::Refused);
      EXPECT_EQ(dest.GetSize(), 0u);
      auto patch = PatchBuilder(schema).put("i8", 1).append(view).finish();
      ASSERT_TRUE(patch);
      auto edited = edit(schema, input, patch->view());
      ASSERT_FALSE(edited);
      EXPECT_EQ(edited.error().operations, std::vector<size_t>{1});
      EXPECT_EQ(edited.error().path, name);
    }
  }
  EXPECT_TRUE(edit(schema, input, "put nested {inner:{a:1}}"));
  EXPECT_TRUE(edit(schema, input, "put struct_vector[0] {}"));
}

TEST(RequestProperties, RejectsInvalidAndUnspellableWireValues) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { n:int; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (auto offsets : {std::vector<uint32_t>{}, std::vector<uint32_t>{4},
                       std::vector<uint32_t>{999}}) {
    flatbuffers::FlatBufferBuilder b;
    std::vector<uint8_t> bytes{1};
    auto put = wire::CreatePutDirect(b, &offsets, &bytes);
    wire::FinishRequestBuffer(
        b, wire::CreateRequest(b, Operation::Put, put.Union()));
    auto request = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
    ASSERT_TRUE(request);
    auto result = describe(schema, *request);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, offsets == std::vector<uint32_t>{4}
                                       ? ErrorCode::InvalidValue
                                       : ErrorCode::InvalidPath);
  }
}

TEST(RequestProperties, RetainsExplicitDefaultsInTableJson) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "table Child { n:int; } table Root { child:Child; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder table;
  table.ForceDefaults(true);
  auto start = table.StartTable();
  table.AddElement<int32_t>(4, 0, 0);
  table.Finish(flatbuffers::Offset<flatbuffers::Table>(table.EndTable(start)));
  flatbuffers::FlatBufferBuilder b;
  auto offsets = b.CreateVector(std::vector<uint32_t>{4});
  auto put = wire::CreatePut(
      b, offsets, b.CreateVector(table.GetBufferPointer(), table.GetSize()));
  wire::FinishRequestBuffer(
      b, wire::CreateRequest(b, Operation::Put, put.Union()));
  auto request = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  ASSERT_TRUE(request);
  auto patch = PatchBuilder(schema).append(*request).finish();
  ASSERT_TRUE(patch);
  auto result = describe(schema, patch->view());
  ASSERT_TRUE(result);
  EXPECT_EQ(result->format(), R"(patch {put child {"n":0}})");
}

using fbrequest::detail::PatchMode;

void compareErrors(const Error& expected, const Error& actual) {
  EXPECT_EQ(expected.code, actual.code);
  EXPECT_EQ(expected.message, actual.message);
  EXPECT_EQ(expected.position, actual.position);
  EXPECT_EQ(expected.operations, actual.operations);
  EXPECT_EQ(expected.path, actual.path);
}

ByteBuffer contents(const flatbuffers::FlatBufferBuilder& builder) {
  if (!builder.GetSize()) return {};
  auto* p = builder.GetCurrentBufferPointer();
  return {p, p + builder.GetSize()};
}

// Replay identical bytes through owning, checked destination and trusted
// builder APIs. The last permits a different layout and has no edit limits.
void comparePatch(const reflection::Schema& schema, const ByteBuffer& input,
                  RequestView request, EditOptions options) {
  const auto before = input;
  auto source = DocumentView::fromBytes(schema, input);
  ASSERT_TRUE(source);
  auto reference = fbrequest::detail::editWithMode(*source, request, options,
                                                   PatchMode::Sequential);
  auto actual = edit(*source, request, options);
  ASSERT_EQ(reference.has_value(), actual.has_value());
  if (actual) {
    auto a = copyBuffer(schema, *reference);
    auto b = copyBuffer(schema, *actual);
    ASSERT_TRUE(a && b);
    EXPECT_EQ(*a, *b);
  } else
    compareErrors(reference.error(), actual.error());
  flatbuffers::FlatBufferBuilder a, b;
  a.CreateString("existing");
  b.CreateString("existing");
  const auto sentinel = contents(a);
  auto ordered = fbrequest::detail::editIntoWithMode(
      a, *source, request, options, PatchMode::Sequential);
  auto optimized = editInto(b, *source, request, options);
  ASSERT_EQ(ordered.has_value(), reference.has_value());
  ASSERT_EQ(optimized.has_value(), actual.has_value());
  if (optimized) {
    EXPECT_EQ(contents(a), *reference);
    EXPECT_EQ(contents(b), *actual);
  } else {
    compareErrors(reference.error(), ordered.error());
    compareErrors(actual.error(), optimized.error());
    // Bounded edits are staged. Unbounded destinations are scratch
    // on failure and their layout is not a result of the operation.
    if (options.limits.maxBuilderBytes
        || options.limits.maxOutputBytes < Limits{}.maxOutputBytes) {
      EXPECT_EQ(contents(a), sentinel);
      EXPECT_EQ(contents(b), sentinel);
    } else if (actual.error().code == ErrorCode::NotStored) {
      EXPECT_EQ(a.GetSize(), 0u);
      EXPECT_EQ(b.GetSize(), 0u);
    }
  }
  a.Clear();
  b.Clear();
  a.CreateString("existing");
  b.CreateString("existing");
  auto* root = flatbuffers::GetAnyRoot(input.data());
  auto seq = fbrequest::detail::tryApplyRequestGrowingWithin(
      a, &schema, root, &request.serialized(), options.useStringPooling,
      std::numeric_limits<uint64_t>::max(), nullptr, nullptr, nullptr,
      PatchMode::Sequential);
  auto fast = tryApplyRequest(b, &schema, root, &request.serialized(),
                              options.useStringPooling);
  ASSERT_EQ(seq.outcome, fast.outcome);
  if (fast.outcome != ApplyOutcome::Applied) {
    EXPECT_EQ(contents(a), sentinel);
    EXPECT_EQ(contents(b), sentinel);
    EXPECT_TRUE(seq.root.IsNull() && fast.root.IsNull());
  } else {
    finishBuffer(a, schema, seq.root);
    finishBuffer(b, schema, fast.root);
    auto left = copyBuffer(schema, contents(a));
    auto right = copyBuffer(schema, contents(b));
    ASSERT_TRUE(left && right);
    EXPECT_EQ(*left, *right);
  }
  EXPECT_EQ(input, before);
}

void comparePatch(const reflection::Schema& schema, const ByteBuffer& input,
                  std::string_view text, EditOptions options = {}) {
  SCOPED_TRACE(text);
  auto request = parse(schema, text);
  ASSERT_TRUE(request) << toString(request.error());
  comparePatch(schema, input, request->view(), options);
}

TEST(RequestProperties, PatchStrategiesAgreeOnWideTables) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
 struct Big { v:[int:8192]; }
 table Root { a:int; b:Big; c:Big; d:int; nums:[int]; }
 root_type Root;
 )"));
  ASSERT_TRUE(parser.Parse("{a:1,d:2,nums:[1,2,3]}"));
  const ByteBuffer small(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto input = edit(schema, small, "put b.v[0] 9");
  ASSERT_TRUE(input);
  for (const char* text :
       {"patch {put a 5; put d 6}", "patch {delete nums[0]; delete nums[0]}",
        "patch {delete b; put c.v[0] 6}"})
    comparePatch(schema, *input, text);
  // Both name the operation that overflows, though only one runs in order.
  const auto source = DocumentView::fromBytes(schema, *input);
  ASSERT_TRUE(source);
  for (const char* text :
       {"patch {put a 5; put c.v[0] 6}", "patch {put c.v[0] 6; delete b}",
        "patch {put a 5; patch {put d 6; put c.v[1] 7}}"}) {
    SCOPED_TRACE(text);
    const auto request = parse(schema, text);
    ASSERT_TRUE(request);
    const auto ordered = fbrequest::detail::editWithMode(
        *source, request->view(), {}, PatchMode::Sequential);
    const auto optimized = edit(*source, request->view());
    ASSERT_FALSE(ordered);
    ASSERT_FALSE(optimized);
    compareErrors(ordered.error(), optimized.error());
    EXPECT_EQ(optimized.error().code, ErrorCode::ResourceLimit);
    EXPECT_FALSE(optimized.error().operations.empty());
  }
}

TEST(RequestProperties, PatchStrategiesCoverFastPathsAndFailures) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
 table Child { a:string; b:string; }
 table Root { a:int; b:int; c:int; child:Child; nums:[int]; }
 root_type Root;
 )"));
  ASSERT_TRUE(
      parser.Parse(R"({a:1,b:2,c:3,child:{a:"old"},nums:[1,2,3,4,5]})"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  // Batch and slice each avoid a full 1 KiB builder. Child and final
  // writes save offset storage whose size depends on the platform.
  struct BudgetCase {
    std::string_view text;
    size_t minimumSaving;
  };
  constexpr BudgetCase cases[]{
      {"patch {put a 7; put b 8}", 1024},
      {R"(patch child {put a "x"; put b "y"})", sizeof(flatbuffers::uoffset_t)},
      {"patch {put nums[0] 7; put nums[2] 8}", 0},
      {"patch {delete b; put a 9}", sizeof(flatbuffers::uoffset_t)},
      {"patch {put a 9; delete b}", sizeof(flatbuffers::uoffset_t)},
      {"patch {delete nums[1]; delete nums[1]}", 1024}};
  for (const auto& [text, minimumSaving] : cases) {
    comparePatch(schema, input, text);
    EditOptions limited;
    // The batch builds the final table in one allocation. The reference
    // can exhaust storage in a different operation, so compare the category.
    auto request = parse(schema, text);
    auto source = DocumentView::fromBytes(schema, input);
    ASSERT_TRUE(request && source);
    limited.limits.maxBuilderBytes = 0;
    for (auto mode : {PatchMode::Optimized, PatchMode::Sequential}) {
      auto failed = fbrequest::detail::editWithMode(*source, request->view(),
                                                    limited, mode);
      ASSERT_FALSE(failed);
      EXPECT_EQ(failed.error().code, ErrorCode::ResourceLimit);
    }
    // Measure the allocation boundary on this platform. Both builder
    // capacity and the offset scratch space count toward the budget.
    SCOPED_TRACE(text);
    const auto run = [&](PatchMode mode, size_t cap) {
      limited.limits.maxBuilderBytes = cap;
      return fbrequest::detail::editWithMode(*source, request->view(), limited,
                                             mode);
    };
    const auto minimum = [&](PatchMode mode) {
      size_t lo = 0, hi = 4096;
      while (lo + 1 < hi) {
        const auto mid = lo + (hi - lo) / 2;
        if (run(mode, mid))
          hi = mid;
        else
          lo = mid;
      }
      return hi;
    };
    const auto fast = minimum(PatchMode::Optimized);
    const auto ordered = minimum(PatchMode::Sequential);
    ASSERT_LE(fast + minimumSaving, ordered);
    auto expected = run(PatchMode::Sequential, ordered);
    ASSERT_TRUE(expected);
    for (auto cap : {fast, ordered - 1, ordered, ordered + 1, size_t{4096}}) {
      SCOPED_TRACE(cap);
      auto reference = run(PatchMode::Sequential, cap);
      auto result = run(PatchMode::Optimized, cap);
      EXPECT_EQ(reference.has_value(), cap >= ordered);
      if (reference) {
        ASSERT_TRUE(result);
      } else {
        EXPECT_EQ(reference.error().code, ErrorCode::ResourceLimit);
      }
      ASSERT_EQ(result.has_value(), cap >= fast);
      if (result) {
        EXPECT_EQ(*result, *expected);
      }
    }
    limited.limits.maxBuilderBytes = ordered;
    limited.limits.maxOutputBytes = expected->size();
    comparePatch(schema, input, text, limited);
    --limited.limits.maxOutputBytes;
    comparePatch(schema, input, text, limited);
    limited.limits.maxOutputBytes = 8;
    comparePatch(schema, input, text, limited);
  }
  for (auto text :
       {"patch {delete nums[9]; put a 2}", "patch {delete nums[9]; delete a}",
        "patch {delete nums[9]; delete nums[0]; delete nums[0]}",
        "patch {delete nums[3]; delete nums[3]; delete nums[3]}",
        R"(patch child {delete b; put a "changed"})",
        R"(patch child {put a "x"; delete b})"})
    comparePatch(schema, input, text);
  std::mt19937 random(286);
  // Before adding the missing-child case, the seeded loop across the three APIs
  // recorded 144 successful batches, 144 refusals, 144 child edits,
  // 195 final puts, 159 final deletes, 144 slices and 432 slot reuses.
  auto batch = parse(schema, "patch {put a 7; put b 8; put c 9}");
  ASSERT_TRUE(batch);
  for (int i = 0; i < 48; ++i) {
    SCOPED_TRACE(i);
    const auto index = random() % 3;
    const auto n = std::to_string(10 + random() % 500);
    const auto slot = std::to_string(random() % 4);
    const auto del = "delete nums[" + slot + "]";
    const auto reuse =
        "patch {put nums[0] " + n + "; put nums[1] 4; put nums[2] 7}";
    for (const auto& generated :
         {"patch {put a " + n + "; put b 3; put c 2}",
          "patch child {put a \"" + n + "\"; put b \"stored\"}",
          "patch {" + del + "; put b " + n + "}",
          "patch {put a " + n + "; " + del + "}",
          "patch {" + del + "; " + del + "}", reuse}) {
      comparePatch(schema, input, generated);
    }
    auto putChild = "put a \"" + n + "\"";
    comparePatch(
        schema, input,
        "patch child {"
            + (index % 2 ? putChild + "; delete b" : "delete b; " + putChild)
            + "}");
    // Corrupt the third payload after the second reused the scratch
    // buffer. No private write is allowed to leak into the input.
    auto siblings = parse(schema, reuse);
    ASSERT_TRUE(siblings);
    auto broken =
        ByteBuffer(siblings->bytes().begin(), siblings->bytes().end());
    auto* third = static_cast<const wire::Put*>(wire::GetRequest(broken.data())
                                                    ->operation_as_Patch()
                                                    ->updates()
                                                    ->Get(2))
                      ->payload();
    broken[third->data() - broken.data() + third->size() - 1] = 0;
    auto late = RequestView::fromBytes(broken);
    ASSERT_TRUE(late);
    comparePatch(schema, input, *late, {});
    auto bytes = ByteBuffer(batch->bytes().begin(), batch->bytes().end());
    auto* patch = wire::GetRequest(bytes.data())->operation_as_Patch();
    auto* payload =
        static_cast<const wire::Put*>(patch->updates()->Get(index))->payload();
    bytes[payload->data() - bytes.data() + payload->size() - 1] = 0;
    auto request = RequestView::fromBytes(bytes);
    ASSERT_TRUE(request);
    comparePatch(schema, input, *request, {});
    constexpr std::string_view ops[] = {"put a 2", "delete b", "delete nums[0]",
                                        "put nums[1] 3", "insert nums[1] 5"};
    const bool fail = random() % 2 != 0;
    std::string text = "patch {";
    for (int j = 0; j < 3; ++j) {
      if (j) text += "; ";
      text += fail && j == static_cast<int>(index)
                  ? "delete nums[9]"
                  : ops[random() % std::size(ops)];
    }
    comparePatch(schema, input, text + "}");
  }
}

// The edit builder emits the tag with its payload, but the final copy
// emits it in field order, after pick_a. Normalization hides that layout
// difference. Compare the bytes before any extra copy.
TEST(RequestProperties, PatchStrategiesKeepUnionLayout) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
 table Item { id:int; }
 union Pick { Item }
 table Root { a:int; pick:Pick; pick_a:long; }
 root_type Root;
 )"));
  ASSERT_TRUE(parser.Parse(R"({a:1,pick_type:"Item",pick:{id:7},pick_a:77})"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto source = DocumentView::fromBytes(schema, input);
  ASSERT_TRUE(source);
  for (auto text : {"patch {put a 2}", "patch {delete a}"}) {
    auto request = parse(schema, text);
    ASSERT_TRUE(request);
    auto ordered = fbrequest::detail::editWithMode(*source, request->view(), {},
                                                   PatchMode::Sequential);
    auto actual = edit(*source, request->view());
    ASSERT_TRUE(ordered && actual);
    EXPECT_EQ(*ordered, *actual);
  }
}

TEST(RequestProperties, PatchStrategiesAgreeOnMixedSequences) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Item { k:int (key); x:int; }
    table Child { a:int; b:int; }
    union Pick { Child, Other:Child }
    table Root { a:int; b:int; nums:[int]; items:[Item]; pick:Pick; }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse(R"({a:1,b:2,nums:[0,1,2],items:[{k:1},{k:2}]})"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (auto text :
       {"patch {put a 0; put b 0}", "patch {put nums[0] 2; put nums[1] 1}",
        "patch {delete nums[9]; patch {insert nums[8] 1}}",
        "patch {put items[0].k 3; put a 4}",
        "patch {put pick.Child.a 1; put pick.Other.b 2}"})
    comparePatch(schema, input, text);
  constexpr std::string_view ops[] = {"put a 0",
                                      "put b 2",
                                      "delete a",
                                      "put nums[1] 8",
                                      "insert nums[0] 9",
                                      "delete nums[1]",
                                      "put items[0].k 4",
                                      "patch items[1] {put k 5; put x 0}",
                                      "put pick.Child.a 1",
                                      "put pick.Other.b 0",
                                      "delete pick.Child",
                                      "delete nums[9]",
                                      "patch {put nums[0] 1; put nums[1] 2}",
                                      "insert nums[5] 8"};
  std::mt19937 random(286);
  for (int trial = 0; trial < 100; ++trial) {
    std::string text = "patch {";
    for (int i = 0; i < 6; ++i) {
      if (i) text += "; ";
      text += ops[random() % std::size(ops)];
    }
    comparePatch(schema, input, text + "}",
                 {.useStringPooling = trial % 2 != 0});
  }
}

TEST(RequestProperties, ScopedStringEditsMatchOrderedExecutionAndRollback) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Row { id:int (key); }
    table Child { a:string; b:string; n:int; rows:[Row]; }
    table Root { child:Child; data:[ubyte]; }
    root_type Root;
  )"));
  ASSERT_TRUE(
      parser.Parse(R"({child:{a:"old",rows:[{id:1},{id:2}]},data:[1,2,3]})"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (bool pool : {false, true}) {
    EditOptions options{.useStringPooling = pool};
    options.limits.maxVectorBytes = 0;
    const auto local =
        R"(patch child {put a "x"; delete a; put n 0; put b "x"; put a "x"})";
    const auto ordered =
        R"(patch {put child.a "x"; delete child.a; put child.n 0; put child.b "x"; put child.a "x"})";
    comparePatch(schema, input, local, options);
    auto expected = edit(schema, input, ordered, options);
    ASSERT_TRUE(expected);
    options.limits.maxOutputBytes = expected->size();
    auto result = edit(schema, input, local, options);
    ASSERT_TRUE(result) << toString(result.error());
    EXPECT_EQ(*result, *expected);
    EXPECT_TRUE(get(schema, *result, "child.n")->stored);
    EXPECT_EQ(
        std::get<int64_t>(get(schema, *result, "child.rows[1].id")->value), 2);
    --options.limits.maxOutputBytes;
    EXPECT_EQ(edit(schema, input, local, options).error().code,
              ErrorCode::ResourceLimit);
    auto bad = parse(schema, R"(patch child {delete b; put a "changed"})");
    ASSERT_TRUE(bad);
    for (bool corrupt : {false, true}) {
      auto bytes = ByteBuffer(bad->bytes().begin(), bad->bytes().end());
      const auto* patch = wire::GetRequest(bytes.data())->operation_as_Patch();
      auto* payload =
          static_cast<const wire::Put*>(patch->updates()->Get(1))->payload();
      if (corrupt)
        bytes[payload->data() - bytes.data() + payload->size() - 1] = 0;
      auto request = RequestView::fromBytes(bytes);
      ASSERT_TRUE(request);
      flatbuffers::FlatBufferBuilder dest;
      auto failed = editInto(dest, schema, input, *request, options);
      ASSERT_FALSE(failed);
      EXPECT_EQ(failed.error().code,
                corrupt ? ErrorCode::InvalidValue : ErrorCode::NotStored);
      EXPECT_EQ(failed.error().operations,
                std::vector<size_t>{corrupt ? 1u : 0u});
      EXPECT_EQ(failed.error().path, corrupt ? "a" : "b");
      EXPECT_EQ(dest.GetSize(), 0u);
    }
  }
}

TEST(RequestProperties, StoredSiblingBatchesMatchForcedOrderedExecution) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Child { a:int; b:double; text:string (required); }
    union Choice { Child }
    table Root { child:Child (required); data:[long]; other:string; choice:Choice; }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse(
      R"({child:{a:7,b:2.5,text:"same"}, data:[1,2,3],other:"same"})"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  const auto original = input;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (bool pooling : {false, true}) {
    EditOptions options;
    options.useStringPooling = pooling;
    for (auto [first, second] :
         std::vector<std::pair<std::string, std::string>>{
             {"put child.a 0", "put child.b 1.2345678901234567"},
             {"put data[2] -1", "put data[0] 9223372036854775807"},
             {"put child.a 2", "put child.a 3"},
             {"put data[4] 9", "put data[3] 4"},
             {"delete data[0]", "put data[1] 5"},
             {R"(put choice.Child {text:"same"})", "put choice.Child.a 1"}}) {
      SCOPED_TRACE(first);
      // A nested wrapper around just the second child forces the ordered
      // path while preserving the same final copy and pooling policy.
      auto direct = "patch {" + first + "; " + second + "}";
      auto ordered = "patch {" + first + "; patch {" + second + "}}";
      comparePatch(schema, input, direct, options);
      const auto expected = edit(schema, input, ordered, options);
      ASSERT_TRUE(expected) << expected.error().message;
      expectSame(expected, edit(schema, input, direct, options));
      auto small = options;
      small.limits.maxOutputBytes = expected->size() - 1;
      expectSame(edit(schema, input, ordered, small),
                 edit(schema, input, direct, small));
    }
    options.limits.maxVectorBytes = 1;
    auto nested =
        edit(schema, input, "patch child {put a 0; put b 9.25}", options);
    ASSERT_TRUE(nested);
    EXPECT_TRUE(exists(schema, *nested, "child.a").value());
    EXPECT_EQ(std::get<double>(get(schema, *nested, "child.b").value().value),
              9.25);
    auto limited =
        edit(schema, input, "patch {put data[0] 4; put data[3] 5}", options);
    ASSERT_FALSE(limited);
    EXPECT_EQ(limited.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(limited.error().operations, std::vector<size_t>{1});
    auto missed = edit(
        schema, input,
        "patch {patch child {put a 1; put b 2}; delete data[99]}", options);
    ASSERT_FALSE(missed);
    EXPECT_EQ(missed.error().code, ErrorCode::NotStored);
    EXPECT_EQ(missed.error().operations, std::vector<size_t>{1});
  }
  auto patch =
      parse(schema, "patch {delete data[99]; patch child {put a 1; put b 2}}");
  ASSERT_TRUE(patch);
  auto corrupt = std::move(*patch).release();
  const auto* parent = wire::GetRequest(corrupt.data())->operation_as_Patch();
  const auto* child =
      static_cast<const wire::Patch*>(parent->updates()->Get(1));
  const auto* payload =
      static_cast<const wire::Put*>(child->updates()->Get(1))->payload();
  std::fill_n(corrupt.data() + (payload->data() - corrupt.data()),
              payload->size(), uint8_t{0});
  auto view = RequestView::fromBytes(corrupt);
  ASSERT_TRUE(view);
  auto result = edit(schema, input, *view);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, ErrorCode::InvalidValue);
  EXPECT_FALSE(result.error().position);
  EXPECT_EQ(result.error().operations, (std::vector<size_t>{1, 1}));
  flatbuffers::FlatBufferBuilder dest;
  dest.CreateString("existing");
  const auto before = dest.GetSize();
  EXPECT_EQ(tryApplyRequest(dest, schema,
                            *flatbuffers::GetAnyRoot(input.data()), *view)
                .outcome,
            ApplyOutcome::Refused);
  EXPECT_EQ(dest.GetSize(), before);
  EXPECT_EQ(input, original);
}

TEST(RequestProperties, RepeatedVectorDeletesMatchOrderedExecution) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Root { nums:[long]; other:[long]; a:string; b:string; }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse(R"({nums:[1,2,3,4,5],other:[6,7],a:"x",b:"x"})"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (bool pool : {false, true}) {
    EditOptions options{.useStringPooling = pool};
    options.limits.maxVectorBytes = 0;
    for (auto body :
         {"delete nums[1]; delete nums[1]; delete nums[1]",
          "delete nums[3]; delete nums[3]", "delete other[0]; delete other[0]",
          "delete nums[1]; delete nums[2]", "delete nums[1]; delete other[1]",
          "delete nums[1]; put nums[1] 7"}) {
      SCOPED_TRACE(body);
      auto request = std::string("patch {") + body + "}";
      comparePatch(schema, input, request, options);
      // Also exercise a different scope.
      auto expected = edit(schema, input, "patch {" + request + "}", options);
      ASSERT_TRUE(expected);
      expectSame(expected, edit(schema, input, request, options));
    }
    auto missing =
        edit(schema, input,
             "patch {delete nums[3]; delete nums[3]; delete nums[3]}", options);
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code, ErrorCode::NotStored);
    EXPECT_EQ(missing.error().operations, std::vector<size_t>{2});
    // The slice optimization builds once. Two live 1 KiB builders cannot
    // fit, so the same bytes distinguish the reference path from the fast one.
    auto request = parse(schema, "patch {delete nums[1]; delete nums[1]}");
    auto source = DocumentView::fromBytes(schema, input);
    ASSERT_TRUE(request && source);
    options.limits.maxBuilderBytes = 1536;
    EXPECT_TRUE(edit(*source, request->view(), options));
    auto sequential = fbrequest::detail::editWithMode(
        *source, request->view(), options,
        fbrequest::detail::PatchMode::Sequential);
    ASSERT_FALSE(sequential);
    EXPECT_EQ(sequential.error().code, ErrorCode::ResourceLimit);
    options.limits.maxBuilderBytes = 0;
    auto limited =
        edit(schema, input, "patch {delete nums[1]; delete nums[1]}", options);
    ASSERT_FALSE(limited);
    EXPECT_EQ(limited.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(limited.error().operations, std::vector<size_t>{0});
  }
}

TEST(RequestProperties,
     DirectFinalWriteMatchesNestedScratchAndPreservesFailures) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Child { n:int; text:string; }
    table Root { a:int; nums:[int]; child:Child; text:string (required); }
    root_type Root; file_identifier "TEST";
  )"));
  ASSERT_TRUE(parser.Parse(
      R"({a:1,nums:[1,2,3],child:{n:2,text:"same"},text:"same"})"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (auto body :
       {"put a 0", "delete a", "put a 3; put a 4; put a 5",
        "delete nums[0]; delete nums[0]", "delete nums[1]; put nums[1] 42",
        "patch child {put n 5}; put a 4", "put a 3; put nums[5] 4"}) {
    SCOPED_TRACE(body);
    auto direct = std::string("patch {") + body + "}";
    // A nested list cannot publish directly and always takes the final copy.
    auto nested = "patch {" + direct + "}";
    for (bool pooled : {false, true}) {
      EditOptions options;
      options.useStringPooling = pooled;
      comparePatch(schema, input, direct, options);
      auto expected = edit(schema, input, nested, options);
      ASSERT_TRUE(expected);
      expectSame(expected, edit(schema, input, direct, options));
      options.limits.maxOutputBytes = expected->size();
      expectSame(edit(schema, input, nested, options),
                 edit(schema, input, direct, options));
      --options.limits.maxOutputBytes;
      auto limited = edit(schema, input, direct, options);
      ASSERT_FALSE(limited);
      EXPECT_EQ(limited.error().code, ErrorCode::ResourceLimit);
    }
  }
  const auto unchanged = [&](std::span<const uint8_t> source,
                             std::string_view text, ApplyOutcome outcome) {
    auto request = parse(schema, text);
    ASSERT_TRUE(request);
    flatbuffers::FlatBufferBuilder dest;
    dest.CreateString("sentinel");
    const ByteBuffer before(dest.GetCurrentBufferPointer(),
                            dest.GetCurrentBufferPointer() + dest.GetSize());
    auto applied = tryApplyRequest(
        dest, schema, *flatbuffers::GetAnyRoot(source.data()), request->view());
    EXPECT_EQ(applied.outcome, outcome);
    EXPECT_TRUE(applied.root.IsNull());
    EXPECT_TRUE(std::ranges::equal(
        before, std::span{dest.GetCurrentBufferPointer(), dest.GetSize()}));
  };
  unchanged(input, "patch {delete nums[2]; delete nums[2]}",
            ApplyOutcome::NotStored);
  unchanged(input, "patch {delete nums[9]; put a 2}", ApplyOutcome::NotStored);
  unchanged(input, "patch {put a 2; delete nums[9]}", ApplyOutcome::NotStored);
  unchanged(input, "patch {patch {delete nums[9]}; delete a}",
            ApplyOutcome::NotStored);
  flatbuffers::FlatBufferBuilder extra;
  auto text = extra.CreateString("required");
  const auto start = extra.StartTable();
  extra.AddOffset(10, text);
  extra.AddElement<int32_t>(12, 99);
  extra.Finish(flatbuffers::Offset<flatbuffers::Table>(extra.EndTable(start)));
  std::span<const uint8_t> newer(extra.GetBufferPointer(), extra.GetSize());
  ASSERT_TRUE(verifyBuffer(schema, newer));
  unchanged(newer, "patch {put a 3}", ApplyOutcome::Refused);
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
        ASSERT_TRUE(verifyBuffer(schema, *expected));
        ASSERT_TRUE(verifyBuffer(schema, *patched));
        // The patch executor copies its last intermediate. This can change
        // field layout. Compare the bytes in a common traversal order here
        // and require exact output bytes within each execution route below.
        if (*expected != *patched) {
          auto ordered =
              copyBuffer(schema, *expected, {.useStringPooling = pooling});
          ASSERT_TRUE(ordered);
          auto normalized =
              copyBuffer(schema, *patched, {.useStringPooling = pooling});
          ASSERT_TRUE(normalized);
          EXPECT_EQ(*ordered, *normalized);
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

TEST(RequestProperties, EmbeddedDocumentsUseByteArraysInTableJson) {
  flatbuffers::IDLOptions options;
  options.binary_schema_builtins = true;
  flatbuffers::Parser parser(options);
  ASSERT_TRUE(parser.Parse(R"(
    table Leaf { d:double; }
    table Box { nested:[ubyte] (nested_flatbuffer:"Leaf"); flex:[ubyte] (flexbuffer); }
    union Pick { Box }
    table Root { box:Box; boxes:[Box]; pick:Pick; }
    root_type Root;
  )")) << parser.error_;
  ASSERT_TRUE(parser.Parse("{}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder leaf;
  auto start = leaf.StartTable();
  leaf.AddElement<double>(4, 2.0, 0.0);
  leaf.Finish(flatbuffers::Offset<flatbuffers::Table>(leaf.EndTable(start)));
  std::string nested;
  for (auto byte : leaf.GetBufferSpan()) {
    if (!nested.empty()) nested += ",";
    nested += std::to_string(byte);
  }
  const std::string box = "{nested:[" + nested + "],flex:[1,4,1]}";
  for (std::string path : {"box", "boxes", "pick.Box"}) {
    auto command = [&](std::string value) {
      return "put " + path + " "
             + (path == "boxes" ? "[" + value + "]" : value);
    };
    SCOPED_TRACE(command(box));
    const auto request = parse(schema, command(box));
    ASSERT_TRUE(request) << request.error().message;
    const auto result = edit(schema, input, request->view());
    ASSERT_TRUE(result) << result.error().message;
    flatbuffers::FlatBufferBuilder scratch;
    const auto description = describe(schema, request->view());
    ASSERT_TRUE(description);
    EXPECT_NE(description->value.find("\"nested\":[" + nested + "]"),
              std::string::npos);
    EXPECT_NE(description->value.find("\"flex\":[1,4,1]"), std::string::npos);
    checkRequest(schema, input, {}, result, request, scratch);
    for (auto bad :
         {"{nested:{d:2}}", "{nested:[]}", "{nested:[1,2,3,4]}", "{flex:{a:1}}",
          "{flex:[]}", "{flex:[1,2]}", "{flex:[257,4,1]}"}) {
      SCOPED_TRACE(bad);
      auto rejected = parse(schema, command(bad));
      ASSERT_FALSE(rejected);
      EXPECT_EQ(rejected.error().code, ErrorCode::InvalidValue);
    }
  }
}
}  // namespace
