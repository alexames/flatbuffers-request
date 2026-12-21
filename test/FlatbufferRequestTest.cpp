#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fbrequest/FlatbufferRequest.hpp"
#include "fbrequest/FlatbufferRequest_generated.h"
#include "flatbuffers/flatbuffers.h"
#include "flatbuffers/idl.h"
#include "flatbuffers/reflection.h"
#include "gtest/gtest.h"
#include "src/RequestApply.hpp"
#include "test_schema_generated.h"
#include "testing/FlatbufferMatcher.hpp"

using namespace ::matcher_test;
using namespace fbrequest;
TEST(RequestGrammar, RequiresTokenBoundariesAndRootTable) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; xs:[int]; }"));
  parser.Serialize();
  const auto* schema =
      reflection::GetSchema(parser.builder_.GetBufferPointer());
  ASSERT_EQ(schema->root_table(), nullptr);
  EXPECT_FALSE(parseFlatbufferRequest(schema, "patch {}"));
  EXPECT_FALSE(verifyBuffer(schema, {}));
  flatbuffers::Parser rooted;
  ASSERT_TRUE(rooted.Parse("table Root { x:int; xs:[int]; } root_type Root;"));
  rooted.Serialize();
  schema = reflection::GetSchema(rooted.builder_.GetBufferPointer());
  for (auto text : {"putx 5", "deletex", "put xs[0]5", "patch {putx 1}"})
    EXPECT_FALSE(parseFlatbufferRequest(schema, text)) << text;
  EXPECT_TRUE(parseFlatbufferRequest(schema, "put xs[0] 5"));
  EXPECT_TRUE(parseFlatbufferRequest(schema, "patch {delete x; put x 1}"));
  EXPECT_FALSE(
      parseFlatbufferRequest(schema, std::string_view("put x 1\0x", 9)));
}

TEST(CheckedCopy, RejectsUnknownFieldsWithoutWriting) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (auto field : {4, 6}) {
    flatbuffers::FlatBufferBuilder source;
    auto start = source.StartTable();
    source.AddElement<int32_t>(static_cast<flatbuffers::voffset_t>(field), 3,
                               0);
    source.Finish(
        flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
    std::span<const uint8_t> input(source.GetBufferPointer(), source.GetSize());
    flatbuffers::FlatBufferBuilder target;
    auto root = tryCopyTable(target, schema, input);
    auto bytes = copyBuffer(schema, input);
    if (field == 6) {
      EXPECT_TRUE(root.IsNull());
      EXPECT_FALSE(bytes);
      EXPECT_EQ(target.GetSize(), 0U);
    } else {
      ASSERT_FALSE(root.IsNull());
      finishBuffer(target, schema, root);
      ASSERT_TRUE(bytes);
      EXPECT_TRUE(verifyBuffer(&schema, *bytes));
      EXPECT_EQ(flatbuffers::GetAnyRoot(bytes->data())->GetField<int32_t>(4, 0),
                3);
    }
  }
  EXPECT_FALSE(copyBuffer(schema, {}));
}

TEST(EditLimits, EnforcesTextReplayAndOutputBudgets) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; v:[int]; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder source;
  auto start = source.StartTable();
  source.Finish(
      flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
  std::span<const uint8_t> input(source.GetBufferPointer(), source.GetSize());
  auto req = fbrequest::parse(schema, "patch {put x 1}");
  ASSERT_TRUE(req);
  EditOptions options;
  options.limits.maxOperations = 1;
  EXPECT_FALSE(edit(schema, input, req->view(), options));
  EXPECT_TRUE(edit(schema, input, "put x 1", options));
  options.limits.maxOperations = 2;
  EXPECT_TRUE(edit(schema, input, req->view(), options));
  options.limits.maxPatchDepth = 0;
  EXPECT_FALSE(edit(schema, input, req->view(), options));
  options.limits.maxPathDepth = 1;
  EXPECT_FALSE(edit(schema, input, "put v[1] 3", options));
  options.limits.maxPathDepth = 2;
  options.limits.maxVectorBytes = 8;
  EXPECT_TRUE(edit(schema, input, "put v[1] 3", options));
  EXPECT_FALSE(edit(schema, input, "put v[2] 3", options));
  options.limits.maxOutputBytes = 1;
  EXPECT_FALSE(edit(schema, input, "put x 1", options));
  options.limits.maxRequestBytes = 1;
  EXPECT_FALSE(fbrequest::parse(schema, "put x 1", options.limits));
}
TEST(CheckedEdit, EditsFinishedBuffersAndReusesScratchStorage) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      R"(table Root { x:int; } root_type Root; file_identifier "DEMO";)"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder source;
  auto start = source.StartTable();
  source.Finish(
      flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
  std::span<const uint8_t> input(source.GetBufferPointer(), source.GetSize());
  auto edited = fbrequest::edit(schema, input, "put x 5");
  ASSERT_TRUE(edited);
  EXPECT_TRUE(flatbuffers::BufferHasIdentifier(edited->data(), "DEMO"));
  EXPECT_EQ(flatbuffers::GetAnyRoot(edited->data())->GetField<int32_t>(4, 0),
            5);
  auto request = fbrequest::parse(schema, "delete x");
  ASSERT_TRUE(request);
  flatbuffers::FlatBufferBuilder dest;
  EXPECT_TRUE(editInto(dest, schema, *edited, request->view()));
  auto missing = fbrequest::edit(schema, input, request->view());
  ASSERT_FALSE(missing);
  EXPECT_EQ(missing.error().code, ErrorCode::NotStored);
  EXPECT_EQ(fbrequest::edit(schema, {}, "put x 1").error().code,
            ErrorCode::InvalidSource);
}

TEST(FileIdentifiers, FinishAndCopyUseTheSchemaIdentifier) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      R"(table Demo { x:int; } root_type Demo; file_identifier "DEMO";)"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder builder;
  auto start = builder.StartTable();
  finishBuffer(
      builder, schema,
      flatbuffers::Offset<const flatbuffers::Table*>(builder.EndTable(start)));
  EXPECT_TRUE(
      flatbuffers::BufferHasIdentifier(builder.GetBufferPointer(), "DEMO"));
  flatbuffers::FlatBufferBuilder copy;
  copyTable(copy, &schema, builder.GetBufferPointer(), false);
  EXPECT_TRUE(
      flatbuffers::BufferHasIdentifier(copy.GetBufferPointer(), "DEMO"));
}

struct TestArgs {
  TestArgs(std::string _initial, std::string _request, std::string _final,
           bool /*_debug*/ = false)
      : initial(std::move(_initial)),
        request(std::move(_request)),
        final(std::move(_final)) {}

  std::string initial;
  std::string request;
  std::string final;
};

namespace {
std::ostream& operator<<(std::ostream& out, const TestArgs& args) {
  out << "TestArgs(R\"(" << args.initial << "\"), R\"(" << args.request
      << "\"), R\"(" << args.final << "\"))";
  return out;
}

TEST(RequestStorage, OwnsOrBorrowsVerifiedWireBytes) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto path = fbb.CreateVector(std::vector<uint32_t>{4});
  serialized::FinishRequestBuffer(
      fbb,
      serialized::CreateRequest(fbb, Operation::Delete,
                                serialized::CreateDelete(fbb, path).Union()));
  auto bytes = ByteBuffer(fbb.GetBufferPointer(),
                          fbb.GetBufferPointer() + fbb.GetSize());
  auto borrowed = RequestView::fromBytes(bytes);
  ASSERT_TRUE(borrowed);
  EXPECT_EQ(borrowed->bytes().data(), bytes.data());
  auto owned = fbrequest::Request::fromBytes(bytes);
  ASSERT_TRUE(owned);
  EXPECT_NE(owned->bytes().data(), bytes.data());
  EXPECT_EQ(owned->operation(), Operation::Delete);
  EXPECT_EQ(owned->serialized().operation_as_Delete()->offsets()->Get(0), 4U);
  bytes.resize(3);
  EXPECT_FALSE(RequestView::fromBytes(bytes));
  EXPECT_FALSE(fbrequest::Request::fromBytes(bytes));
}

// Whether `request`, a serialized Request, passes the generated Request
// verifier, which `tryApplyRequest` takes as its precondition.
bool verifiesAsRequest(const ByteBuffer& request) {
  auto verifier = flatbuffers::Verifier(request.data(), request.size());
  return serialized::VerifyRequestBuffer(verifier);
}

// Applies `request` to `source` and finishes `fbb` with the result, failing
// the test unless the apply is Applied. Where it is not, `fbb` is finished
// with a copy of `source`, so a caller reading fields reads a whole buffer.
void finishApplied(flatbuffers::FlatBufferBuilder& fbb,
                   const reflection::Schema* schema,
                   const flatbuffers::Table* source,
                   const serialized::Request* request) {
  const auto result = tryApplyRequest(fbb, schema, source, request);
  EXPECT_EQ(result.outcome, ApplyOutcome::Applied);
  if (result.outcome == ApplyOutcome::Applied) {
    fbb.Finish(result.root);
    return;
  }
  fbb.Finish(flatbuffers::CopyTable(fbb, *schema, *schema->root_table(),
                                    *source, false));
}
}  // namespace

namespace fbrequest {
void PrintTo(ApplyOutcome outcome, std::ostream* out) {
  switch (outcome) {
    case ApplyOutcome::Applied:
      *out << "Applied";
      return;
    case ApplyOutcome::NotStored:
      *out << "NotStored";
      return;
    case ApplyOutcome::Refused:
      *out << "Refused";
      return;
  }
  *out << static_cast<int>(outcome);
}
}  // namespace fbrequest

class RequestTestBase : public ::testing::TestWithParam<TestArgs> {
 protected:
  RequestTestBase()
      : schema_((flatbuffers::LoadFile("test_schema.bfbs", true, &bfbs_),
                 reflection::GetSchema(bfbs_.data()))),
        emptyBuffer_((parser_.Deserialize(schema_),
                      parser_.builder_.Finish(
                          matcher_test::CreateTestSchema(parser_.builder_)),
                      parser_.builder_.Release())),
        defaultTestSchema_(GetTestSchema(emptyBuffer_.data())) {}

  void SetUp() override { parser_.builder_.Reset(); }

  flatbuffers::DetachedBuffer applyRequestStr(const char* requestStr) {
    auto& builder = parser_.builder_;
    auto request = parseFlatbufferRequest(schema_, requestStr);
    if (not request.has_value()) {
      ADD_FAILURE() << "Failed to parse request: " << requestStr;
      copyTable(builder, schema_, emptyBuffer_.data(), false);
      return builder.Release();
    }
    EXPECT_TRUE(verifiesAsRequest(*request)) << requestStr;

    finishApplied(builder, schema_,
                  flatbuffers::GetAnyRoot(emptyBuffer_.data()),
                  flatbuffers::GetRoot<serialized::Request>(request->data()));

    auto verifier =
        flatbuffers::Verifier(builder.GetBufferPointer(), builder.GetSize());
    assert(matcher_test::VerifyTestSchemaBuffer(verifier));

    return builder.Release();
  }

  std::vector<uint8_t> GetBuffer(const std::string& json) {
    std::vector<uint8_t> result;

    flatbuffers::Parser parser;
    if (!parser.Deserialize(schema_)) {
      std::cout << "Error Deserialize";
      return result;
    }

    if (!parser.Parse(json.c_str())) {
      std::cout << "Error parsing JSON " << parser.error_;
      return result;
    }

    auto buffer = parser.builder_.Release();
    result.resize(buffer.size());
    std::memcpy(result.data(), buffer.data(), buffer.size());

    return result;
  }

  flatbuffers::Parser parser_;
  std::string bfbs_;
  const reflection::Schema* schema_;

  flatbuffers::DetachedBuffer emptyBuffer_;
  const TestSchema* defaultTestSchema_{nullptr};
};

class UpdateTableTest : public RequestTestBase {};
class DeleteTableTest : public RequestTestBase {};
class PatchTableTest : public RequestTestBase {};

// clang-format off
INSTANTIATE_TEST_SUITE_P(
    UpdateTableTest, UpdateTableTest,
    ::testing::Values(
        // Set scalars on empty table.
        TestArgs(R"({})", "put i8   99", R"({"i8":   99})"),
        TestArgs(R"({})", "put ui8  99", R"({"ui8":  99})"),
        TestArgs(R"({})", "put i16  99", R"({"i16":  99})"),
        TestArgs(R"({})", "put ui16 99", R"({"ui16": 99})"),
        TestArgs(R"({})", "put i32  99", R"({"i32":  99})"),
        TestArgs(R"({})", "put ui32 99", R"({"ui32": 99})"),
        TestArgs(R"({})", "put i64  99", R"({"i64":  99})"),
        TestArgs(R"({})", "put ui64 99", R"({"ui64": 99})"),
        TestArgs(R"({})", "put f32  99", R"({"f32":  99.0})"),
        TestArgs(R"({})", "put f64  99", R"({"f64":  99.0})"),

        // Set scalar on a table containing another value.
        TestArgs(R"({"i32":   10})", "put i8   99", R"({"i8":   99, "i32": 10})"),
        TestArgs(R"({"i32":   10})", "put ui8  99", R"({"ui8":  99, "i32": 10})"),
        TestArgs(R"({"i32":   10})", "put i16  99", R"({"i16":  99, "i32": 10})"),
        TestArgs(R"({"i32":   10})", "put ui16 99", R"({"ui16": 99, "i32": 10})"),
        TestArgs(R"({"i64":   10})", "put i32  99", R"({"i32":  99, "i64": 10})"),
        TestArgs(R"({"i32":   10})", "put ui32 99", R"({"ui32": 99, "i32": 10})"),
        TestArgs(R"({"i32":   10})", "put i64  99", R"({"i64":  99, "i32": 10})"),
        TestArgs(R"({"i32":   10})", "put ui64 99", R"({"ui64": 99, "i32": 10})"),
        TestArgs(R"({"i32":   10})", "put f32  99", R"({"f32":  99.0, "i32": 10})"),
        TestArgs(R"({"i32":   10})", "put f64  99", R"({"f64":  99.0, "i32": 10})"),
        
        // Set a scalar on a table where it is already set.
        TestArgs(R"({"i8":    10})", "put i8   99", R"({"i8":   99})"),
        TestArgs(R"({"ui8":   10})", "put ui8  99", R"({"ui8":  99})"),
        TestArgs(R"({"i16":   10})", "put i16  99", R"({"i16":  99})"),
        TestArgs(R"({"ui16":  10})", "put ui16 99", R"({"ui16": 99})"),
        TestArgs(R"({"i32":   10})", "put i32  99", R"({"i32":  99})"),
        TestArgs(R"({"ui32":  10})", "put ui32 99", R"({"ui32": 99})"),
        TestArgs(R"({"i64":   10})", "put i64  99", R"({"i64":  99})"),
        TestArgs(R"({"ui64":  10})", "put ui64 99", R"({"ui64": 99})"),
        TestArgs(R"({"f32": 10.0})", "put f32  99", R"({"f32":  99.0})"),
        TestArgs(R"({"f64": 10.0})", "put f64  99", R"({"f64":  99.0})"),

        // Set a scalar on a subobject.
        TestArgs(R"({})", "put object.i8   99", R"({"object": {"i8":   99}})"),
        TestArgs(R"({})", "put object.ui8  99", R"({"object": {"ui8":  99}})"),
        TestArgs(R"({})", "put object.i16  99", R"({"object": {"i16":  99}})"),
        TestArgs(R"({})", "put object.ui16 99", R"({"object": {"ui16": 99}})"),
        TestArgs(R"({})", "put object.i32  99", R"({"object": {"i32":  99}})"),
        TestArgs(R"({})", "put object.ui32 99", R"({"object": {"ui32": 99}})"),
        TestArgs(R"({})", "put object.i64  99", R"({"object": {"i64":  99}})"),
        TestArgs(R"({})", "put object.ui64 99", R"({"object": {"ui64": 99}})"),
        TestArgs(R"({})", "put object.f32  99", R"({"object": {"f32":  99}})"),
        TestArgs(R"({})", "put object.f64  99", R"({"object": {"f64":  99}})"),

        TestArgs(R"({})", "put object.object.i8   99", R"({"object": {"object": {"i8":   99}}})"),
        TestArgs(R"({})", "put object.object.ui8  99", R"({"object": {"object": {"ui8":  99}}})"),
        TestArgs(R"({})", "put object.object.i16  99", R"({"object": {"object": {"i16":  99}}})"),
        TestArgs(R"({})", "put object.object.ui16 99", R"({"object": {"object": {"ui16": 99}}})"),
        TestArgs(R"({})", "put object.object.i32  99", R"({"object": {"object": {"i32":  99}}})"),
        TestArgs(R"({})", "put object.object.ui32 99", R"({"object": {"object": {"ui32": 99}}})"),
        TestArgs(R"({})", "put object.object.i64  99", R"({"object": {"object": {"i64":  99}}})"),
        TestArgs(R"({})", "put object.object.ui64 99", R"({"object": {"object": {"ui64": 99}}})"),
        TestArgs(R"({})", "put object.object.f32  99", R"({"object": {"object": {"f32":  99}}})"),
        TestArgs(R"({})", "put object.object.f64  99", R"({"object": {"object": {"f64":  99}}})"),

        // Set a scalar on a subobject with other scalar value.
        TestArgs(R"({"object": {"i32": 10}})", "put object.i8   99", R"({"object":{"i8":   99,   "i32": 10}})"),
        TestArgs(R"({"object": {"i32": 10}})", "put object.ui8  99", R"({"object":{"ui8":  99,   "i32": 10}})"),
        TestArgs(R"({"object": {"i32": 10}})", "put object.i16  99", R"({"object":{"i16":  99,   "i32": 10}})"),
        TestArgs(R"({"object": {"i32": 10}})", "put object.ui16 99", R"({"object":{"ui16": 99,   "i32": 10}})"),
        TestArgs(R"({"object": {"i64": 10}})", "put object.i32  99", R"({"object":{"i32":  99,   "i64": 10}})"),
        TestArgs(R"({"object": {"i32": 10}})", "put object.ui32 99", R"({"object":{"ui32": 99,   "i32": 10}})"),
        TestArgs(R"({"object": {"i32": 10}})", "put object.i64  99", R"({"object":{"i64":  99,   "i32": 10}})"),
        TestArgs(R"({"object": {"i32": 10}})", "put object.ui64 99", R"({"object":{"ui64": 99,   "i32": 10}})"),
        TestArgs(R"({"object": {"i32": 10}})", "put object.f32  99", R"({"object":{"f32":  99.0, "i32": 10}})"),
        TestArgs(R"({"object": {"i32": 10}})", "put object.f64  99", R"({"object":{"f64":  99.0, "i32": 10}})"),

        // Set a scalar on a subobject union.
        TestArgs(R"({})", "put number.Integer.value 99",       R"({"number_type": "Integer", "number": {"value": 99}})"),
        TestArgs(R"({})", "put number.FloatingPoint.value 99", R"({"number_type": "FloatingPoint", "number": {"value": 99.0}})"),

        // A put into a STORED union member keeps the member's other fields.
        // The member's fields have to be copied out of the member, not out of
        // the table holding the union.
        TestArgs(R"({"number_type": "Fraction", "number": {"numerator": 3, "denominator": 4}})",
                 "put number.Fraction.numerator 9",
                 R"({"number_type": "Fraction", "number": {"numerator": 9, "denominator": 4}})"),
        TestArgs(R"({"number_type": "Fraction", "number": {"numerator": 3, "denominator": 4}})",
                 "put number.Fraction.denominator 9",
                 R"({"number_type": "Fraction", "number": {"numerator": 3, "denominator": 9}})"),

        // Switching member carries nothing across: the stored member is a
        // source only while it is the member being written.
        TestArgs(R"({"number_type": "Fraction", "number": {"numerator": 3, "denominator": 4}})",
                 "put number.Integer.value 7",
                 R"({"number_type": "Integer", "number": {"value": 7}})"),

        // Put non-scalar object on an empty table.
        TestArgs(R"({})", R"(put string "hello")",               R"({"string": "hello"})"),
        TestArgs(R"({})", R"(put object {"i32": 99})",           R"({"object": {"i32": 99}})"),
        TestArgs(R"({})", R"(put number.Integer {"value": 99})", R"({"number_type": "Integer", "number": {"value": 99}})"),

        // Put a non-scalar object on a root table containing that value.
        TestArgs(R"({"string": "goodbye"})",                               R"(put string "hello")",                       R"({"string": "hello"})"),
        TestArgs(R"({"object": {"i8": 99}})",                              R"(put object {"i32": 99})",                   R"({"object": {"i32": 99}})"),
        TestArgs(R"({"number_type": "Integer", "number": {"value": 10}})", R"(put number.Integer {"value": 99})",         R"({"number_type": "Integer", "number": {"value": 99}})"),
        TestArgs(R"({"number_type": "Integer", "number": {"value": 10}})", R"(put number.FloatingPoint {"value": 99.0})", R"({"number_type": "FloatingPoint", "number": {"value": 99.0}})"),

        // Put a non-scalar object on a root table containing other values.
        TestArgs(R"({"string": "goodbye", object: {"i8": 99}, "number_type": "Integer", "number": {"value": 10}})", R"(put string                     "hello")", R"({"string": "hello",   object: {"i8":  99}, "number_type": "Integer",       "number": {"value":   10}})"),
        TestArgs(R"({"string": "goodbye", object: {"i8": 99}, "number_type": "Integer", "number": {"value": 10}})", R"(put object                 {"i32": 99})", R"({"string": "goodbye", object: {"i32": 99}, "number_type": "Integer",       "number": {"value":   10}})"),
        TestArgs(R"({"string": "goodbye", object: {"i8": 99}, "number_type": "Integer", "number": {"value": 10}})", R"(put number.Integer       {"value": 99})", R"({"string": "goodbye", object: {"i8":  99}, "number_type": "Integer",       "number": {"value":   99}})"),
        TestArgs(R"({"string": "goodbye", object: {"i8": 99}, "number_type": "Integer", "number": {"value": 10}})", R"(put number.FloatingPoint {"value": 99})", R"({"string": "goodbye", object: {"i8":  99}, "number_type": "FloatingPoint", "number": {"value": 99.0}})"),

        // Vectors
        TestArgs(R"({                       })", R"(put i32_vector [99])",     R"({"i32_vector": [99]})"),
        TestArgs(R"({"i32_vector":        []})", R"(put i32_vector [99])",     R"({"i32_vector": [99]})"),
        TestArgs(R"({"i32_vector":      [10]})", R"(put i32_vector [99])",     R"({"i32_vector": [99]})"),
        TestArgs(R"({                       })", R"(put i32_vector [99, 99])", R"({"i32_vector": [99, 99]})"),
        TestArgs(R"({"i32_vector":        []})", R"(put i32_vector [99, 99])", R"({"i32_vector": [99, 99]})"),
        TestArgs(R"({"i32_vector":      [10]})", R"(put i32_vector [99, 99])", R"({"i32_vector": [99, 99]})"),
        TestArgs(R"({"i32_vector": [1,2,3,4]})", R"(put i32_vector [99, 99])", R"({"i32_vector": [99, 99]})"),

        TestArgs(R"({                                  })", R"(put string_vector ["z"])",      R"({"string_vector": ["z"]})"),
        TestArgs(R"({"string_vector":                []})", R"(put string_vector ["z"])",      R"({"string_vector": ["z"]})"),
        TestArgs(R"({"string_vector":             ["a"]})", R"(put string_vector ["z"])",      R"({"string_vector": ["z"]})"),
        TestArgs(R"({                                  })", R"(put string_vector ["z", "z"])", R"({"string_vector": ["z", "z"]})"),
        TestArgs(R"({"string_vector":                []})", R"(put string_vector ["z", "z"])", R"({"string_vector": ["z", "z"]})"),
        TestArgs(R"({"string_vector":             ["a"]})", R"(put string_vector ["z", "z"])", R"({"string_vector": ["z", "z"]})"),
        TestArgs(R"({"string_vector": ["a","b","c","d"]})", R"(put string_vector ["z", "z"])", R"({"string_vector": ["z", "z"]})"),

        TestArgs(R"({                                                      })", R"(put object_vector [{"i8":9}])",           R"({"object_vector": [{"i8":9}]})"),
        TestArgs(R"({"object_vector":                                    []})", R"(put object_vector [{"i8":9}])",           R"({"object_vector": [{"i8":9}]})"),
        TestArgs(R"({"object_vector":                                    []})", R"(put i32 99)",                             R"({"i32": 99, "object_vector": []})"),
        TestArgs(R"({"object_vector":                            [{"i8":1}]})", R"(put object_vector [{"i8":9}])",           R"({"object_vector": [{"i8":9}]})"),
        TestArgs(R"({                                                      })", R"(put object_vector [{"i8":9}, {"i8":9}])", R"({"object_vector": [{"i8":9}, {"i8":9}]})"),
        TestArgs(R"({"object_vector":                                    []})", R"(put object_vector [{"i8":9}, {"i8":9}])", R"({"object_vector": [{"i8":9}, {"i8":9}]})"),
        TestArgs(R"({"object_vector":                            [{"i8":1}]})", R"(put object_vector [{"i8":9}, {"i8":9}])", R"({"object_vector": [{"i8":9}, {"i8":9}]})"),
        TestArgs(R"({"object_vector": [{"i8":1},{"i8":1},{"i8":1},{"i8":1}]})", R"(put object_vector [{"i8":9}, {"i8":9}])", R"({"object_vector": [{"i8":9}, {"i8":9}]})"),

        // Payloads holding 8-byte scalars. A payload, or a table nested in one as a
        // flexbuffer blob, is carried at whatever alignment its container gives it,
        // which an 8-byte (or, for a blob, a 4-byte) read in place can misalign.
        TestArgs(R"({})", R"(put object_vector [{"i64": 9223372036854775807}, {"i8": 1, "f64": 0.1}, {"ui64": 18446744073709551615}])", R"({"object_vector": [{"i64": 9223372036854775807}, {"i8": 1, "f64": 0.1}, {"ui64": 18446744073709551615}]})"),
        TestArgs(R"({})", R"(put object {"i64": 9223372036854775807, "f64": 0.1})", R"({"object": {"i64": 9223372036854775807, "f64": 0.1}})"),
        TestArgs(R"({})", "put i64 9223372036854775807", R"({"i64": 9223372036854775807})"),
        TestArgs(R"({})", "put f64 0.1",                 R"({"f64": 0.1})"),
        TestArgs(R"({})", "put i64_vector [9223372036854775807, -9223372036854775808]", R"({"i64_vector": [9223372036854775807, -9223372036854775808]})"),

        TestArgs(R"({                  })", R"(put i32_vector[0] 99)", R"({"i32_vector": [99]})"),
        TestArgs(R"({"i32_vector":   []})", R"(put i32_vector[0] 99)", R"({"i32_vector": [99]})"),
        TestArgs(R"({"i32_vector": [10]})", R"(put i32_vector[0] 99)", R"({"i32_vector": [99]})"),
        TestArgs(R"({                  })", R"(put i32_vector[1] 99)", R"({"i32_vector": [0, 99]})"),
        TestArgs(R"({"i32_vector":   []})", R"(put i32_vector[1] 99)", R"({"i32_vector": [0, 99]})"),
        TestArgs(R"({"i32_vector": [10]})", R"(put i32_vector[1] 99)", R"({"i32_vector": [10, 99]})"),
        TestArgs(R"({"i32_vector": [10]})", R"(put i32_vector[2] 99)", R"({"i32_vector": [10, 0, 99]})"),
      
        TestArgs(R"({"i32_vector": [1,2,3,4]})", R"(put i32_vector[0] 9)", R"({"i32_vector": [9,2,3,4]})"),
        TestArgs(R"({"i32_vector": [1,2,3,4]})", R"(put i32_vector[1] 9)", R"({"i32_vector": [1,9,3,4]})"),
        TestArgs(R"({"i32_vector": [1,2,3,4]})", R"(put i32_vector[2] 9)", R"({"i32_vector": [1,2,9,4]})"),
        TestArgs(R"({"i32_vector": [1,2,3,4]})", R"(put i32_vector[3] 9)", R"({"i32_vector": [1,2,3,9]})"),
        TestArgs(R"({"i32_vector": [1,2,3,4]})", R"(put i32_vector[4] 9)", R"({"i32_vector": [1,2,3,4,9]})"),
        TestArgs(R"({"i32_vector": [1,2,3,4]})", R"(put i32_vector[5] 9)", R"({"i32_vector": [1,2,3,4,0,9]})"),
        TestArgs(R"({"i32_vector": [1,2,3,4]})", R"(put i32_vector[6] 9)", R"({"i32_vector": [1,2,3,4,0,0,9]})"),
      
        TestArgs(R"({"i8_vector": [1,2,3,4]})", R"(put i8_vector[0] 9)", R"({"i8_vector": [9,2,3,4]})"),
        TestArgs(R"({"i8_vector": [1,2,3,4]})", R"(put i8_vector[1] 9)", R"({"i8_vector": [1,9,3,4]})"),
        TestArgs(R"({"i8_vector": [1,2,3,4]})", R"(put i8_vector[2] 9)", R"({"i8_vector": [1,2,9,4]})"),
        TestArgs(R"({"i8_vector": [1,2,3,4]})", R"(put i8_vector[3] 9)", R"({"i8_vector": [1,2,3,9]})"),
        TestArgs(R"({"i8_vector": [1,2,3,4]})", R"(put i8_vector[4] 9)", R"({"i8_vector": [1,2,3,4,9]})"),
        TestArgs(R"({"i8_vector": [1,2,3,4]})", R"(put i8_vector[5] 9)", R"({"i8_vector": [1,2,3,4,0,9]})"),
        TestArgs(R"({"i8_vector": [1,2,3,4]})", R"(put i8_vector[6] 9)", R"({"i8_vector": [1,2,3,4,0,0,9]})"),

        TestArgs(R"({"string_vector": ["a","b","c","d"]})", R"(put string_vector[0] "z")", R"({"string_vector": ["z","b","c","d"]})"),
        TestArgs(R"({"string_vector": ["a","b","c","d"]})", R"(put string_vector[1] "z")", R"({"string_vector": ["a","z","c","d"]})"),
        TestArgs(R"({"string_vector": ["a","b","c","d"]})", R"(put string_vector[2] "z")", R"({"string_vector": ["a","b","z","d"]})"),
        TestArgs(R"({"string_vector": ["a","b","c","d"]})", R"(put string_vector[3] "z")", R"({"string_vector": ["a","b","c","z"]})"),
        TestArgs(R"({"string_vector": ["a","b","c","d"]})", R"(put string_vector[4] "z")", R"({"string_vector": ["a","b","c","d","z"]})"),
        TestArgs(R"({"string_vector": ["a","b","c","d"]})", R"(put string_vector[5] "z")", R"({"string_vector": ["a","b","c","d","","z"]})"),
        TestArgs(R"({"string_vector": ["a","b","c","d"]})", R"(put string_vector[6] "z")", R"({"string_vector": ["a","b","c","d","","","z"]})"),

        TestArgs(R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4}]})", R"(put object_vector[0] {"i8":9})", R"({"object_vector": [{"i8":9},{"i8":2},{"i8":3},{"i8":4}]})"),
        TestArgs(R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4}]})", R"(put object_vector[1] {"i8":9})", R"({"object_vector": [{"i8":1},{"i8":9},{"i8":3},{"i8":4}]})"),
        TestArgs(R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4}]})", R"(put object_vector[2] {"i8":9})", R"({"object_vector": [{"i8":1},{"i8":2},{"i8":9},{"i8":4}]})"),
        TestArgs(R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4}]})", R"(put object_vector[3] {"i8":9})", R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":9}]})"),
        TestArgs(R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4}]})", R"(put object_vector[4] {"i8":9})", R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4},{"i8":9}]})"),
        TestArgs(R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4}]})", R"(put object_vector[5] {"i8":9})", R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4},{},{"i8":9}]})"),
        TestArgs(R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4}]})", R"(put object_vector[6] {"i8":9})", R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3},{"i8":4},{},{},{"i8":9}]})"),

        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[0].Integer {"value":9})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"],                                  "number_vector": [{"value":9},{"value":2},{"value":3},{"value":4}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[1].Integer {"value":9})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"],                                  "number_vector": [{"value":1},{"value":9},{"value":3},{"value":4}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[2].Integer {"value":9})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"],                                  "number_vector": [{"value":1},{"value":2},{"value":9},{"value":4}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[3].Integer {"value":9})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"],                                  "number_vector": [{"value":1},{"value":2},{"value":3},{"value":9}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[4].Integer {"value":9})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer", "Integer"],                       "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4},{"value":9}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[5].Integer {"value":9})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer", "Integer", "Integer"],            "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4},{},{"value":9}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[6].Integer {"value":9})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4},{},{},{"value":9}]})"),

        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[0].FloatingPoint {"value":9.0})", R"({"number_vector_type": ["FloatingPoint", "Integer", "Integer", "Integer"],                                  "number_vector": [{"value":9},{"value":2},{"value":3},{"value":4}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[1].FloatingPoint {"value":9.0})", R"({"number_vector_type": ["Integer", "FloatingPoint", "Integer", "Integer"],                                  "number_vector": [{"value":1},{"value":9},{"value":3},{"value":4}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[2].FloatingPoint {"value":9.0})", R"({"number_vector_type": ["Integer", "Integer", "FloatingPoint", "Integer"],                                  "number_vector": [{"value":1},{"value":2},{"value":9},{"value":4}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[3].FloatingPoint {"value":9.0})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "FloatingPoint"],                                  "number_vector": [{"value":1},{"value":2},{"value":3},{"value":9}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[4].FloatingPoint {"value":9.0})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer", "FloatingPoint"],                       "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4},{"value":9}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[5].FloatingPoint {"value":9.0})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer", "Integer", "FloatingPoint"],            "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4},{},{"value":9}]})"),
        TestArgs(R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4}]})", R"(put number_vector[6].FloatingPoint {"value":9.0})", R"({"number_vector_type": ["Integer", "Integer", "Integer", "Integer", "Integer", "Integer", "FloatingPoint"], "number_vector": [{"value":1},{"value":2},{"value":3},{"value":4},{},{},{"value":9}]})"),

        // An element of a vector the buffer does not store creates the
        // vector, padded the way a stored vector grows past its end: empty
        // strings, empty tables, and the first member for a union.
        TestArgs(R"({"i32": 1})", R"(put string_vector[0] "z")",            R"({"i32": 1, "string_vector": ["z"]})"),
        TestArgs(R"({"i32": 1})", R"(put string_vector[2] "z")",            R"({"i32": 1, "string_vector": ["", "", "z"]})"),
        TestArgs(R"({"i32": 1})", R"(put object_vector[0] {"i8":9})",       R"({"i32": 1, "object_vector": [{"i8":9}]})"),
        TestArgs(R"({"i32": 1})", R"(put object_vector[1].i8 9)",           R"({"i32": 1, "object_vector": [{}, {"i8":9}]})"),
        TestArgs(R"({"i32": 1})", R"(put number_vector[0].Integer {"value":9})", R"({"i32": 1, "number_vector_type": ["Integer"], "number_vector": [{"value":9}]})"),
        TestArgs(R"({"i32": 1})", R"(put number_vector[1].FloatingPoint.value 9)", R"({"i32": 1, "number_vector_type": ["Integer", "FloatingPoint"], "number_vector": [{}, {"value":9.0}]})"),

        // The same, inside a table the buffer does not store either.
        TestArgs(R"({"i32": 1})", R"(put object.i32_vector[1] 9)",          R"({"i32": 1, "object": {"i32_vector": [0, 9]}})"),
        TestArgs(R"({"i32": 1})", R"(put object.color_vector[0] 4)",        R"({"i32": 1, "object": {"color_vector": ["Green"]}})"),
        TestArgs(R"({"i32": 1})", R"(put object.string_vector[1] "z")",     R"({"i32": 1, "object": {"string_vector": ["", "z"]}})"),
        TestArgs(R"({"i32": 1})", R"(put object.object_vector[0].i8 9)",    R"({"i32": 1, "object": {"object_vector": [{"i8":9}]}})"),
        TestArgs(R"({"i32": 1})", R"(put object.number_vector[0].Integer.value 9)", R"({"i32": 1, "object": {"number_vector_type": ["Integer"], "number_vector": [{"value":9}]}})"),
        TestArgs(R"({"i32": 1})", R"(put object.object.object_vector[1] {"i8":9})", R"({"i32": 1, "object": {"object": {"object_vector": [{}, {"i8":9}]}}})"),

        // Switching an element's member carries nothing across, as for a
        // single union.
        TestArgs(R"({"number_vector_type": ["Integer"], "number_vector": [{"value":1}]})", R"(put number_vector[0].Fraction.denominator 5)", R"({"number_vector_type": ["Fraction"], "number_vector": [{"denominator":5}]})")
        ));
// clang-format on

TEST_P(UpdateTableTest, PutScalarInRoot) {
  const auto& args = GetParam();
  flatbuffers::FlatBufferBuilder fbb;
  auto request = parseFlatbufferRequest(schema_, args.request);
  ASSERT_TRUE(request.has_value()) << true << args.initial << '\n'
                                   << args.request << '\n'
                                   << args.final;
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_TRUE(verifiesAsRequest(*request)) << args.request;

  auto startingValue =
      flatbuffers::TypedBuffer(schema_, GetBuffer(args.initial));
  finishApplied(fbb, schema_,
                flatbuffers::GetAnyRoot(startingValue.buffer().data()),
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
                flatbuffers::GetRoot<serialized::Request>(request->data()));
  auto updated = fbb.Release();
  auto expected = GetBuffer(args.final);

  EXPECT_FLATBUFFERS_EQ(schema_, updated, expected)
      << true << args.initial << '\n'
      << args.request << '\n'
      << args.final;
}

INSTANTIATE_TEST_SUITE_P(
    DeleteTableTest, DeleteTableTest,
    ::testing::Values(
        // clang-format off
        // Delete a scalar, leaving the others.
        TestArgs(R"({"i8": 5, "i32": 10})", "delete i8",  R"({"i32": 10})"),
        TestArgs(R"({"i32": 10, "i8": 5})", "delete i32", R"({"i8": 5})"),
        TestArgs(R"({"f32": 1.5, "i32": 3})", "delete f32", R"({"i32": 3})"),
        // Delete the only field -> empty table.
        TestArgs(R"({"i8": 5})", "delete i8", R"({})"),
        // Delete a string.
        TestArgs(R"({"string": "hi", "i32": 1})", "delete string", R"({"i32": 1})"),
        // Delete a scalar inside a subobject.
        TestArgs(R"({"object": {"i8": 5, "i32": 10}})", "delete object.i8", R"({"object": {"i32": 10}})"),
        TestArgs(R"({"object": {"i8": 5}})",           "delete object.i8", R"({"object": {}})"),
        TestArgs(R"({"object": {"object": {"i8": 5, "i32": 3}}})", "delete object.object.i8", R"({"object": {"object": {"i32": 3}}})"),
        // Delete a whole subobject.
        TestArgs(R"({"object": {"i8": 5}, "i32": 1})", "delete object", R"({"i32": 1})"),
        // Delete a whole scalar vector.
        TestArgs(R"({"i32_vector": [1,2,3], "i32": 1})", "delete i32_vector", R"({"i32": 1})"),
        // Delete a scalar vector element.
        TestArgs(R"({"i32_vector": [1,2,3]})", "delete i32_vector[0]", R"({"i32_vector": [2,3]})"),
        TestArgs(R"({"i32_vector": [1,2,3]})", "delete i32_vector[1]", R"({"i32_vector": [1,3]})"),
        TestArgs(R"({"i32_vector": [1,2,3]})", "delete i32_vector[2]", R"({"i32_vector": [1,2]})"),
        TestArgs(R"({"i32_vector": [5]})",     "delete i32_vector[0]", R"({"i32_vector": []})"),
        TestArgs(R"({"i8_vector": [1,2,3,4]})", "delete i8_vector[2]",  R"({"i8_vector": [1,2,4]})"),
        // Delete a string vector element.
        TestArgs(R"({"string_vector": ["a","b","c"]})", "delete string_vector[1]", R"({"string_vector": ["a","c"]})"),
        // Delete an object vector element, and a field inside one.
        TestArgs(R"({"object_vector": [{"i8":1},{"i8":2},{"i8":3}]})", "delete object_vector[1]",    R"({"object_vector": [{"i8":1},{"i8":3}]})"),
        TestArgs(R"({"object_vector": [{"i8":1,"i32":9},{"i8":2}]})",  "delete object_vector[0].i8", R"({"object_vector": [{"i32":9},{"i8":2}]})"),
        // Delete a union field (drops both the union and its type).
        TestArgs(R"({"number_type": "Integer", "number": {"value": 5}, "i32": 1})", "delete number.Integer", R"({"i32": 1})"),
        // Delete a field inside a union member (union stays).
        TestArgs(R"({"number_type": "Integer", "number": {"value": 5}})", "delete number.Integer.value", R"({"number_type": "Integer", "number": {}})"),
        // A union survives when a sibling field is deleted.
        TestArgs(R"({"number_type": "Integer", "number": {"value": 5}, "i32": 10})", "delete i32", R"({"number_type": "Integer", "number": {"value": 5}})"),
        // A union vector survives when a sibling field is deleted, and can be
        // deleted whole (dropping its parallel type vector).
        TestArgs(R"({"number_vector_type": ["Integer","Integer"], "number_vector": [{"value":1},{"value":2}], "i32": 5})", "delete i32",            R"({"number_vector_type": ["Integer","Integer"], "number_vector": [{"value":1},{"value":2}]})"),
        TestArgs(R"({"number_vector_type": ["Integer","Integer"], "number_vector": [{"value":1},{"value":2}], "i32": 5})", "delete number_vector", R"({"i32": 5})"),
        // (The comparator compares a struct's presence but not its contents,
        // so struct-vector deletes are exercised in StructDeleteTest below.)
        // Delete a whole union-vector element (drops both parallel vectors).
        TestArgs(R"({"number_vector_type": ["Integer","Integer","Integer"], "number_vector": [{"value":1},{"value":2},{"value":3}]})", "delete number_vector[1].Integer", R"({"number_vector_type": ["Integer","Integer"], "number_vector": [{"value":1},{"value":3}]})"),
        // Recurse into a union-vector element and delete a field inside it.
        TestArgs(R"({"number_vector_type": ["Integer"], "number_vector": [{"value":5}]})", "delete number_vector[0].Integer.value", R"({"number_vector_type": ["Integer"], "number_vector": [{}]})")
        // clang-format on
        ));

TEST_P(DeleteTableTest, Delete) {
  const auto& args = GetParam();
  flatbuffers::FlatBufferBuilder fbb;
  auto request = parseFlatbufferRequest(schema_, args.request);
  ASSERT_TRUE(request.has_value())
      << "Failed to parse request: " << args.request;
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_TRUE(verifiesAsRequest(*request)) << args.request;

  auto startingValue =
      flatbuffers::TypedBuffer(schema_, GetBuffer(args.initial));
  finishApplied(fbb, schema_,
                flatbuffers::GetAnyRoot(startingValue.buffer().data()),
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
                flatbuffers::GetRoot<serialized::Request>(request->data()));
  auto updated = fbb.Release();
  auto expected = GetBuffer(args.final);

  EXPECT_FLATBUFFERS_EQ(schema_, updated, expected) << args.initial << '\n'
                                                    << args.request << '\n'
                                                    << args.final;
}

INSTANTIATE_TEST_SUITE_P(
    PatchTableTest, PatchTableTest,
    ::testing::Values(
        // clang-format off
        // A single nested put on the root.
        TestArgs(R"({})", R"(patch { put i8 99 })", R"({"i8": 99})"),
        // Multiple independent updates in one patch.
        TestArgs(R"({})", R"(patch { put i8 99 ; put i16 88 })", R"({"i8": 99, "i16": 88})"),
        TestArgs(R"({})", R"(patch { put string "hi" ; put i8 5 })", R"({"string": "hi", "i8": 5})"),
        TestArgs(R"({})", R"(patch { put object {"i32": 7} ; put i8 5 })", R"({"object": {"i32": 7}, "i8": 5})"),
        TestArgs(R"({})", R"(patch { put object {"i64": 9223372036854775807, "f64": 0.1} ; put f64 0.1 })", R"({"object": {"i64": 9223372036854775807, "f64": 0.1}, "f64": 0.1})"),
        // Put + delete together.
        TestArgs(R"({"i8": 1, "i16": 2})", R"(patch { put i8 99 ; delete i16 })", R"({"i8": 99})"),
        TestArgs(R"({"i32_vector": [1,2,3]})", R"(patch { delete i32_vector[1] ; put i8 9 })", R"({"i8": 9, "i32_vector": [1,3]})"),
        // Patch a subobject (created if absent, merged if present).
        TestArgs(R"({})", R"(patch object { put i8 99 })", R"({"object": {"i8": 99}})"),
        TestArgs(R"({"object": {"i32": 5}})", R"(patch object { put i8 99 })", R"({"object": {"i8": 99, "i32": 5}})"),
        TestArgs(R"({"object": {"i8": 1, "i32": 5}})", R"(patch object { put i8 99 ; delete i32 })", R"({"object": {"i8": 99}})"),
        // Nested patch.
        TestArgs(R"({})", R"(patch object { patch object { put i8 99 } })", R"({"object": {"object": {"i8": 99}}})"),
        TestArgs(R"({"object": {"object": {"i32": 3}}})", R"(patch object { patch object { put i8 9 } })", R"({"object": {"object": {"i8": 9, "i32": 3}}})"),
        // An empty patch is a no-op (top-level and nested).
        TestArgs(R"({"object": {"i8": 5}})", R"(patch object { })", R"({"object": {"i8": 5}})"),
        TestArgs(R"({"i8": 5})", R"(patch { patch { } })", R"({"i8": 5})"),
        TestArgs(R"({})", R"(patch object { put i8 9 ; patch object { } })", R"({"object": {"i8": 9}})")
        // clang-format on
        ));

TEST_P(PatchTableTest, Patch) {
  const auto& args = GetParam();
  flatbuffers::FlatBufferBuilder fbb;
  auto request = parseFlatbufferRequest(schema_, args.request);
  ASSERT_TRUE(request.has_value())
      << "Failed to parse request: " << args.request;
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_TRUE(verifiesAsRequest(*request)) << args.request;

  auto startingValue =
      flatbuffers::TypedBuffer(schema_, GetBuffer(args.initial));
  finishApplied(fbb, schema_,
                flatbuffers::GetAnyRoot(startingValue.buffer().data()),
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
                flatbuffers::GetRoot<serialized::Request>(request->data()));
  auto updated = fbb.Release();
  auto expected = GetBuffer(args.final);

  EXPECT_FLATBUFFERS_EQ(schema_, updated, expected) << args.initial << '\n'
                                                    << args.request << '\n'
                                                    << args.final;
}

// A delete of something the buffer does not store is NotStored, and builds
// nothing.
class NotStoredDeleteTest : public RequestTestBase {};

INSTANTIATE_TEST_SUITE_P(
    NotStoredDeleteTest, NotStoredDeleteTest,
    ::testing::Values(
        // clang-format off
        // A field the buffer does not store.
        TestArgs(R"({"i32": 10})", "delete i8",          ""),
        TestArgs(R"({"i32": 10})", "delete string",      ""),
        TestArgs(R"({"i32": 10})", "delete object",      ""),
        TestArgs(R"({"i32": 10})", "delete number",      ""),
        TestArgs(R"({"i32": 10})", "delete scalars",     ""),
        TestArgs(R"({"i32": 10})", "delete i32_vector",  ""),
        // An element of a vector the buffer does not store.
        TestArgs(R"({"i32": 1})", "delete i32_vector[0]",            ""),
        TestArgs(R"({"i32": 1})", "delete string_vector[0]",         ""),
        TestArgs(R"({"i32": 1})", "delete object_vector[0]",         ""),
        TestArgs(R"({"i32": 1})", "delete object_vector[0].i8",      ""),
        TestArgs(R"({"i32": 1})", "delete number_vector[0]",         ""),
        TestArgs(R"({"i32": 1})", "delete number_vector[0].Integer", ""),
        TestArgs(R"({"i32": 1})", "delete struct_vector[0]",         ""),
        // An element past the end of a stored vector.
        TestArgs(R"({"i32_vector": [1, 2]})",                  "delete i32_vector[2]",        ""),
        TestArgs(R"({"i8_vector": [1, 2]})",                   "delete i8_vector[9]",         ""),
        TestArgs(R"({"string_vector": ["a"]})",                "delete string_vector[1]",     ""),
        TestArgs(R"({"object_vector": [{"i8": 1}]})",          "delete object_vector[1]",     ""),
        TestArgs(R"({"object_vector": [{"i8": 1}]})",          "delete object_vector[1].i8",  ""),
        TestArgs(R"({"number_vector_type": ["Integer"], "number_vector": [{"value": 1}]})", "delete number_vector[1]",               ""),
        TestArgs(R"({"number_vector_type": ["Integer"], "number_vector": [{"value": 1}]})", "delete number_vector[1].Integer.value", ""),
        // Anything inside a table or union the buffer does not store.
        TestArgs(R"({"i32": 1})", "delete object.i8",                   ""),
        TestArgs(R"({"i32": 1})", "delete object.i32_vector[0]",        ""),
        TestArgs(R"({"i32": 1})", "delete object.object_vector[0].i8",  ""),
        TestArgs(R"({"i32": 1})", "delete number.Integer",              ""),
        TestArgs(R"({"i32": 1})", "delete number.Integer.value",        ""),
        TestArgs(R"({"i32": 1})", "delete object.number.Integer.value", ""),
        // A field a stored table does not store.
        TestArgs(R"({"object": {"i32": 1}})", "delete object.i8",                    ""),
        TestArgs(R"({"object_vector": [{"i32": 1}]})", "delete object_vector[0].i8", ""),
        TestArgs(R"({"number_type": "Integer", "number": {}})", "delete number.Integer.value", ""),
        // A member the union does not hold, or a field of one.
        TestArgs(R"({"number_type": "Integer", "number": {"value": 5}})", "delete number.Fraction",           ""),
        TestArgs(R"({"number_type": "Integer", "number": {"value": 5}})", "delete number.Fraction.numerator", ""),
        TestArgs(R"({"number_vector_type": ["Integer"], "number_vector": [{"value": 5}]})", "delete number_vector[0].Fraction",           ""),
        TestArgs(R"({"number_vector_type": ["Integer"], "number_vector": [{"value": 5}]})", "delete number_vector[0].Fraction.numerator", ""),
        // A patch is all or nothing: one operation that is NotStored is the
        // patch's outcome, whatever the operations around it did.
        TestArgs(R"({"i8": 1})", "patch { put i8 2 ; delete i16 }",      ""),
        TestArgs(R"({"i8": 1})", "patch { delete i16 ; put i8 2 }",      ""),
        TestArgs(R"({"i32": 1})", "patch object { delete i8 }",          ""),
        TestArgs(R"({"i8": 1})", "patch { patch object { delete i8 } }", ""),
        TestArgs(R"({"i8": 1})", "patch { delete i8 ; delete i8 }",      "")
        // clang-format on
        ));

TEST_P(NotStoredDeleteTest, BuildsNothing) {
  const auto& args = GetParam();
  auto request = parseFlatbufferRequest(schema_, args.request);
  ASSERT_TRUE(request.has_value())
      << "Failed to parse request: " << args.request;
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_TRUE(verifiesAsRequest(*request)) << args.request;
  const auto initial = GetBuffer(args.initial);
  flatbuffers::FlatBufferBuilder fbb;
  const auto result = tryApplyRequest(
      fbb, schema_, flatbuffers::GetAnyRoot(initial.data()),
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      flatbuffers::GetRoot<serialized::Request>(request->data()));
  EXPECT_EQ(result.outcome, ApplyOutcome::NotStored) << args.request;
  EXPECT_TRUE(result.root.IsNull()) << args.request;
  EXPECT_EQ(fbb.GetSize(), 0U) << args.request;

  // applyRequest answers the same with a null root.
  flatbuffers::FlatBufferBuilder legacy;
  EXPECT_TRUE(
      applyRequest(legacy, schema_, flatbuffers::GetAnyRoot(initial.data()),
                   // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
                   flatbuffers::GetRoot<serialized::Request>(request->data()))
          .IsNull())
      << args.request;
  EXPECT_EQ(legacy.GetSize(), 0U) << args.request;
}

// Struct fields/vectors can't be compared by TestingMatchers (its comparator
// misreads inline struct bytes as table offsets), so these verify the struct
// delete fixes directly through the generated reflection accessors.
namespace {
class BufferRequestTest : public ::testing::Test {
 protected:
  BufferRequestTest()
      : schema_((flatbuffers::LoadFile("test_schema.bfbs", true, &bfbs_),
                 reflection::GetSchema(bfbs_.data()))) {}

  std::vector<uint8_t> GetBuffer(const std::string& json) {
    flatbuffers::Parser parser;
    EXPECT_TRUE(parser.Deserialize(schema_));
    EXPECT_TRUE(parser.Parse(json.c_str())) << parser.error_;
    auto buffer = parser.builder_.Release();
    return {buffer.data(), buffer.data() + buffer.size()};
  }

  /// Applies `request` to `initial` and verifies the result, so a test that
  /// reads a field off the answer is reading a buffer known to be well formed.
  flatbuffers::DetachedBuffer applyRequestTo(
      const std::vector<uint8_t>& initial, std::string_view request) {
    flatbuffers::FlatBufferBuilder fbb;
    auto parsed = parseFlatbufferRequest(schema_, request);
    if (not parsed.has_value()) {
      // The caller reads fields off the answer, so it gets the initial
      // buffer back unchanged rather than nothing to read.
      ADD_FAILURE() << "Failed to parse request: " << request;
      copyTable(fbb, schema_, initial.data(), false);
      return fbb.Release();
    }
    EXPECT_TRUE(verifiesAsRequest(*parsed)) << request;
    finishApplied(fbb, schema_, flatbuffers::GetAnyRoot(initial.data()),
                  flatbuffers::GetRoot<serialized::Request>(parsed->data()));
    auto result = fbb.Release();
    auto verifier = flatbuffers::Verifier(result.data(), result.size());
    EXPECT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier)) << request;
    return result;
  }

  /// What applying `request`, a serialized Request, to `initial` comes to.
  /// Checks that nothing is built for an outcome other than Applied, and that
  /// an Applied result verifies.
  ApplyOutcome outcomeOfRequest(const std::vector<uint8_t>& initial,
                                const uint8_t* request) {
    flatbuffers::FlatBufferBuilder fbb;
    const auto result =
        tryApplyRequest(fbb, schema_, flatbuffers::GetAnyRoot(initial.data()),
                        flatbuffers::GetRoot<serialized::Request>(request));
    if (result.outcome != ApplyOutcome::Applied) {
      EXPECT_TRUE(result.root.IsNull());
      EXPECT_EQ(fbb.GetSize(), 0U);
      return result.outcome;
    }
    fbb.Finish(result.root);
    auto verifier =
        flatbuffers::Verifier(fbb.GetBufferPointer(), fbb.GetSize());
    EXPECT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier));
    return result.outcome;
  }

  /// What applying the request `text` to `initial` comes to, as
  /// `outcomeOfRequest` checks it. The request must parse.
  ApplyOutcome outcomeOf(const std::vector<uint8_t>& initial,
                         std::string_view text) {
    auto parsed = parseFlatbufferRequest(schema_, text);
    if (not parsed.has_value()) {
      ADD_FAILURE() << "Failed to parse request: " << text;
      return ApplyOutcome::Refused;
    }
    EXPECT_TRUE(verifiesAsRequest(*parsed)) << text;
    return outcomeOfRequest(initial, parsed->data());
  }

  bool parses(std::string_view request) {
    return parseFlatbufferRequest(schema_, request).has_value();
  }

  std::string bfbs_;
  const reflection::Schema* schema_;
};

class StructDeleteTest : public BufferRequestTest {};

const char* kStructA =
    R"({"b":false,"i8":1,"ui8":0,"i16":0,"ui16":0,"i32":0,"ui32":0,"i64":0,)"
    R"("ui64":0,"f32":0.0,"f64":0.0,"i32_array":[0,0,0,0,0,0,0,0,0,0]})";
const char* kStructB =
    R"({"b":true,"i8":2,"ui8":0,"i16":0,"ui16":0,"i32":0,"ui32":0,"i64":0,)"
    R"("ui64":0,"f32":0.0,"f64":0.0,"i32_array":[0,0,0,0,0,0,0,0,0,0]})";
}  // namespace

TEST_F(StructDeleteTest, DeletesStructVectorElement) {
  auto initial = GetBuffer(std::string(R"({"struct_vector": [)") + kStructA
                           + "," + kStructB + "]}");
  auto result = applyRequestTo(initial, "delete struct_vector[0]");

  flatbuffers::Verifier verifier(result.data(), result.size());
  ASSERT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier));
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->struct_vector(), nullptr);
  ASSERT_EQ(ts->struct_vector()->size(), 1u);
  // Element A was removed; B (i8 == 2) remains.
  EXPECT_EQ(ts->struct_vector()->Get(0)->i8(), 2);
}

TEST_F(StructDeleteTest, RefusesADeleteInsideAStruct) {
  // A struct's members are all always stored: there is no member, nor
  // element of an array in one, for a delete to remove.
  for (const auto* request : {
           "delete scalars.i8",
           "delete object.scalars.i8",
           "delete scalars.i32_array[3]",
           "delete nested.inner.a",
           "delete nested.inner.arr[0]",
           "delete nested.structs[1]",
           "delete nested.structs[1].a",
           "delete struct_vector[0].i8",
           "patch scalars { delete i8 }",
           "patch nested { delete tail }",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
  EXPECT_TRUE(parses("delete scalars"));
  EXPECT_TRUE(parses("delete struct_vector[0]"));
}

TEST_F(StructDeleteTest, FindsNothingStoredForAStructVectorElementPastItsEnd) {
  auto initial =
      GetBuffer(std::string(R"({"struct_vector": [)") + kStructA + "]}");
  EXPECT_EQ(outcomeOf(initial, "delete struct_vector[1]"),
            ApplyOutcome::NotStored);
}

// An enum-typed field is a SCALAR whose reflection Type also carries an
// `index`, naming the enum. A parser deciding "is the payload a table" from
// `index` alone sends these to the table parser, which has no object to parse
// against and refuses the whole request.
class EnumFieldTest : public BufferRequestTest {};

TEST_F(EnumFieldTest, PutsAnEnumScalarByOrdinal) {
  auto initial = GetBuffer(R"({"i32": 10})");
  auto result = applyRequestTo(initial, "put color 4");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_EQ(ts->color(), matcher_test::Color::Green);
  // The request names one field and must leave the rest alone.
  EXPECT_EQ(ts->i32(), 10);
}

TEST_F(EnumFieldTest, PutsAnEnumVectorElementByOrdinal) {
  auto initial = GetBuffer(R"({"color_vector": ["Red", "Red", "Red"]})");
  auto result = applyRequestTo(initial, "put color_vector[1] 5");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->color_vector(), nullptr);
  ASSERT_EQ(ts->color_vector()->size(), 3U);
  EXPECT_EQ(ts->color_vector()->Get(0), matcher_test::Color::Red);
  EXPECT_EQ(ts->color_vector()->Get(1), matcher_test::Color::Blue);
  EXPECT_EQ(ts->color_vector()->Get(2), matcher_test::Color::Red);
}

TEST_F(EnumFieldTest, PutsAWholeEnumVector) {
  auto initial = GetBuffer(R"({"i32": 10})");
  auto result = applyRequestTo(initial, "put color_vector [0, 4, 5]");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->color_vector(), nullptr);
  ASSERT_EQ(ts->color_vector()->size(), 3U);
  EXPECT_EQ(ts->color_vector()->Get(1), matcher_test::Color::Green);
}

TEST_F(EnumFieldTest, DeletesAnEnumScalar) {
  auto initial = GetBuffer(R"({"color": "Blue", "i32": 10})");
  auto result = applyRequestTo(initial, "delete color");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_EQ(ts->color(), matcher_test::Color::Red);
  EXPECT_EQ(ts->i32(), 10);
}

// A struct is stored INLINE in its parent, with no vtable and no offset of its
// own, so every field of it is always present and the whole of it is rewritten
// whenever any part is. These pin that a put reaches one.
class StructPutTest : public BufferRequestTest {};

TEST_F(StructPutTest, PutsAMemberOfAStoredStruct) {
  auto initial = GetBuffer(std::string(R"({"scalars": )") + kStructA + "}");
  auto result = applyRequestTo(initial, "put scalars.i8 7");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_EQ(ts->scalars()->i8(), 7);
}

TEST_F(StructPutTest, PutsAMemberAndLeavesTheStructsOtherMembers) {
  auto initial = GetBuffer(std::string(R"({"scalars": )") + kStructB + "}");
  auto result = applyRequestTo(initial, "put scalars.i8 7");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_EQ(ts->scalars()->i8(), 7);
  // kStructB carries b == true, which the request does not name.
  EXPECT_TRUE(ts->scalars()->b());
}

TEST_F(StructPutTest, PutsAMemberOfAStructTheBufferDoesNotStore) {
  auto initial = GetBuffer(R"({"i32": 10})");
  auto result = applyRequestTo(initial, "put scalars.i8 7");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_EQ(ts->scalars()->i8(), 7);
  // Everything the request did not name starts from the struct's zeroes.
  EXPECT_EQ(ts->scalars()->i32(), 0);
  EXPECT_EQ(ts->i32(), 10);
}

TEST_F(StructPutTest, PutsAWholeStruct) {
  auto initial = GetBuffer(R"({"i32": 10})");
  auto result =
      applyRequestTo(initial, (std::string("put scalars ") + kStructB).c_str());
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_EQ(ts->scalars()->i8(), 2);
  EXPECT_TRUE(ts->scalars()->b());
}

TEST_F(StructPutTest, PutsAnElementOfAFixedLengthArrayInAStruct) {
  auto initial = GetBuffer(std::string(R"({"scalars": )") + kStructA + "}");
  auto result = applyRequestTo(initial, "put scalars.i32_array[3] 9");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_EQ(ts->scalars()->i32_array()->Get(3), 9);
  EXPECT_EQ(ts->scalars()->i32_array()->Get(2), 0);
}

TEST_F(StructPutTest, PutsAWholeFixedLengthArray) {
  auto initial = GetBuffer(std::string(R"({"scalars": )") + kStructA + "}");
  auto result = applyRequestTo(initial, "put scalars.i32_array [7, 8]");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_EQ(ts->scalars()->i32_array()->Get(0), 7);
  EXPECT_EQ(ts->scalars()->i32_array()->Get(1), 8);
  // A fixed-length array cannot shrink, so the elements the payload does not
  // reach keep what they had.
  EXPECT_EQ(ts->scalars()->i32_array()->Get(2), 0);
  EXPECT_EQ(ts->scalars()->i32_array()->size(), 10U);
}

TEST_F(StructPutTest, PutsAnArrayElementOfAStructTheBufferDoesNotStore) {
  auto initial = GetBuffer(R"({"i32": 10})");
  auto result = applyRequestTo(initial, "put scalars.i32_array[2] 5");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_EQ(ts->scalars()->i32_array()->Get(2), 5);
  EXPECT_EQ(ts->scalars()->i32_array()->Get(1), 0);
  EXPECT_EQ(ts->scalars()->i8(), 0);
}

TEST_F(StructPutTest, PutsPartOfAStructAndKeepsTheRest) {
  // A map naming some members: the others keep what the buffer stored, which
  // is what makes a whole-struct put usable as an edit rather than a replace.
  auto initial = GetBuffer(std::string(R"({"scalars": )") + kStructB + "}");
  auto result = applyRequestTo(initial, R"(put scalars {"i16": 40})");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_EQ(ts->scalars()->i16(), 40);
  EXPECT_EQ(ts->scalars()->i8(), 2);
  EXPECT_TRUE(ts->scalars()->b());
}

// Requests the library refuses rather than serving wrongly. Each of these
// reached an apply that wrote a wrong value, built a corrupt buffer, or read
// off the end of one.
class RefusedPutTest : public BufferRequestTest {};

TEST_F(RefusedPutTest, RefusesAnEnumByName) {
  // Apply reads a string as a number, which answers 0 for every name, so a
  // name accepted here would silently write Red. An ordinal is the spelling.
  EXPECT_FALSE(
      parseFlatbufferRequest(schema_, R"(put color "Blue")").has_value());
  EXPECT_FALSE(parseFlatbufferRequest(schema_, "put color Blue").has_value());
  EXPECT_TRUE(parseFlatbufferRequest(schema_, "put color 5").has_value());
}

TEST_F(RefusedPutTest, RefusesAStringWhereANumberBelongs) {
  EXPECT_FALSE(parseFlatbufferRequest(schema_, R"(put i32 "ten")").has_value());
  EXPECT_TRUE(parseFlatbufferRequest(schema_, "put i32 10").has_value());
}

TEST_F(RefusedPutTest, RefusesAStructPayloadThatIsNotAMap) {
  // It used to create a struct of zeroes: the payload named no member, and
  // the image was pushed anyway.
  EXPECT_FALSE(parseFlatbufferRequest(schema_, "put scalars 5").has_value());
}

TEST_F(RefusedPutTest, RefusesAUnionMemberThatHoldsNoTable) {
  // NONE is a member of every union, and names no object for the path to
  // continue into or the payload to be parsed against.
  EXPECT_FALSE(
      parseFlatbufferRequest(schema_, "put number.NONE {}").has_value());
  EXPECT_FALSE(
      parseFlatbufferRequest(schema_, "put number.NONE.value 1").has_value());
  EXPECT_FALSE(parseFlatbufferRequest(schema_, "put number_vector[0].NONE {}")
                   .has_value());
  EXPECT_FALSE(
      parseFlatbufferRequest(schema_, "delete number.NONE").has_value());
  EXPECT_FALSE(
      parseFlatbufferRequest(schema_, "patch number.NONE { put value 1 }")
          .has_value());
  EXPECT_TRUE(
      parseFlatbufferRequest(schema_, "delete number.Integer").has_value());
}

TEST_F(RefusedPutTest, RefusesAWholeVectorOfUnions) {
  // A union vector pairs with a vector of discriminators that a JSON array
  // cannot carry, and its type index names the ENUM rather than an object.
  EXPECT_FALSE(
      parseFlatbufferRequest(schema_, R"(put number_vector [{"value": 1}])")
          .has_value());
}

// The parser refuses a request that cannot make the edit it names, but a
// request is a buffer that can come from anywhere. The apply answers Refused
// for one, builds nothing, and leaves the buffer it was given alone.
class HandBuiltTest : public BufferRequestTest {
 protected:
  ApplyOutcome putOutcome(const std::vector<uint8_t>& initial,
                          const std::vector<uint32_t>& path,
                          const std::vector<uint8_t>& payload = {}) {
    flatbuffers::FlatBufferBuilder requestBuilder;
    requestBuilder.Finish(serialized::CreateRequest(
        requestBuilder, serialized::Operation::Put,
        serialized::CreatePut(requestBuilder, requestBuilder.CreateVector(path),
                              requestBuilder.CreateVector(payload))
            .Union()));
    return outcomeOfRequest(initial, requestBuilder.GetBufferPointer());
  }

  ApplyOutcome deleteOutcome(const std::vector<uint8_t>& initial,
                             const std::vector<uint32_t>& path) {
    flatbuffers::FlatBufferBuilder requestBuilder;
    requestBuilder.Finish(serialized::CreateRequest(
        requestBuilder, serialized::Operation::Delete,
        serialized::CreateDelete(requestBuilder,
                                 requestBuilder.CreateVector(path))
            .Union()));
    return outcomeOfRequest(initial, requestBuilder.GetBufferPointer());
  }

  // A buffer storing `string`, `object`, `i16` and `i32`, and a `number`
  // whose discriminant is `member` and whose value is an Integer of 3.
  static std::vector<uint8_t> withUnion(uint8_t member) {
    flatbuffers::FlatBufferBuilder fbb;
    const auto string = fbb.CreateString("kept");
    auto objectBuilder = matcher_test::TestSchemaBuilder{fbb};
    objectBuilder.add_i8(3);
    const auto object = objectBuilder.Finish();
    const auto integer = matcher_test::CreateInteger(fbb, 3);
    auto builder = matcher_test::TestSchemaBuilder{fbb};
    builder.add_string(string);
    builder.add_object(object);
    builder.add_i16(9);
    builder.add_i32(7);
    builder.add_number_type(static_cast<matcher_test::Number>(member));
    builder.add_number(integer.Union());
    fbb.Finish(builder.Finish());
    return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
  }

  // A flexbuffer payload holding `json`, as the parser would carry it.
  static std::vector<uint8_t> flexPayload(const char* json) {
    flatbuffers::Parser parser;
    EXPECT_TRUE(parser.ParseFlexBuffer(json, nullptr, &parser.flex_builder_))
        << json;
    return parser.flex_builder_.GetBuffer();
  }

  uint16_t fieldOffset(const char* name) {
    return schema_->root_table()->fields()->LookupByKey(name)->offset();
  }

  static void expectSiblingsKept(const matcher_test::TestSchema* ts) {
    ASSERT_NE(ts->string(), nullptr);
    EXPECT_EQ(ts->string()->string_view(), "kept");
    ASSERT_NE(ts->object(), nullptr);
    EXPECT_EQ(ts->object()->i8(), 3);
    EXPECT_EQ(ts->i32(), 7);
  }
};

constexpr auto kNone = uint8_t{0};
constexpr auto kUndeclared = uint8_t{99};
constexpr auto kInteger = static_cast<uint8_t>(matcher_test::Number::Integer);

TEST_F(HandBuiltTest, RefusesAPutOfAUnionMemberThatHoldsNoTable) {
  for (const auto& initial :
       {GetBuffer(R"({"string": "kept", "object": {"i8": 3}, "i32": 7})"),
        withUnion(kInteger)}) {
    for (const auto& path :
         {std::vector<uint32_t>{fieldOffset("number"), kNone},
          std::vector<uint32_t>{fieldOffset("number"), kUndeclared},
          std::vector<uint32_t>{fieldOffset("number"), kNone, 4},
          std::vector<uint32_t>{fieldOffset("number"), kUndeclared, 4}}) {
      EXPECT_EQ(putOutcome(initial, path), ApplyOutcome::Refused);
    }
  }
}

// A payload stored under NONE, or under a member the union does not declare,
// has no layout the schema gives, so no copy of it can come out as it went
// in. A request that would copy one is refused; one that replaces or removes
// the union never reads it.
TEST_F(HandBuiltTest, RefusesToCopyAStoredUnionWithNoTableToReadItAs) {
  for (const auto member : {kNone, kUndeclared}) {
    const auto initial = withUnion(member);
    for (const auto* request :
         {"put i8 5", "delete i16", "patch { put i8 5 }", "patch {}"}) {
      EXPECT_EQ(outcomeOf(initial, request), ApplyOutcome::Refused) << request;
    }
    auto result = applyRequestTo(initial, "delete number");
    const auto* cleared = matcher_test::GetTestSchema(result.data());
    EXPECT_EQ(cleared->number_type(), matcher_test::Number::NONE);
    EXPECT_EQ(cleared->number(), nullptr);
    expectSiblingsKept(cleared);

    result = applyRequestTo(initial, "put number.Fraction.numerator 4");
    const auto* switched = matcher_test::GetTestSchema(result.data());
    ASSERT_NE(switched->number_as_Fraction(), nullptr);
    EXPECT_EQ(switched->number_as_Fraction()->numerator(), 4);
    expectSiblingsKept(switched);
  }
}

TEST_F(HandBuiltTest, RefusesAPutOfAMemberPastADiscriminantsRange) {
  // 257 truncated to a discriminant's 8 bits would be Integer.
  const auto initial =
      GetBuffer(R"({"string": "kept", "object": {"i8": 3}, "i32": 7})");
  EXPECT_EQ(putOutcome(initial, {fieldOffset("number"), 256U + kInteger}),
            ApplyOutcome::Refused);
}

TEST_F(HandBuiltTest, RefusesAPutOfAPathStoppingAtAUnion) {
  const auto initial = withUnion(kInteger);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("number")}),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("number_vector"), 0}),
            ApplyOutcome::Refused);
}

TEST_F(HandBuiltTest, RefusesAUnionVectorPutNamingNoTable) {
  const auto initial = GetBuffer(
      R"({"string": "kept", "object": {"i8": 3}, "i32": 7, )"
      R"("number_vector_type": ["Integer"], "number_vector": [{"value": 4}]})");
  for (const auto& path :
       {std::vector<uint32_t>{fieldOffset("number_vector"), 0, kNone, 4},
        std::vector<uint32_t>{fieldOffset("number_vector"), 1, kNone, 4},
        std::vector<uint32_t>{fieldOffset("number_vector"), 1, 256U + kInteger,
                              4}}) {
    EXPECT_EQ(putOutcome(initial, path), ApplyOutcome::Refused);
  }
}

TEST_F(HandBuiltTest, RefusesADeleteOfAMemberPastADiscriminantsRange) {
  const auto initial = GetBuffer(
      R"({"string": "kept", "object": {"i8": 3}, "i32": 7, )"
      R"("number_type": "Integer", "number": {"value": 5}, )"
      R"("number_vector_type": ["Integer"], "number_vector": [{"value": 4}]})");
  EXPECT_EQ(deleteOutcome(initial, {fieldOffset("number"), 256U + kInteger}),
            ApplyOutcome::Refused);
  EXPECT_EQ(deleteOutcome(initial,
                          {fieldOffset("number_vector"), 0, 256U + kInteger}),
            ApplyOutcome::Refused);
}

TEST_F(HandBuiltTest, RefusesAPutGrowingAVectorPastWhatAFlatbufferHolds) {
  const auto initial = GetBuffer(
      R"({"string": "kept", "object": {"i8": 3}, "i32": 7, )"
      R"("i32_vector": [1], "string_vector": ["a"], "object_vector": [{}]})");
  for (const auto* name : {"i32_vector", "string_vector", "object_vector"}) {
    EXPECT_EQ(
        putOutcome(initial, {fieldOffset(name), 4000000000U}, flexPayload("1")),
        ApplyOutcome::Refused)
        << name;
  }
}

TEST_F(HandBuiltTest, RefusesAPathTheSchemaDoesNotResolve) {
  const auto initial = withUnion(kInteger);
  // 2 is no field's vtable offset; vtable offsets start at 4.
  EXPECT_EQ(putOutcome(initial, {2}, flexPayload("1")), ApplyOutcome::Refused);
  EXPECT_EQ(deleteOutcome(initial, {2}), ApplyOutcome::Refused);
  EXPECT_EQ(deleteOutcome(initial, {}), ApplyOutcome::Refused);
  EXPECT_EQ(deleteOutcome(initial, {fieldOffset("number_type")}),
            ApplyOutcome::Refused);
  EXPECT_EQ(deleteOutcome(initial, {fieldOffset("i32"), 0}),
            ApplyOutcome::Refused);
}

TEST_F(HandBuiltTest, RefusesADeleteInsideAStruct) {
  const auto initial = GetBuffer(std::string(R"({"scalars": )") + kStructA
                                 + R"(, "struct_vector": [)" + kStructA + "]}");
  const auto* scalarsDef =
      schema_->objects()->LookupByKey("matcher_test.ScalarStruct");
  ASSERT_NE(scalarsDef, nullptr);
  const auto i8 = scalarsDef->fields()->LookupByKey("i8")->offset();
  EXPECT_EQ(deleteOutcome(initial, {fieldOffset("scalars"), i8}),
            ApplyOutcome::Refused);
  EXPECT_EQ(deleteOutcome(initial, {fieldOffset("struct_vector"), 0, i8}),
            ApplyOutcome::Refused);
  // Refused whether or not the buffer stores the struct.
  EXPECT_EQ(deleteOutcome(GetBuffer("{}"), {fieldOffset("scalars"), i8}),
            ApplyOutcome::Refused);
}

TEST_F(HandBuiltTest, RefusesAPayloadThatIsNotWhatItsFieldHolds) {
  const auto initial = withUnion(kInteger);
  // Not a flexbuffer at all, and none.
  EXPECT_EQ(putOutcome(initial, {fieldOffset("i32")}, {1, 2, 3}),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("string")}),
            ApplyOutcome::Refused);
  // A flexbuffer of the wrong kind.
  EXPECT_EQ(putOutcome(initial, {fieldOffset("string")}, flexPayload("5")),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("i32")}, flexPayload(R"("5")")),
            ApplyOutcome::Refused);
  EXPECT_EQ(
      putOutcome(initial, {fieldOffset("i32_vector")}, flexPayload(R"({})")),
      ApplyOutcome::Refused);
  EXPECT_EQ(
      putOutcome(initial, {fieldOffset("object_vector")}, flexPayload("[1]")),
      ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("i32")}, flexPayload("5")),
            ApplyOutcome::Applied);
}

TEST_F(HandBuiltTest, RefusesAStructPayloadThatWritesNothing) {
  const auto initial = GetBuffer(R"({"i32": 10})");
  for (const auto* json : {"{}", R"({"zzz": 2})", R"({"i8": 1, "zzz": 2})",
                           R"({"i8": "x"})", R"({"i32_array": []})", "5"}) {
    EXPECT_EQ(putOutcome(initial, {fieldOffset("scalars")}, flexPayload(json)),
              ApplyOutcome::Refused)
        << json;
  }
  EXPECT_EQ(putOutcome(initial, {fieldOffset("scalars")},
                       flexPayload(R"({"i8": 1})")),
            ApplyOutcome::Applied);
}

TEST_F(HandBuiltTest, RefusesATablePayloadThatIsNotThatTable) {
  const auto initial = withUnion(kInteger);
  auto truncated = GetBuffer(R"({"i32": 7, "string": "abc"})");
  truncated.resize(truncated.size() / 2);
  for (const auto& path : {
           std::vector<uint32_t>{},
           std::vector<uint32_t>{fieldOffset("object")},
           std::vector<uint32_t>{fieldOffset("number"), kInteger},
           std::vector<uint32_t>{fieldOffset("object_vector"), 0},
           std::vector<uint32_t>{fieldOffset("number_vector"), 0, kInteger},
       }) {
    for (const auto& payload :
         {std::vector<uint8_t>{}, flexPayload(R"({"i32": 1})"), truncated}) {
      EXPECT_EQ(putOutcome(initial, path, payload), ApplyOutcome::Refused)
          << path.size() << " " << payload.size();
    }
  }
  // A blob in a whole vector of tables is read as a table too.
  flexbuffers::Builder blobs;
  blobs.Vector([&] { blobs.Blob(truncated.data(), truncated.size()); });
  blobs.Finish();
  EXPECT_EQ(
      putOutcome(initial, {fieldOffset("object_vector")}, blobs.GetBuffer()),
      ApplyOutcome::Refused);
}

TEST_F(HandBuiltTest, RefusesARequestCarryingNoOperation) {
  const auto initial = withUnion(kInteger);
  for (const auto type :
       {serialized::Operation::Put, serialized::Operation::Patch,
        serialized::Operation::Delete, serialized::Operation::NONE}) {
    flatbuffers::FlatBufferBuilder requestBuilder;
    auto request = serialized::RequestBuilder{requestBuilder};
    request.add_operation_type(type);
    requestBuilder.Finish(request.Finish());
    EXPECT_EQ(outcomeOfRequest(initial, requestBuilder.GetBufferPointer()),
              ApplyOutcome::Refused);
  }
}

TEST_F(HandBuiltTest,
       RefusesAPatchHoldingARefusedOperationBesideANotStoredOne) {
  // Refused wins whichever comes first: a caller that keeps its source for
  // NotStored must not be told a request no buffer could serve was one.
  const auto initial = withUnion(kInteger);
  const auto notStored = std::vector<uint32_t>{fieldOffset("b")};
  const auto refused = std::vector<uint32_t>{fieldOffset("number"), kNone};
  for (const auto& order :
       {std::vector{notStored, refused}, std::vector{refused, notStored}}) {
    flatbuffers::FlatBufferBuilder requestBuilder;
    auto types = std::vector<serialized::Operation>{};
    auto values = std::vector<flatbuffers::Offset<void>>{};
    for (const auto& path : order) {
      types.push_back(serialized::Operation::Delete);
      values.push_back(serialized::CreateDelete(
                           requestBuilder, requestBuilder.CreateVector(path))
                           .Union());
    }
    const auto patch = serialized::CreatePatch(
        requestBuilder, requestBuilder.CreateVector(std::vector<uint32_t>{}),
        requestBuilder.CreateVector(types),
        requestBuilder.CreateVector(values));
    requestBuilder.Finish(serialized::CreateRequest(
        requestBuilder, serialized::Operation::Patch, patch.Union()));
    EXPECT_EQ(outcomeOfRequest(initial, requestBuilder.GetBufferPointer()),
              ApplyOutcome::Refused);
  }
}

TEST_F(HandBuiltTest, RefusesADeleteOfAnElementOfAnArrayOfStructs) {
  const auto initial =
      GetBuffer(R"({"nested": {"inner": {"a": 1, "arr": [0,0,0]},)"
                R"( "structs": [{"a": 8, "arr": [0,0,0]},)"
                R"( {"a": 9, "arr": [0,0,0]}], "tail": 3}})");
  const auto structs = schema_->objects()
                           ->LookupByKey("matcher_test.Nested")
                           ->fields()
                           ->LookupByKey("structs")
                           ->offset();
  EXPECT_EQ(deleteOutcome(initial, {fieldOffset("nested"), structs, 1}),
            ApplyOutcome::Refused);
}

TEST_F(HandBuiltTest, AddsNothingToABuilderThatAlreadyHoldsData) {
  // The caller's builder may hold its own data, which an apply that is not
  // Applied leaves exactly as it was.
  const auto initial = GetBuffer(R"({"i32": 1})");
  flatbuffers::FlatBufferBuilder requestBuilder;
  requestBuilder.Finish(serialized::CreateRequest(
      requestBuilder, serialized::Operation::Put,
      serialized::CreatePut(requestBuilder,
                            requestBuilder.CreateVector(std::vector<uint32_t>{
                                fieldOffset("number"), kNone}),
                            requestBuilder.CreateVector(std::vector<uint8_t>{}))
          .Union()));
  const auto notStored = parseFlatbufferRequest(schema_, "delete i8");
  ASSERT_TRUE(notStored.has_value());
  for (const auto* request : std::array<const uint8_t*, 2>{
           notStored->data(), requestBuilder.GetBufferPointer()}) {
    flatbuffers::FlatBufferBuilder fbb;
    fbb.CreateString("the caller's own");
    const auto before = fbb.GetSize();
    const auto result =
        tryApplyRequest(fbb, schema_, flatbuffers::GetAnyRoot(initial.data()),
                        flatbuffers::GetRoot<serialized::Request>(request));
    EXPECT_NE(result.outcome, ApplyOutcome::Applied);
    EXPECT_EQ(fbb.GetSize(), before);
  }
}

// A struct member that is itself a struct, and an array whose elements are
// structs.
class PayloadAlignmentTest : public BufferRequestTest {
 protected:
  /// Applies `request` to an empty table with the request buffer moved to
  /// `shift` bytes past an 8-byte boundary, which moves its payload with it.
  ///
  /// @param request The request text to parse and apply.
  /// @param shift Bytes past an 8-byte boundary to place the request at; a
  ///     multiple of 4, which is all a request buffer itself needs.
  /// @return The verified result of the apply.
  flatbuffers::DetachedBuffer applyShifted(const char* request, size_t shift) {
    auto parsed = parseFlatbufferRequest(schema_, request);
    const auto initial = GetBuffer("{}");
    flatbuffers::FlatBufferBuilder fbb;
    if (not parsed.has_value()) {
      ADD_FAILURE() << "Failed to parse request: " << request;
      copyTable(fbb, schema_, initial.data(), false);
      return fbb.Release();
    }
    auto words = std::vector<uint64_t>((parsed->size() + shift + 7) / 8);
    auto* shifted = reinterpret_cast<uint8_t*>(words.data()) + shift;
    std::memcpy(shifted, parsed->data(), parsed->size());

    finishApplied(fbb, schema_, flatbuffers::GetAnyRoot(initial.data()),
                  flatbuffers::GetRoot<serialized::Request>(shifted));
    auto result = fbb.Release();
    auto verifier = flatbuffers::Verifier(result.data(), result.size());
    EXPECT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier)) << request;
    return result;
  }
};

TEST_F(PayloadAlignmentTest, ReadsATablePayloadAtEitherFourByteOffset) {
  for (const size_t shift : {0, 4}) {
    auto result = applyShifted(
        R"(put object {"i64": 9223372036854775807, "f64": 0.1})", shift);
    const auto* ts = matcher_test::GetTestSchema(result.data());
    ASSERT_NE(ts->object(), nullptr) << shift;
    EXPECT_EQ(ts->object()->i64(), 9223372036854775807) << shift;
    EXPECT_EQ(ts->object()->f64(), 0.1) << shift;
  }
}

TEST_F(PayloadAlignmentTest, ReadsAFlexbufferPayloadAtEitherFourByteOffset) {
  for (const size_t shift : {0, 4}) {
    auto result = applyShifted("put f64 0.1", shift);
    EXPECT_EQ(matcher_test::GetTestSchema(result.data())->f64(), 0.1) << shift;
  }
}

TEST_F(PayloadAlignmentTest, ReadsEveryTableOfAVectorPayload) {
  for (const size_t shift : {0, 4}) {
    auto result = applyShifted(
        R"(put object_vector [{"i8": 1}, {"i64": 9223372036854775807}, )"
        R"({"i8": 2, "f64": 0.1}])",
        shift);
    const auto* vector =
        matcher_test::GetTestSchema(result.data())->object_vector();
    ASSERT_NE(vector, nullptr) << shift;
    ASSERT_EQ(vector->size(), 3U) << shift;
    EXPECT_EQ(vector->Get(0)->i8(), 1) << shift;
    EXPECT_EQ(vector->Get(1)->i64(), 9223372036854775807) << shift;
    EXPECT_EQ(vector->Get(2)->i8(), 2) << shift;
    EXPECT_EQ(vector->Get(2)->f64(), 0.1) << shift;
  }
}

class RequestVerifierTest : public BufferRequestTest {};

// `tryApplyRequest` takes a request that passes the generated Request
// verifier, so every request the parser writes must pass it, whatever kind
// of payload it carries.
TEST_F(RequestVerifierTest, VerifiesAParsedRequestOfEveryPayloadKind) {
  const auto initial = GetBuffer("{}");
  for (const char* request : {
           "put i32 7",
           R"(put string "hello")",
           "put i32_vector [1, 2, 3]",
           "put i32_vector[1] 5",
           R"(put string_vector ["a", "b"])",
           R"(put scalars {"i8": 3})",
           "put scalars.i8 3",
           R"(put struct_vector [{"b": true, "i8": 1, "ui8": 0, "i16": 0, )"
           R"("ui16": 0, "i32": 0, "ui32": 0, "i64": 0, "ui64": 0, )"
           R"("f32": 0.0, "f64": 0.0, "i32_array": [0, 0, 0, 0, 0, 0, 0, )"
           R"(0, 0, 0]}])",
           R"(put struct_vector[0] {"i8": 1})",
           R"(put object {"i8": 3})",
           R"(put object_vector [{"i8": 1}, {"i64": 9223372036854775807}])",
           R"(put object_vector[0] {"i8": 1})",
           R"(put number.Integer {"value": 1})",
           R"(put number_vector[0].Fraction {"numerator": 1})",
           R"(patch { put object {"i8": 3} ; put i8 5 ; delete i16 })",
           R"(patch object { put number.Integer {"value": 1} })",
           "delete i8",
       }) {
    const auto parsed = parseFlatbufferRequest(schema_, request);
    ASSERT_TRUE(parsed.has_value()) << request;
    EXPECT_TRUE(verifiesAsRequest(*parsed)) << request;
    EXPECT_NE(outcomeOfRequest(initial, parsed->data()), ApplyOutcome::Refused)
        << request;
  }
}

class UnterminatedRequestTest : public BufferRequestTest {};

// Each view stops short of text that, read on to the terminator, would parse
// to something else.
TEST_F(UnterminatedRequestTest, ParsesOnlyTheViewOfAScalarPut) {
  const auto text = std::string_view{"put i32 12"};
  auto result = applyRequestTo(GetBuffer("{}"), text.substr(0, 9));
  EXPECT_EQ(matcher_test::GetTestSchema(result.data())->i32(), 1);
}

TEST_F(UnterminatedRequestTest, RefusesATablePutTheViewCutsShort) {
  const auto text = std::string_view{R"(put object {"i32": 7})"};
  EXPECT_FALSE(parseFlatbufferRequest(schema_, text.substr(0, text.size() - 1))
                   .has_value());
}

TEST_F(UnterminatedRequestTest, ReadsNoFurtherThanAHeapViewEnds) {
  // Sized exactly, so ASan reports a read past the view's last byte.
  const auto text = std::string_view{"put i8 [1"};
  const auto bytes = std::vector<char>(text.begin(), text.end());
  EXPECT_FALSE(parseFlatbufferRequest(
                   schema_, std::string_view{bytes.data(), bytes.size()})
                   .has_value());
}

class NestedStructTest : public BufferRequestTest {};

TEST_F(NestedStructTest, PutsAMemberOfAStructInsideAStruct) {
  auto result =
      applyRequestTo(GetBuffer(R"({"i32": 10})"), "put nested.inner.a 3");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->nested(), nullptr);
  EXPECT_EQ(ts->nested()->inner().a(), 3);
  EXPECT_EQ(ts->nested()->tail(), 0);
}

TEST_F(NestedStructTest, PutsAnArrayElementInsideANestedStruct) {
  auto result =
      applyRequestTo(GetBuffer(R"({"i32": 10})"), "put nested.inner.arr[1] 55");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->nested(), nullptr);
  EXPECT_EQ(ts->nested()->inner().arr()->Get(1), 55);
  EXPECT_EQ(ts->nested()->inner().arr()->Get(0), 0);
}

TEST_F(NestedStructTest, PutsAMemberAfterANestedStructWithoutDisturbingIt) {
  auto result = applyRequestTo(GetBuffer(R"({"i32": 10})"),
                               R"(put nested {"inner": {"a": 4}, "tail": 77})");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->nested(), nullptr);
  EXPECT_EQ(ts->nested()->inner().a(), 4);
  EXPECT_EQ(ts->nested()->tail(), 77);
}

TEST_F(NestedStructTest, RefusesAnElementOfAnArrayOfStructs) {
  // The struct writer reaches no element of an array of structs, inline in
  // its struct, whose stride it does not compute.
  EXPECT_FALSE(
      parseFlatbufferRequest(schema_, "put nested.structs[0].a 2").has_value());
}

// A struct put writes what its payload names, or is refused: one that would
// write nothing, or drop part of what it was given, is not served.
TEST_F(StructPutTest, RefusesAStructPayloadThatWritesNothing) {
  for (const auto* request : {
           "put scalars {}",
           R"(put scalars {"zzz": 2})",
           "put scalars.i32_array []",
           "put nested.inner {}",
           R"(put nested {"inner": {}})",
           R"(put nested {"inner": {"arr": []}})",
           "patch { put scalars {} }",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
}

TEST_F(StructPutTest, RefusesAMapNamingAMemberTheStructDoesNotDeclare) {
  // An unknown key is a misspelt member, which the caller should hear about
  // rather than have dropped.
  EXPECT_FALSE(parses(R"(put scalars {"i16": 40, "zzz": 1})"));
  EXPECT_FALSE(parses(R"(put scalars {"zzz": 1, "i16": 40})"));
  EXPECT_FALSE(parses(R"(put nested {"inner": {"a": 1, "zzz": 2}})"));
  EXPECT_TRUE(parses(R"(put scalars {"i16": 40})"));
}

TEST_F(StructPutTest, RefusesAnArrayLongerThanItsDeclaredLength) {
  EXPECT_FALSE(parses("put scalars.i32_array [1,2,3,4,5,6,7,8,9,10,11]"));
  EXPECT_FALSE(parses("put nested.inner.arr [1,2,3,4]"));
  EXPECT_FALSE(parses(R"(put nested {"inner": {"arr": [1,2,3,4]}})"));
  EXPECT_TRUE(parses("put scalars.i32_array [1,2,3,4,5,6,7,8,9,10]"));
}

TEST_F(StructPutTest, RefusesAMapWhoseMemberValueWritesNothing) {
  // The members beside the empty one are not written on their own.
  for (const auto* request : {
           R"(put nested {"inner": {}, "tail": 77})",
           R"(put nested {"inner": {"arr": []}, "tail": 77})",
           R"(put nested {"inner": {"arr": [1,2,3,4]}, "tail": 77})",
           R"(put nested {"inner": {"zzz": 1}, "tail": 77})",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
}

TEST_F(StructPutTest, RefusesAnArrayOfStructsNamedInAMap) {
  // The stride for a struct element is its byte size, which `GetTypeSize`
  // does not answer, so nothing writes one.
  EXPECT_FALSE(parses(R"(put nested {"structs": [{"a": 2}]})"));
  EXPECT_FALSE(parses(R"(put nested {"structs": [{"a": 2}], "tail": 3})"));
}

// A member named in a MAP is checked by the struct it is in: the payload is
// parsed before anything says which key goes to which type.
TEST_F(StructPutTest, RefusesAWrongKindValueForAScalarMemberInAMap) {
  for (const auto* request :
       {R"(put scalars {"i8": [1,2,3]})", R"(put scalars {"i8": "hello"})",
        R"(put scalars {"i8": "7"})", R"(put scalars {"i8": {"q": 1}})",
        R"(put nested {"inner": 5})", R"(put nested {"inner": {"arr": 5}})",
        R"(put nested {"inner": {"arr": {"a": 1}}})"}) {
    EXPECT_FALSE(parses(request)) << request;
  }
}

TEST_F(StructPutTest, StillTakesEveryScalarKindForAMemberInAMap) {
  // The check must not refuse the kinds a scalar member does take.
  auto result = applyRequestTo(
      GetBuffer(R"({"i32": 10})"),
      R"(put scalars {"b": true, "i8": 3, "f64": 1.5, "ui64": 9})");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_TRUE(ts->scalars()->b());
  EXPECT_EQ(ts->scalars()->i8(), 3);
  EXPECT_DOUBLE_EQ(ts->scalars()->f64(), 1.5);
  EXPECT_EQ(ts->scalars()->ui64(), 9U);
}

// A path is resolved to the field, element or member its text names, or the
// request is refused: never to another element or member, nor to a field the
// apply does not write.
class PathResolutionTest : public BufferRequestTest {
 protected:
  /// A buffer storing `i32` as 7 and `i32_vector` as 0, 1, ..., `size` - 1.
  ///
  /// @param size Number of elements in the vector.
  std::vector<uint8_t> withCountingVector(size_t size) {
    auto json = std::string{R"({"i32": 7, "i32_vector": [)"};
    for (size_t i = 0; i < size; i++) {
      json += (i == 0 ? "" : ",") + std::to_string(i);
    }
    return GetBuffer(json + "]}");
  }
};

TEST_F(PathResolutionTest, PutsAnElementAboveSixteenBits) {
  auto result = applyRequestTo(GetBuffer(R"({"i32_vector": [1, 2]})"),
                               "put i32_vector[70000] 5");
  const auto* vector = matcher_test::GetTestSchema(result.data())->i32_vector();
  ASSERT_NE(vector, nullptr);
  ASSERT_EQ(vector->size(), 70001U);
  EXPECT_EQ(vector->Get(70000), 5);
  // 70000 truncated to 16 bits, which must stay untouched.
  EXPECT_EQ(vector->Get(4464), 0);
  EXPECT_EQ(vector->Get(1), 2);
}

TEST_F(PathResolutionTest, PutsAFieldOfAnElementAboveSixteenBits) {
  auto result =
      applyRequestTo(GetBuffer("{}"), "put object_vector[65537].i8 9");
  const auto* vector =
      matcher_test::GetTestSchema(result.data())->object_vector();
  ASSERT_NE(vector, nullptr);
  ASSERT_EQ(vector->size(), 65538U);
  EXPECT_EQ(vector->Get(65537)->i8(), 9);
  EXPECT_EQ(vector->Get(1)->i8(), 0);
}

TEST_F(PathResolutionTest, DeletesAnElementAboveSixteenBits) {
  auto result =
      applyRequestTo(withCountingVector(65540), "delete i32_vector[65537]");
  const auto* vector = matcher_test::GetTestSchema(result.data())->i32_vector();
  ASSERT_NE(vector, nullptr);
  ASSERT_EQ(vector->size(), 65539U);
  EXPECT_EQ(vector->Get(1), 1);
  EXPECT_EQ(vector->Get(65536), 65536);
  EXPECT_EQ(vector->Get(65537), 65538);
}

TEST_F(PathResolutionTest, RefusesAnIndexThatIsNotANonNegativeInteger) {
  // Unsigned, or a negative index would wrap to the top of the range.
  EXPECT_FALSE(parses("put i32_vector[-1] 5"));
  EXPECT_FALSE(parses("delete i32_vector[-1]"));
  EXPECT_FALSE(parses("put i32_vector[+1] 5"));
  EXPECT_FALSE(parses("put i32_vector[] 5"));
  EXPECT_FALSE(parses("put i32_vector[4294967296] 5"));
}

TEST_F(PathResolutionTest, RefusesAPutGrowingAVectorPastWhatAFlatbufferHolds) {
  // Each vector would need more bytes than a flatbuffer can address.
  EXPECT_FALSE(parses("put i32_vector[600000000] 5"));
  EXPECT_FALSE(parses(R"(put string_vector[200000000] "a")"));
  EXPECT_FALSE(parses("put object_vector[4000000000].i8 1"));
  // Exactly the most a flatbuffer holds as four-byte elements, with no room
  // for the table around them.
  EXPECT_FALSE(parses("put i32_vector[536870910] 5"));
  EXPECT_TRUE(parses("put i32_vector[100000000] 5"));
  // Removing one asks for nothing to be built.
  EXPECT_TRUE(parses("delete i32_vector[4000000000]"));
}

TEST_F(PathResolutionTest, PutsASparseUnionMember) {
  auto result =
      applyRequestTo(GetBuffer("{}"), R"(put sparse.Integer {"value": 9})");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_EQ(ts->sparse_type(), matcher_test::Sparse::Integer);
  ASSERT_NE(ts->sparse_as_Integer(), nullptr);
  EXPECT_EQ(ts->sparse_as_Integer()->value(), 9);
}

TEST_F(PathResolutionTest, PutsAFieldOfAStoredSparseUnionMember) {
  auto result =
      applyRequestTo(GetBuffer(R"({"sparse_type": "Fraction", "sparse": )"
                               R"({"numerator": 1, "denominator": 2}})"),
                     "put sparse.Fraction.denominator 4");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_EQ(ts->sparse_type(), matcher_test::Sparse::Fraction);
  ASSERT_NE(ts->sparse_as_Fraction(), nullptr);
  EXPECT_EQ(ts->sparse_as_Fraction()->numerator(), 1);
  EXPECT_EQ(ts->sparse_as_Fraction()->denominator(), 4);
}

TEST_F(PathResolutionTest, SwitchesASparseUnionMember) {
  auto result =
      applyRequestTo(GetBuffer(R"({"sparse_type": "Fraction", "sparse": )"
                               R"({"numerator": 1, "denominator": 2}})"),
                     "put sparse.Integer.value 9");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_EQ(ts->sparse_type(), matcher_test::Sparse::Integer);
  ASSERT_NE(ts->sparse_as_Integer(), nullptr);
  EXPECT_EQ(ts->sparse_as_Integer()->value(), 9);
}

TEST_F(PathResolutionTest, DeletesThroughASparseUnionMember) {
  const auto initial = GetBuffer(R"({"i32": 7, "sparse_type": "Fraction", )"
                                 R"("sparse": {"numerator": 1, )"
                                 R"("denominator": 2}})");
  auto result = applyRequestTo(initial, "delete sparse.Fraction.numerator");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_EQ(ts->sparse_type(), matcher_test::Sparse::Fraction);
  ASSERT_NE(ts->sparse_as_Fraction(), nullptr);
  EXPECT_EQ(ts->sparse_as_Fraction()->numerator(), 0);
  EXPECT_EQ(ts->sparse_as_Fraction()->denominator(), 2);

  result = applyRequestTo(initial, "delete sparse.Fraction");
  ts = matcher_test::GetTestSchema(result.data());
  EXPECT_EQ(ts->sparse_type(), matcher_test::Sparse::NONE);
  EXPECT_EQ(ts->sparse(), nullptr);
  EXPECT_EQ(ts->i32(), 7);
}

TEST_F(PathResolutionTest, PadsASparseUnionVectorWithItsFirstMember) {
  auto result =
      applyRequestTo(GetBuffer("{}"), "put sparse_vector[1].Integer.value 7");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->sparse_vector_type(), nullptr);
  ASSERT_NE(ts->sparse_vector(), nullptr);
  ASSERT_EQ(ts->sparse_vector_type()->size(), 2U);
  EXPECT_EQ(ts->sparse_vector_type()->Get(0), matcher_test::Sparse::Fraction);
  EXPECT_EQ(ts->sparse_vector_type()->Get(1), matcher_test::Sparse::Integer);
  EXPECT_EQ(ts->sparse_vector()->GetAs<matcher_test::Integer>(1)->value(), 7);
}

TEST_F(PathResolutionTest, EditsAndDeletesSparseUnionVectorElements) {
  const auto initial =
      GetBuffer(R"({"sparse_vector_type": ["Integer", "Fraction"], )"
                R"("sparse_vector": [{"value": 1}, )"
                R"({"numerator": 3, "denominator": 4}]})");
  auto result =
      applyRequestTo(initial, "put sparse_vector[1].Fraction.numerator 8");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_EQ(ts->sparse_vector_type()->Get(1), matcher_test::Sparse::Fraction);
  EXPECT_EQ(ts->sparse_vector()->GetAs<matcher_test::Fraction>(1)->numerator(),
            8);
  EXPECT_EQ(
      ts->sparse_vector()->GetAs<matcher_test::Fraction>(1)->denominator(), 4);
  EXPECT_EQ(ts->sparse_vector()->GetAs<matcher_test::Integer>(0)->value(), 1);

  result = applyRequestTo(initial, "delete sparse_vector[0].Integer.value");
  ts = matcher_test::GetTestSchema(result.data());
  ASSERT_EQ(ts->sparse_vector_type()->Get(0), matcher_test::Sparse::Integer);
  EXPECT_EQ(ts->sparse_vector()->GetAs<matcher_test::Integer>(0)->value(), 0);

  result = applyRequestTo(initial, "delete sparse_vector[0].Integer");
  ts = matcher_test::GetTestSchema(result.data());
  ASSERT_EQ(ts->sparse_vector_type()->size(), 1U);
  ASSERT_EQ(ts->sparse_vector()->size(), 1U);
  EXPECT_EQ(ts->sparse_vector_type()->Get(0), matcher_test::Sparse::Fraction);
  EXPECT_EQ(ts->sparse_vector()->GetAs<matcher_test::Fraction>(0)->numerator(),
            3);
}

TEST_F(PathResolutionTest, RefusesAPathNamingADiscriminator) {
  // A union's discriminator is written only from the union beside it, so a
  // request naming one would write nothing.
  EXPECT_FALSE(parses("put number_type 2"));
  EXPECT_FALSE(parses("put number_vector_type [1]"));
  EXPECT_FALSE(parses("put number_vector_type[0] 2"));
  EXPECT_FALSE(parses("delete number_type"));
  EXPECT_FALSE(parses("delete number_vector_type"));
  EXPECT_FALSE(parses("delete number_vector_type[0]"));
  EXPECT_FALSE(parses("put object.number_type 2"));
  EXPECT_FALSE(parses("patch { put number_type 1 }"));
  EXPECT_FALSE(parses("patch object { delete number_type }"));
}

TEST_F(PathResolutionTest, RefusesAPutOrPatchStoppingAtAUnion) {
  // Nothing says which member a payload is.
  EXPECT_FALSE(parses(R"(put number {"value": 1})"));
  EXPECT_FALSE(parses(R"(put number_vector[0] {"value": 1})"));
  EXPECT_FALSE(parses("patch number { put value 1 }"));
  EXPECT_FALSE(parses("patch number_vector[0] { put value 1 }"));
}

TEST_F(PathResolutionTest, DeletesAWholeUnion) {
  const auto initial = GetBuffer(
      R"({"i32": 7, "number_type": "Integer", "number": {"value": 5}})");
  auto result = applyRequestTo(initial, "delete number");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_EQ(ts->number_type(), matcher_test::Number::NONE);
  EXPECT_EQ(ts->number(), nullptr);
  EXPECT_EQ(ts->i32(), 7);

  EXPECT_EQ(outcomeOf(GetBuffer(R"({"i32": 7})"), "delete number"),
            ApplyOutcome::NotStored);
}

TEST_F(PathResolutionTest, DeletesAWholeUnionVectorElement) {
  auto result = applyRequestTo(
      GetBuffer(R"({"number_vector_type": ["Integer", "Fraction"], )"
                R"("number_vector": [{"value": 1}, {"numerator": 3}]})"),
      "delete number_vector[0]");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->number_vector_type(), nullptr);
  ASSERT_EQ(ts->number_vector_type()->size(), 1U);
  ASSERT_EQ(ts->number_vector()->size(), 1U);
  EXPECT_EQ(ts->number_vector_type()->Get(0), matcher_test::Number::Fraction);
  EXPECT_EQ(ts->number_vector()->GetAs<matcher_test::Fraction>(0)->numerator(),
            3);
}

TEST_F(PathResolutionTest, FindsNothingStoredForADeleteNamingAnotherMember) {
  // The text names a Fraction the buffer does not hold, so there is nothing
  // to remove; the Integer it does hold is not it.
  const auto initial = GetBuffer(
      R"({"number_type": "Integer", "number": {"value": 5}, )"
      R"("number_vector_type": ["Integer"], "number_vector": [{"value": 6}]})");
  for (const auto* request :
       {"delete number.Fraction", "delete number.Fraction.numerator",
        "delete number_vector[0].Fraction",
        "delete number_vector[0].Fraction.numerator"}) {
    EXPECT_EQ(outcomeOf(initial, request), ApplyOutcome::NotStored) << request;
  }
}

TEST_F(PathResolutionTest, RefusesAnIndexPastAFixedLengthArray) {
  // An array cannot grow, so the element named does not exist.
  EXPECT_FALSE(parses("put scalars.i32_array[10] 1"));
  EXPECT_FALSE(parses("put scalars.i32_array[99] 1"));
  EXPECT_FALSE(parses("put nested.inner.arr[3] 1"));
  EXPECT_FALSE(parses("delete scalars.i32_array[99]"));
  EXPECT_TRUE(parses("put scalars.i32_array[9] 1"));
}

TEST_F(PathResolutionTest, RefusesAnElementOfAnArrayOfStructs) {
  EXPECT_FALSE(parses("put nested.structs[0].a 2"));
  EXPECT_FALSE(parses(R"(put nested.structs[0] {"a": 2})"));
  EXPECT_FALSE(parses(R"(put nested.structs [{"a": 2}])"));
}

TEST_F(PathResolutionTest, RefusesAPathContinuingPastAWholeVector) {
  // A whole vector of tables or structs names its element type for the
  // payload, but a field after it would be read as an element index.
  EXPECT_FALSE(parses("put object_vector.i8 5"));
  EXPECT_FALSE(parses("delete object_vector.i8"));
  EXPECT_FALSE(parses("delete struct_vector.i8"));
  EXPECT_TRUE(parses("delete object_vector[0].i8"));
}

TEST_F(PathResolutionTest, RefusesAnIndexIntoWhatIsNotAVectorOrArray) {
  // A bracket left after the path would be parsed as the payload.
  EXPECT_FALSE(parses("put i8[0] 1"));
  EXPECT_FALSE(parses("delete i8[0]"));
  EXPECT_FALSE(parses("put i32_vector[0][1] 5"));
  EXPECT_FALSE(parses("put object[0].i8 5"));
}

TEST_F(PathResolutionTest, RefusesTextAfterTheRequest) {
  // Only the first operation is applied, so anything after it is refused.
  EXPECT_FALSE(parses("delete i8 i16"));
  EXPECT_FALSE(parses("put i8 5 6"));
  EXPECT_FALSE(parses("patch { put i8 1 } delete i16"));
  EXPECT_TRUE(parses("delete i8 "));
  EXPECT_TRUE(parses("put i8 5\n"));
}

TEST(RequestInspection, SplitsBorrowedTextAtTokenBoundaries) {
  constexpr std::string_view text = "put players[2].name  \"new name\" \n";
  const auto parts = fbrequest::split(text);
  ASSERT_TRUE(parts);
  EXPECT_EQ(parts->operation, serialized::Operation::Put);
  EXPECT_EQ(parts->path, "players[2].name");
  EXPECT_EQ(parts->value, "\"new name\"");
  EXPECT_EQ(parts->path.data(), text.data() + 4);
  EXPECT_TRUE(fbrequest::split("patch {put x 1}"));
  EXPECT_TRUE(fbrequest::split("delete x"));
  for (auto bad : {"deletex", "delete x y", "put a[2]5", "put x", "put .x 2",
                   "put x[2]. 5", "patch x"})
    EXPECT_FALSE(fbrequest::split(bad)) << bad;
}

// A union may hold a struct in a schema generated for C++ alone. The apply
// reads every member as a table, so a path into one is refused.
TEST(UnionStructMemberTest, RefusesAPathIntoAStructMember) {
  auto options = flatbuffers::IDLOptions{};
  options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser{options};
  ASSERT_TRUE(parser.Parse(R"fbs(
    table T { x: int32; }
    struct S { a: int32; }
    union U { T, S }
    table Root { u: U; }
    root_type Root;
  )fbs"))
      << parser.error_;
  parser.Serialize();
  const auto* schema =
      reflection::GetSchema(parser.builder_.GetBufferPointer());
  EXPECT_FALSE(parseFlatbufferRequest(schema, R"(put u.S {"a": 1})"));
  EXPECT_FALSE(parseFlatbufferRequest(schema, "put u.S.a 1"));
  EXPECT_FALSE(parseFlatbufferRequest(schema, "delete u.S.a"));
  EXPECT_TRUE(parseFlatbufferRequest(schema, "put u.T.x 1"));
  EXPECT_TRUE(parseFlatbufferRequest(schema, "delete u"));
}

// A stored struct member is copied as its bytes, not read as a table.
TEST(UnionStructMemberTest, KeepsAStoredStructMember) {
  auto options = flatbuffers::IDLOptions{};
  options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser{options};
  ASSERT_TRUE(parser.Parse(R"fbs(
    table T { x: int32; }
    struct S { a: int32; b: int64; }
    union U { T, S }
    table Root { u: U; i: int32; us: [U]; }
    root_type Root;
  )fbs"))
      << parser.error_;
  parser.Serialize();
  const auto bfbs = std::vector<uint8_t>(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  const auto* schema = reflection::GetSchema(bfbs.data());
  ASSERT_TRUE(parser.Parse(
      R"json({"u_type": "S", "u": {"a": 5, "b": 6}, "i": 1,
              "us_type": ["S", "T"], "us": [{"a": 7, "b": 8}, {"x": 9}]})json"))
      << parser.error_;
  const auto initial = std::vector<uint8_t>(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());

  for (const auto* text : {"put i 2", "delete i", "delete us[1].T.x"}) {
    auto request = parseFlatbufferRequest(schema, text);
    ASSERT_TRUE(request.has_value()) << text;
    flatbuffers::FlatBufferBuilder fbb;
    finishApplied(fbb, schema, flatbuffers::GetAnyRoot(initial.data()),
                  flatbuffers::GetRoot<serialized::Request>(request->data()));
    const auto& root = *flatbuffers::GetAnyRoot(fbb.GetBufferPointer());
    const auto* rootDef = schema->root_table();
    const auto* u = rootDef->fields()->LookupByKey("u");
    const auto* member = flatbuffers::GetFieldT(root, *u);
    ASSERT_NE(member, nullptr) << text;
    const auto* bytes = reinterpret_cast<const uint8_t*>(member);
    int32_t a = 0;
    int64_t b = 0;
    std::memcpy(&a, bytes, sizeof(a));
    std::memcpy(&b, bytes + 8, sizeof(b));
    EXPECT_EQ(a, 5) << text;
    EXPECT_EQ(b, 6) << text;

    const auto* us = rootDef->fields()->LookupByKey("us");
    const auto* elements = flatbuffers::GetFieldAnyV(root, *us);
    ASSERT_NE(elements, nullptr) << text;
    ASSERT_EQ(elements->size(), 2U) << text;
    const auto* first = reinterpret_cast<const uint8_t*>(
        flatbuffers::GetAnyVectorElemPointer<const flatbuffers::Table>(elements,
                                                                       0));
    std::memcpy(&a, first, sizeof(a));
    std::memcpy(&b, first + 8, sizeof(b));
    EXPECT_EQ(a, 7) << text;
    EXPECT_EQ(b, 8) << text;
  }
}

TEST_F(PathResolutionTest, RefusesAPatchOfWhatAPutCannotWrite) {
  // A patch's operations are puts as well as deletes, and its path is the
  // prefix of theirs, so it takes only a path a put could: one stopping at a
  // whole vector would have each operation's first step read as an index.
  EXPECT_FALSE(parses("patch struct_vector { put i8 1 }"));
  EXPECT_FALSE(parses("patch object_vector { put i8 1 }"));
  EXPECT_FALSE(parses("patch object_vector { delete i8 }"));
  EXPECT_FALSE(parses("patch object_vector[4000000000] { put i8 1 }"));
  EXPECT_TRUE(parses("patch object_vector[3] { put i8 1 }"));
  EXPECT_TRUE(parses("patch struct_vector[0] { put i8 1 }"));
}

// A scalar's value is checked against the scalar it is written as, wherever
// the scalar is: a field, an element of a vector, a member of a struct, an
// element of an array in one, a member named in a struct's map, a member of
// an element of a vector of structs, or an element of a whole vector or
// array.
class ScalarValueTest : public BufferRequestTest {
 protected:
  // Every request writing `value` as the scalar `field` names, at each of the
  // places a scalar is written. `field` is a scalar field of the root table
  // that `ScalarStruct` declares too, and the vector `<field>_vector` holds.
  static std::vector<std::string> everywhere(const std::string& field,
                                             const std::string& value) {
    return {
        "put " + field + " " + value,
        "put " + field + "_vector[0] " + value,
        "put " + field + "_vector[2] " + value,
        "put " + field + "_vector [" + value + "]",
        "put " + field + "_vector [0, " + value + "]",
        "put scalars." + field + " " + value,
        "put scalars {\"" + field + "\": " + value + "}",
        "put struct_vector[0]." + field + " " + value,
        "put struct_vector[1] {\"" + field + "\": " + value + "}",
        "put object." + field + " " + value,
        "patch { put " + field + " " + value + " }",
    };
  }

  // The requests writing `value` into an element of a fixed-length array of
  // int32, which `ScalarStruct` holds as `i32_array`.
  static std::vector<std::string> intoArray(const std::string& value) {
    return {
        "put scalars.i32_array[1] " + value,
        "put struct_vector[0].i32_array[1] " + value,
        "put scalars.i32_array [" + value + "]",
        "put scalars {\"i32_array\": [1, " + value + "]}",
    };
  }

  void expectRefusedEverywhere(const std::string& field,
                               const std::string& value) {
    for (const auto& request : everywhere(field, value)) {
      EXPECT_FALSE(parses(request)) << request;
    }
  }

  void expectAcceptedEverywhere(const std::string& field,
                                const std::string& value) {
    for (const auto& request : everywhere(field, value)) {
      EXPECT_TRUE(parses(request)) << request;
    }
  }
};

TEST_F(ScalarValueTest, RefusesAValueOfTheWrongKind) {
  for (const auto* field : {"b", "i8", "ui8", "i32", "ui64", "f32", "f64"}) {
    for (const auto* value :
         {"[5]", "[]", R"({"a": 1})", "{}", R"("5")", "null", "nope"}) {
      expectRefusedEverywhere(field, value);
    }
  }
  for (const auto* value : {"[5]", R"({"a": 1})", R"("5")", "true", "1.5"}) {
    for (const auto& request : intoArray(value)) {
      EXPECT_FALSE(parses(request)) << request;
    }
  }
  // An integer takes a whole numeral: not a fraction, an exponent or a bool.
  for (const auto* field : {"i8", "ui16", "i32", "ui64"}) {
    for (const auto* value : {"1.5", "1.0", "1e2", "true", "false"}) {
      expectRefusedEverywhere(field, value);
    }
  }
}

TEST_F(ScalarValueTest, WritesNotAVectorsLengthForAScalar) {
  // A one-element list on a scalar read as the list's length.
  EXPECT_FALSE(parses("put i8 [5]"));
  EXPECT_FALSE(parses("put i8_vector[0] [5, 6]"));
}

TEST_F(ScalarValueTest, RefusesAnIntegerOutOfRangeForItsWidth) {
  const auto cases = std::vector<std::pair<std::string, std::string>>{
      {"i8", "128"},
      {"i8", "-129"},
      {"i8", "300"},
      {"ui8", "256"},
      {"ui8", "-1"},
      {"i16", "32768"},
      {"i16", "-32769"},
      {"ui16", "65536"},
      {"ui16", "-1"},
      {"i32", "2147483648"},
      {"i32", "-2147483649"},
      {"ui32", "4294967296"},
      {"ui32", "-1"},
      {"i64", "9223372036854775808"},
      {"i64", "-9223372036854775809"},
      {"i64", "99999999999999999999999"},
      {"ui64", "18446744073709551616"},
      {"ui64", "-1"},
  };
  for (const auto& [field, value] : cases) {
    expectRefusedEverywhere(field, value);
  }
  for (const auto& request : intoArray("2147483648")) {
    EXPECT_FALSE(parses(request)) << request;
  }
}

TEST_F(ScalarValueTest, WritesEveryIntegerAtTheEdgesOfItsWidth) {
  const auto cases = std::vector<std::pair<std::string, std::string>>{
      {"i8", "-128"},
      {"i8", "127"},
      {"ui8", "255"},
      {"i16", "-32768"},
      {"ui16", "65535"},
      {"i32", "-2147483648"},
      {"ui32", "4294967295"},
      {"i64", "-9223372036854775808"},
      {"i64", "9223372036854775807"},
      {"ui64", "18446744073709551615"},
      {"ui64", "0"},
  };
  for (const auto& [field, value] : cases) {
    expectAcceptedEverywhere(field, value);
  }
  auto result = applyRequestTo(GetBuffer("{}"),
                               R"(patch { put i8 -128 ; put ui8 255 ; )"
                               R"(put i16 -32768 ; put ui32 4294967295 ; )"
                               R"(put i64 -9223372036854775808 })");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_EQ(ts->i8(), -128);
  EXPECT_EQ(ts->ui8(), 255);
  EXPECT_EQ(ts->i16(), -32768);
  EXPECT_EQ(ts->ui32(), 4294967295U);
  EXPECT_EQ(ts->i64(), INT64_MIN);
}

TEST_F(ScalarValueTest, WritesTheWholeUnsigned64BitRange) {
  constexpr auto kTop = uint64_t{18446744073709551615U};
  constexpr auto kPastSigned = uint64_t{9223372036854775808U};
  // Each answer reads the last result, which the next call replaces.
  auto kept = flatbuffers::DetachedBuffer{};
  auto ts = [&](const char* request) {
    kept = applyRequestTo(GetBuffer(R"({"ui64_vector": [1, 2]})"), request);
    return matcher_test::GetTestSchema(kept.data());
  };
  EXPECT_EQ(ts("put ui64 18446744073709551615")->ui64(), kTop);
  EXPECT_EQ(ts("put ui64 9223372036854775808")->ui64(), kPastSigned);
  EXPECT_EQ(ts("put object.ui64 18446744073709551615")->object()->ui64(), kTop);
  EXPECT_EQ(ts("put scalars.ui64 18446744073709551615")->scalars()->ui64(),
            kTop);
  EXPECT_EQ(
      ts(R"(put scalars {"ui64": 18446744073709551615})")->scalars()->ui64(),
      kTop);
  EXPECT_EQ(
      ts("put ui64_vector[1] 18446744073709551615")->ui64_vector()->Get(1),
      kTop);
  EXPECT_EQ(
      ts("put ui64_vector[3] 18446744073709551615")->ui64_vector()->Get(3),
      kTop);
  const auto* whole =
      ts("put ui64_vector [18446744073709551615, 9223372036854775808, 5]")
          ->ui64_vector();
  ASSERT_EQ(whole->size(), 3U);
  EXPECT_EQ(whole->Get(0), kTop);
  EXPECT_EQ(whole->Get(1), kPastSigned);
  EXPECT_EQ(whole->Get(2), 5U);
  EXPECT_EQ(
      ts(R"(put object {"ui64": 18446744073709551615})")->object()->ui64(),
      kTop);
  EXPECT_EQ(ts(R"(put object_vector [{"ui64": 18446744073709551615}])")
                ->object_vector()
                ->Get(0)
                ->ui64(),
            kTop);
}

TEST_F(ScalarValueTest, RefusesTextAfterAValue) {
  for (const auto* request : {
           "put i32 5abc",
           "put i32 5 6",
           "put i32 5,",
           "put i32 5]",
           "put i32 0x10g",
           "put f32 1.5f",
           "put b truest",
           "put i32_vector [1] 2",
           "put i32_vector [1 2]",
           R"(put scalars {"i8": 1} 2)",
           R"(put scalars {"i8": 1 "i16": 2})",
           R"(put string "a" "b")",
           "patch { put i32 5abc }",
           "patch { put i32 5 6 }",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
  EXPECT_TRUE(parses("patch { put i32 5 ; put i8 6 }"));
  EXPECT_TRUE(parses("put i32_vector [1, 2, ]"));
}

TEST_F(ScalarValueTest, ReadsAHexIntegerAgainstItsWidthToo) {
  auto result = applyRequestTo(GetBuffer("{}"),
                               "patch { put i32 0x10 ; put i8 -0x80 ; "
                               "put ui64 0xFFFFFFFFFFFFFFFF }");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_EQ(ts->i32(), 16);
  EXPECT_EQ(ts->i8(), -128);
  EXPECT_EQ(ts->ui64(), uint64_t{18446744073709551615U});
  expectRefusedEverywhere("i8", "0x80");
  expectRefusedEverywhere("ui64", "0x10000000000000000");
  expectRefusedEverywhere("i32", "0x");
}

TEST_F(ScalarValueTest, RefusesAFiniteFloatPastWhatAFloat32Holds) {
  for (const auto* value : {"1e39", "-1e39", "3.5e38"}) {
    for (const auto& request : everywhere("f32", value)) {
      EXPECT_FALSE(parses(request)) << request;
    }
  }
  // A double literal past a double's range is no finite number either.
  expectRefusedEverywhere("f64", "1e309");
  // A numeral that rounds to the largest float32 is that float.
  auto result = applyRequestTo(GetBuffer("{}"), "put f32 3.4028235e38");
  EXPECT_EQ(matcher_test::GetTestSchema(result.data())->f32(),
            std::numeric_limits<float>::max());
  expectAcceptedEverywhere("f64", "1e300");
}

TEST_F(ScalarValueTest, WritesInfinitiesAndNotANumber) {
  for (const auto* field : {"f32", "f64"}) {
    for (const auto* value : {"inf", "-inf", "+inf", "infinity", "nan"}) {
      expectAcceptedEverywhere(field, value);
    }
  }
  auto result = applyRequestTo(GetBuffer("{}"),
                               "patch { put f32 -inf ; put f64 nan ; "
                               "put scalars.f32 inf }");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_TRUE(std::isinf(ts->f32()) and ts->f32() < 0);
  EXPECT_TRUE(std::isnan(ts->f64()));
  EXPECT_TRUE(std::isinf(ts->scalars()->f32()));
  // An integer is a float's value too.
  EXPECT_EQ(matcher_test::GetTestSchema(
                applyRequestTo(GetBuffer("{}"), "put f32 3").data())
                ->f32(),
            3.0F);
  // And not for an integer.
  expectRefusedEverywhere("i32", "inf");
  expectRefusedEverywhere("i32", "nan");
}

TEST_F(ScalarValueTest, TakesTrueFalseZeroOrOneForABool) {
  for (const auto* value : {"true", "false", "0", "1"}) {
    expectAcceptedEverywhere("b", value);
  }
  for (const auto* value : {"2", "-1", "0.5", "1.0", R"("true")", "True"}) {
    expectRefusedEverywhere("b", value);
  }
  auto result =
      applyRequestTo(GetBuffer("{}"), "patch { put b 1 ; put scalars.b true }");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_TRUE(ts->b());
  EXPECT_TRUE(ts->scalars()->b());
}

TEST_F(ScalarValueTest, ChecksAnEnumsOrdinalAgainstItsWidth) {
  // Color is a ubyte.
  EXPECT_FALSE(parses("put color 256"));
  EXPECT_FALSE(parses("put color -1"));
  EXPECT_FALSE(parses("put color_vector [4, 256]"));
  EXPECT_TRUE(parses("put color 255"));
}

TEST_F(ScalarValueTest, RefusesAWrongKindForAStringOrAVectorOfStrings) {
  for (const auto* request :
       {"put string 5", "put string [\"a\"]", "put string_vector [1]",
        "put string_vector[0] 5", "put string_vector \"a\"", "put i32_vector 5",
        R"(put i32_vector {"a": 1})"}) {
    EXPECT_FALSE(parses(request)) << request;
  }
}

TEST_F(ScalarValueTest, ReadsStringEscapes) {
  // Spelt with doubled backslashes: a raw string still reads a universal
  // character name.
  auto result = applyRequestTo(
      GetBuffer("{}"),
      "put string \"a\\\"b\\\\c\\n\\t\\u00e9\\ud83d\\ude00/\\/\"");
  const auto* string = matcher_test::GetTestSchema(result.data())->string();
  ASSERT_NE(string, nullptr);
  EXPECT_EQ(string->str(), "a\"b\\c\n\t\xc3\xa9\xf0\x9f\x98\x80//");
  EXPECT_FALSE(parses("put string \"\\ud83d\""));
  EXPECT_FALSE(parses("put string \"\\q\""));
  EXPECT_FALSE(parses("put string \"open"));
}

TEST_F(HandBuiltTest, RefusesAScalarPayloadOutOfItsFieldsRange) {
  const auto initial = withUnion(kInteger);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("i8")}, flexPayload("300")),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("ui8")}, flexPayload("-1")),
            ApplyOutcome::Refused);
  EXPECT_EQ(
      putOutcome(initial, {fieldOffset("i8_vector")}, flexPayload("[1, 300]")),
      ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("b")}, flexPayload("2")),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("f32")}, flexPayload("1e39")),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("i8")}, flexPayload("[5]")),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("i8")}, flexPayload("127")),
            ApplyOutcome::Applied);
}

TEST_F(ScalarValueTest, ChecksAValueAgainstTheArrayElementItIsWrittenAs) {
  constexpr auto kTop = uint64_t{18446744073709551615U};
  for (const auto* request : {
           "put wide.ui64_array[1] 18446744073709551615",
           "put wide.ui64_array [18446744073709551615, 9223372036854775808]",
           R"(put wide {"ui64_array": [18446744073709551615]})",
       }) {
    auto result = applyRequestTo(GetBuffer("{}"), request);
    const auto* wide = matcher_test::GetTestSchema(result.data())->wide();
    ASSERT_NE(wide, nullptr) << request;
    EXPECT_TRUE(wide->ui64_array()->Get(0) == kTop
                or wide->ui64_array()->Get(1) == kTop)
        << request;
  }
  for (const auto* request : {
           "put wide.ui64_array[0] 18446744073709551616",
           "put wide.ui64_array[0] -1",
           "put wide.ui64_array [1.5]",
           "put wide.b_array[0] 2",
           "put wide.b_array [true, 0.5]",
           R"(put wide {"b_array": ["true"]})",
           "put wide.f32_array[0] 1e39",
           "put wide.f32_array [1, [2]]",
           R"(put wide {"f32_array": [-1e39]})",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
  for (const auto* request :
       {"put wide.b_array [true, 0]", "put wide.f32_array [inf, nan]",
        "put wide.f32_array[1] 3"}) {
    EXPECT_TRUE(parses(request)) << request;
  }
}

TEST_F(ScalarValueTest, WritesAnIntegerPastBoth64BitRangesAsAFloat) {
  // A double holds it, so a float takes it; an integer does not.
  auto result = applyRequestTo(GetBuffer("{}"),
                               "patch { put f64 18446744073709551616 ; "
                               "put f32 -9223372036854775809 }");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_DOUBLE_EQ(ts->f64(), 18446744073709551616.0);
  EXPECT_FLOAT_EQ(ts->f32(), -9223372036854775809.0F);
  EXPECT_FALSE(parses("put ui64 18446744073709551616"));
  EXPECT_FALSE(parses("put f64 0x10000000000000000"));
}

TEST_F(ScalarValueTest, ReadsAFloatTooSmallForItsTypeAsTheNearestItHolds) {
  auto result = applyRequestTo(GetBuffer("{}"),
                               "patch { put f64 1e-400 ; put f32 1e-50 }");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_EQ(ts->f64(), 0.0);
  EXPECT_EQ(ts->f32(), 0.0F);
}

// What the value reader takes, as the FlatBuffers JSON parser takes it.
TEST_F(ScalarValueTest, ReadsTheSpellingsAJsonValueMayTake) {
  auto result = applyRequestTo(
      GetBuffer("{}"),
      "patch { put i32 +5 ; put f32 .5 ; put f64 -.5e1 ; put ui8 0x0F ; "
      "put string 'it\\'s \\x41\\/' ; put scalars {i8: 3, 'i16': 4,} ; "
      "put i32_vector [\n 1 ,\t2\n] }");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  EXPECT_EQ(ts->i32(), 5);
  EXPECT_EQ(ts->f32(), 0.5F);
  EXPECT_EQ(ts->f64(), -5.0);
  EXPECT_EQ(ts->ui8(), 15);
  ASSERT_NE(ts->string(), nullptr);
  EXPECT_EQ(ts->string()->str(), "it's A/");
  ASSERT_NE(ts->scalars(), nullptr);
  EXPECT_EQ(ts->scalars()->i8(), 3);
  EXPECT_EQ(ts->scalars()->i16(), 4);
  ASSERT_NE(ts->i32_vector(), nullptr);
  EXPECT_EQ(ts->i32_vector()->size(), 2U);
  // A trailing point makes a float, which an integer does not take.
  EXPECT_TRUE(parses("put f64 1."));
  EXPECT_FALSE(parses("put i16 1."));
}

TEST_F(ScalarValueTest, RefusesWhatIsNoValue) {
  for (const auto* request : {
           "put i32_vector [,]",
           "put i32_vector [1,,2]",
           R"(put scalars {"i8": 1, "i8": 2})",
           R"(put scalars {i8 1})",
           "put string \"\\udc00\"",
           "put string \"\\ud83d\\u0041\"",
           "put string \"a\tb\"",
           "put string \"\xff\"",
           "put string \"\xc3\"",
           "put i64 -0x8000000000000001",
           "put f64 1e",
           "put f64 1e+",
           "put f64 1..5",
           "put f64 -",
           "put f64 .",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
  EXPECT_TRUE(parses("put i64 -0x8000000000000000"));
  EXPECT_TRUE(parses("put string \"\xc3\xa9\""));
  // Nesting past what the reader allows is refused rather than recursed into.
  EXPECT_FALSE(parses("put i32 " + std::string(100000, '[')));
}

TEST_F(HandBuiltTest, RefusesAScalarPayloadOfAnotherKind) {
  const auto initial = withUnion(kInteger);
  for (const auto* json : {"1.5", "true", "null"}) {
    EXPECT_EQ(putOutcome(initial, {fieldOffset("i32")}, flexPayload(json)),
              ApplyOutcome::Refused)
        << json;
  }
  // An unsigned payload past the signed range, which the FlatBuffers parser
  // cannot spell, is a uint64 and no int64.
  flexbuffers::Builder top;
  top.UInt(uint64_t{18446744073709551615U});
  top.Finish();
  EXPECT_EQ(putOutcome(initial, {fieldOffset("i64")}, top.GetBuffer()),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {fieldOffset("ui64")}, top.GetBuffer()),
            ApplyOutcome::Applied);
}

// A vector of structs holds its elements inline, at the struct's size and
// alignment, with no offset or vtable of its own: a put writes a member of an
// element, an element by a map, or the vector whole, and a delete removes an
// element, each by rebuilding the vector around the bytes it changes.
class StructVectorTest : public BufferRequestTest {
 protected:
  /// `buffer` as text, every struct member included. The comparator the
  /// table tests use compares only whether a struct is stored, so these tests
  /// compare the text the FlatBuffers generator writes for each buffer.
  std::string textOf(const uint8_t* buffer) {
    flatbuffers::Parser parser;
    parser.opts.indent_step = -1;
    EXPECT_TRUE(parser.Deserialize(schema_));
    auto text = std::string{};
    EXPECT_EQ(flatbuffers::GenText(parser, buffer, &text), nullptr);
    return text;
  }

  /// Checks that `request` applies to the buffer `initial` spells and comes
  /// to the buffer `expected` spells.
  void expectEdit(const std::string& initial, std::string_view request,
                  const std::string& expected) {
    const auto result = applyRequestTo(GetBuffer(initial), request);
    EXPECT_EQ(textOf(result.data()), textOf(GetBuffer(expected).data()))
        << request;
  }

  /// A table whose `holder_vector` holds the elements `elements` spells.
  static std::string holders(const std::string& elements) {
    return R"({"holder_vector": [)" + elements + "]}";
  }

  /// A Holder as a map naming every member.
  static std::string holder(int a, std::array<int, 3> arr, int tail) {
    return R"({"inner": {"a": )" + std::to_string(a) + R"(, "arr": [)"
           + std::to_string(arr[0]) + ", " + std::to_string(arr[1]) + ", "
           + std::to_string(arr[2]) + R"(]}, "tail": )" + std::to_string(tail)
           + "}";
  }

  static std::string twoHolders() {
    return holder(1, {1, 2, 3}, 4) + ", " + holder(5, {6, 7, 8}, 9);
  }

  static std::string zeroHolder() { return holder(0, {0, 0, 0}, 0); }
};

TEST_F(StructVectorTest, WritesAMemberOfAnElement) {
  const auto initial = holders(twoHolders());
  expectEdit(
      initial, "put holder_vector[1].tail 10",
      holders(holder(1, {1, 2, 3}, 4) + ", " + holder(5, {6, 7, 8}, 10)));
  expectEdit(
      initial, "put holder_vector[0].inner.a -7",
      holders(holder(-7, {1, 2, 3}, 4) + ", " + holder(5, {6, 7, 8}, 9)));
  expectEdit(
      initial, "put holder_vector[1].inner.arr[2] 70",
      holders(holder(1, {1, 2, 3}, 4) + ", " + holder(5, {6, 7, 70}, 9)));
  // A whole array, or a nested struct by map, as for a struct field: what
  // the value does not reach keeps what it had.
  expectEdit(
      initial, "put holder_vector[0].inner.arr [10, 20]",
      holders(holder(1, {10, 20, 3}, 4) + ", " + holder(5, {6, 7, 8}, 9)));
  expectEdit(initial, R"(put holder_vector[0].inner {"a": 2})",
             holders(holder(2, {1, 2, 3}, 4) + ", " + holder(5, {6, 7, 8}, 9)));
}

TEST_F(StructVectorTest, WritesAMemberPastTheFirstAtItsOwnOffset) {
  auto result = applyRequestTo(
      GetBuffer("{}"),
      "patch { put wide_vector[1] {} ; "
      "put wide_vector[1].ui64_array[1] 18446744073709551614 ; "
      "put wide_vector[1].f32_array[1] 2.5 ; put wide_vector[1].b_array[1] 1 ; "
      "put struct_vector[0].ui64 18446744073709551615 ; "
      "put struct_vector[0].i32_array[9] -2147483648 ; "
      "put struct_vector[0].f64 0.1 }");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->wide_vector(), nullptr);
  ASSERT_EQ(ts->wide_vector()->size(), 2U);
  const auto* wide = ts->wide_vector()->Get(1);
  EXPECT_EQ(wide->ui64_array()->Get(0), 0U);
  EXPECT_EQ(wide->ui64_array()->Get(1), uint64_t{18446744073709551614U});
  EXPECT_FALSE(wide->b_array()->Get(0));
  EXPECT_TRUE(wide->b_array()->Get(1));
  EXPECT_EQ(wide->f32_array()->Get(0), 0.0F);
  EXPECT_EQ(wide->f32_array()->Get(1), 2.5F);
  EXPECT_EQ(ts->wide_vector()->Get(0)->ui64_array()->Get(1), 0U);
  ASSERT_NE(ts->struct_vector(), nullptr);
  ASSERT_EQ(ts->struct_vector()->size(), 1U);
  const auto* scalars = ts->struct_vector()->Get(0);
  EXPECT_EQ(scalars->ui64(), uint64_t{18446744073709551615U});
  EXPECT_EQ(scalars->i32_array()->Get(9), std::numeric_limits<int32_t>::min());
  EXPECT_EQ(scalars->i32_array()->Get(8), 0);
  EXPECT_EQ(scalars->f64(), 0.1);
  EXPECT_EQ(scalars->i64(), 0);
}

TEST_F(StructVectorTest, WritesAnElementByAMapAndKeepsWhatItDoesNotName) {
  const auto initial = holders(twoHolders());
  expectEdit(initial, R"(put holder_vector[1] {"tail": 0})",
             holders(holder(1, {1, 2, 3}, 4) + ", " + holder(5, {6, 7, 8}, 0)));
  expectEdit(initial,
             R"(put holder_vector[0] {"inner": {"arr": [0, 0, 0]}, "tail": 1})",
             holders(holder(1, {0, 0, 0}, 1) + ", " + holder(5, {6, 7, 8}, 9)));
  // A map naming no member names the element, which the buffer stores.
  expectEdit(initial, "put holder_vector[0] {}", initial);
}

TEST_F(StructVectorTest, AppendsAZeroedElement) {
  const auto initial = holders(twoHolders());
  expectEdit(initial, "put holder_vector[2] {}",
             holders(twoHolders() + ", " + zeroHolder()));
  expectEdit(initial, R"(put holder_vector[2] {"tail": 3})",
             holders(twoHolders() + ", " + holder(0, {0, 0, 0}, 3)));
  expectEdit(initial, "put holder_vector[2].inner.arr[1] 3",
             holders(twoHolders() + ", " + holder(0, {0, 3, 0}, 0)));
}

// As every other vector grows: a put naming an index past the end grows the
// vector to reach it, and the elements between are zeroed, as a struct the
// buffer does not store reads.
TEST_F(StructVectorTest, GrowsTheVectorToAnIndexPastItsEnd) {
  const auto initial = holders(twoHolders());
  expectEdit(initial, "put holder_vector[3].tail 3",
             holders(twoHolders() + ", " + zeroHolder() + ", "
                     + holder(0, {0, 0, 0}, 3)));
  expectEdit(initial, "put holder_vector[4] {}",
             holders(twoHolders() + ", " + zeroHolder() + ", " + zeroHolder()
                     + ", " + zeroHolder()));
}

TEST_F(StructVectorTest, StartsAVectorTheBufferDoesNotStore) {
  expectEdit(R"({"i32": 3})", "put holder_vector[0] {}",
             R"({"i32": 3, "holder_vector": [)" + zeroHolder() + "]}");
  expectEdit("{}", "put holder_vector[1].inner.a 2",
             holders(zeroHolder() + ", " + holder(2, {0, 0, 0}, 0)));
  // And the tables on the path to it, as any put creates them.
  expectEdit("{}", "put object.holder_vector[0].tail 1",
             R"({"object": )" + holders(holder(0, {0, 0, 0}, 1)) + "}");
  expectEdit("{}", "put object_vector[1].holder_vector[0] {}",
             R"({"object_vector": [{}, )" + holders(zeroHolder()) + "]}");
}

// The element written is the one the path names, through a vector of tables
// and through a union, in a field and in a vector of unions; the vectors of
// structs beside it are copied as they were.
TEST_F(StructVectorTest, EditsOnlyTheVectorAndElementThePathNames) {
  const auto two = holders(twoHolders());
  expectEdit(
      R"({"object_vector": [)" + two + ", " + two + "]}",
      "put object_vector[1].holder_vector[1].tail 0",
      R"({"object_vector": [)" + two + ", "
          + holders(holder(1, {1, 2, 3}, 4) + ", " + holder(5, {6, 7, 8}, 0))
          + "]}");

  const auto inner = [](const std::string& elements) {
    return R"({"value": 3, "inner_vector": [)" + elements + "]}";
  };
  const auto inUnion = [&](const std::string& elements) {
    return R"({"number_type": "Integer", "number": )" + inner(elements) + "}";
  };
  const auto a1 = std::string{R"({"a": 1, "arr": [1, 2, 3]})"};
  const auto zero = std::string{R"({"a": 0, "arr": [0, 0, 0]})"};
  expectEdit(inUnion(a1), "put number.Integer.inner_vector[0].a 4",
             inUnion(R"({"a": 4, "arr": [1, 2, 3]})"));
  expectEdit(inUnion(a1), "put number.Integer.inner_vector[1] {}",
             inUnion(a1 + ", " + zero));
  expectEdit(inUnion(a1 + ", " + zero), "delete number.Integer.inner_vector[0]",
             inUnion(zero));
  expectEdit(inUnion(a1),
             R"(put number.Integer.inner_vector [{"a": 2, "arr": [3, 4, 5]}])",
             inUnion(R"({"a": 2, "arr": [3, 4, 5]})"));

  const auto inUnionVector = [&](const std::string& second) {
    return R"({"number_vector_type": ["Integer", "Integer"], )"
           R"("number_vector": [)"
           + inner(a1) + ", " + inner(second) + "]}";
  };
  expectEdit(inUnionVector(a1),
             "put number_vector[1].Integer.inner_vector[0].arr[1] 9",
             inUnionVector(R"({"a": 1, "arr": [1, 9, 3]})"));
  expectEdit(inUnionVector(a1), "put number_vector[1].Integer.inner_vector []",
             R"({"number_vector_type": ["Integer", "Integer"], )"
             R"("number_vector": [)"
                 + inner(a1) + R"(, {"value": 3, "inner_vector": []}]})");
}

TEST_F(StructVectorTest, RemovesAnElement) {
  const auto initial = holders(twoHolders());
  expectEdit(initial, "delete holder_vector[0]",
             holders(holder(5, {6, 7, 8}, 9)));
  expectEdit(initial, "delete holder_vector[1]",
             holders(holder(1, {1, 2, 3}, 4)));
  // The last element removed leaves the vector stored, and empty.
  expectEdit(holders(zeroHolder()), "delete holder_vector[0]", holders(""));
}

TEST_F(StructVectorTest, FindsNothingStoredForADeletePastTheEnd) {
  EXPECT_EQ(
      outcomeOf(GetBuffer(holders(twoHolders())), "delete holder_vector[2]"),
      ApplyOutcome::NotStored);
  EXPECT_EQ(outcomeOf(GetBuffer("{}"), "delete holder_vector[0]"),
            ApplyOutcome::NotStored);
  EXPECT_EQ(outcomeOf(GetBuffer("{}"), "delete object.holder_vector[0]"),
            ApplyOutcome::NotStored);
}

TEST_F(StructVectorTest, RefusesADeleteInsideAnElement) {
  for (const auto* request : {
           "delete holder_vector[0].tail",
           "delete holder_vector[0].inner",
           "delete holder_vector[0].inner.a",
           "delete holder_vector[0].inner.arr[1]",
           "patch holder_vector[0] { delete tail }",
           "patch holder_vector[0] { put tail 1 ; delete inner }",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
}

TEST_F(StructVectorTest, PutsAVectorWhole) {
  // Members in any order, values in any spelling the value reader takes.
  expectEdit(holders(twoHolders()),
             R"(put holder_vector [{"tail": -4, "inner": {"arr": [0x10, +2, )"
             R"(3], "a": -128}}, {inner: {a: 127, 'arr': [0, 0, 0]}, )"
             R"(tail: 2147483647},])",
             holders(holder(-128, {16, 2, 3}, -4) + ", "
                     + holder(127, {0, 0, 0}, 2147483647)));
  expectEdit(
      R"({"i32": 1})",
      "put holder_vector [\n  " + holder(1, {2, 3, 4}, 5) + "\n]",
      R"({"i32": 1, "holder_vector": [)" + holder(1, {2, 3, 4}, 5) + "]}");
  expectEdit(
      "{}",
      R"(put marker_vector [{"on": true, "color": 4}, {"on": 0, "color": 5}, )"
      R"({"on": 1, "color": 0}])",
      R"({"marker_vector": [{"on": true, "color": "Green"}, )"
      R"({"on": false, "color": "Blue"}, {"on": true, "color": "Red"}]})");
  expectEdit("{}",
             R"(put wide_vector [{"ui64_array": [18446744073709551615, 0], )"
             R"("b_array": [false, true], "f32_array": [1e1, -0.5]}])",
             R"({"wide_vector": [{"ui64_array": [18446744073709551615, 0], )"
             R"("b_array": [false, true], "f32_array": [10.0, -0.5]}]})");
}

TEST_F(StructVectorTest, StoresAnEmptyArrayAsAnEmptyVector) {
  expectEdit(holders(twoHolders()), "put holder_vector []", holders(""));
  expectEdit("{}", "put holder_vector [ ]", holders(""));
}

// A whole put replaces the elements the buffer stores, so there is no stored
// value for a member it leaves out to keep: each element names every member
// of its struct once, a nested struct every member of its own, and an array
// every element.
TEST_F(StructVectorTest, RefusesAWholeVectorOfAnotherShape) {
  const auto complete = holder(1, {1, 2, 3}, 4);
  const auto withTail = [](const std::string& arr, const std::string& tail) {
    return R"(put holder_vector [{"inner": {"a": 1, "arr": )" + arr
           + R"(}, "tail": )" + tail + "}]";
  };
  const auto wide = [](const std::string& ui64, const std::string& f32) {
    return R"(put wide_vector [{"ui64_array": )" + ui64
           + R"(, "b_array": [true, true], "f32_array": )" + f32 + "}]";
  };
  for (const auto& request : std::vector<std::string>{
           "put holder_vector",
           "put holder_vector {}",
           "put holder_vector " + complete,
           "put holder_vector [1]",
           "put holder_vector [[1, 2]]",
           "put holder_vector [{}]",
           R"(put holder_vector [{"tail": 4}])",
           "put holder_vector [" + complete + R"(, {"tail": 4}])",
           R"(put holder_vector [{"inner": {"a": 1}, "tail": 4}])",
           withTail("[1, 2, 3]", R"(4, "zzz": 5)"),
           withTail("[1, 2, 3]", R"(4, "tail": 5)"),
           // A member's value of the wrong kind or out of its range.
           R"(put holder_vector [{"inner": 1, "tail": 4}])",
           withTail("[1, 2, 3]", R"("4")"),
           withTail("[1, 2, 3]", "1.5"),
           withTail("[1, 2, 3]", "{}"),
           withTail("[1, 2, 3]", "70000000000000000000"),
           R"(put holder_vector [{"inner": {"a": 128, "arr": [1, 2, 3]}, )"
           R"("tail": 4}])",
           // An array of another length.
           withTail("[1, 2]", "4"),
           withTail("[1, 2, 3, 4]", "4"),
           withTail("[]", "4"),
           withTail("1", "4"),
           R"(put marker_vector [{"on": 2, "color": 0}])",
           R"(put marker_vector [{"on": true, "color": "Blue"}])",
           R"(put marker_vector [{"on": true, "color": 256}])",
           wide("[-1, 0]", "[0, 0]"),
           wide("[18446744073709551616, 0]", "[0, 0]"),
           wide("[0, 0]", "[1e39, 0]"),
           wide("[0, 0]", "[infinite, 0]"),
           // Broken punctuation, and text after the value.
           "put holder_vector [" + complete,
           R"(put holder_vector [{"inner": {"a": 1, "arr": [1, 2, 3]} )"
           R"("tail": 4}])",
           "put holder_vector [" + complete + "] []",
           "put holder_vector [" + complete + ",,]",
           // A key holding a NUL is no member's name.
           "put marker_vector [{\"on\\u0000x\": true, \"color\": 0}]",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
}

TEST_F(StructVectorTest, RefusesAnElementValueOfTheWrongKind) {
  for (const auto* request : {
           R"(put holder_vector[0].tail "x")",
           "put holder_vector[0].tail 1.5",
           "put holder_vector[0].tail",
           "put holder_vector[0].tail 1 2",
           "put holder_vector[0].tail 2147483648",
           "put holder_vector[0].inner 1",
           "put holder_vector[0].inner {}",
           "put holder_vector[0].inner.arr 1",
           "put holder_vector[0].inner.arr []",
           "put holder_vector[0].inner.arr [1, 2, 3, 4]",
           "put holder_vector[0].inner.arr[3] 1",
           "put holder_vector[0] 5",
           "put holder_vector[0] [1]",
           R"(put holder_vector[0] {"zzz": 1})",
           R"(put holder_vector[0] {"tail": 1, "zzz": 2})",
           R"(put holder_vector[0] {"tail": 1, "tail": 2})",
           R"(put holder_vector[0] {"inner": {}})",
           "put struct_vector[0].f32 x",
           "put struct_vector[0].f32 1e39",
           "put struct_vector[0].i64 9223372036854775808",
           "put struct_vector[0].ui64 -1",
           "put struct_vector[0].ui64 18446744073709551616",
           "put marker_vector[0].on 2",
           R"(put marker_vector[0].color "Blue")",
           "put marker_vector[0].color 256",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
  for (const auto* request : {
           "put struct_vector[0].f32 nan",
           "put struct_vector[0].f32 -inf",
           "put struct_vector[0].ui64 18446744073709551615",
           "put struct_vector[0].i64 -9223372036854775808",
           "put marker_vector[0].on 1",
           "put marker_vector[0].color 5",
       }) {
    EXPECT_TRUE(parses(request)) << request;
  }
}

// A fixed-length array of structs is not written, at any depth; the members
// beside one are, and so is an element that is created zeroed.
TEST_F(StructVectorTest, WritesNoArrayOfStructsInsideAnElement) {
  for (const auto* request : {
           "put nested_vector[0].structs[0].a 1",
           R"(put nested_vector[0].structs [{"a": 1}])",
           R"(put nested_vector[0] {"structs": [{"a": 1}]})",
           R"(put nested_vector [{"inner": {"a": 1, "arr": [1, 2, 3]}, )"
           R"("structs": [{"a": 1, "arr": [1, 2, 3]}, {"a": 1, "arr": [1, 2, )"
           R"(3]}], "tail": 1}])",
           "put nested_vector [1]",
       }) {
    EXPECT_FALSE(parses(request)) << request;
  }
  auto result = applyRequestTo(
      GetBuffer("{}"),
      "patch { put nested_vector[1] {} ; put nested_vector[1].inner.a 3 ; "
      R"(put nested_vector[0] {"tail": 7} })");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->nested_vector(), nullptr);
  ASSERT_EQ(ts->nested_vector()->size(), 2U);
  EXPECT_EQ(ts->nested_vector()->Get(0)->tail(), 7);
  EXPECT_EQ(ts->nested_vector()->Get(1)->inner().a(), 3);
  EXPECT_EQ(ts->nested_vector()->Get(1)->structs()->Get(1)->a(), 0);
  EXPECT_TRUE(parses("put nested_vector []"));
}

TEST_F(StructVectorTest, PatchesAVectorOfStructs) {
  const auto initial = holders(twoHolders());
  expectEdit(initial, "patch holder_vector[1] { put tail 1 ; put inner.a 2 }",
             holders(holder(1, {1, 2, 3}, 4) + ", " + holder(2, {6, 7, 8}, 1)));
  expectEdit(initial, "patch holder_vector[0].inner { put arr[0] 0 }",
             holders(holder(1, {0, 2, 3}, 4) + ", " + holder(5, {6, 7, 8}, 9)));
  expectEdit(
      initial,
      "patch { put holder_vector [" + zeroHolder()
          + "] ; put holder_vector[1].tail 9 ; delete holder_vector[0] }",
      holders(holder(0, {0, 0, 0}, 9)));
  expectEdit(
      "{}", "patch object { put holder_vector[0] {} ; put i8 1 }",
      R"({"object": {"i8": 1, "holder_vector": [)" + zeroHolder() + "]}}");
  // An empty patch is a copy, wherever it points.
  expectEdit(initial, "patch holder_vector[3] { }", initial);
  // All or nothing: a delete of something not stored writes no put either.
  EXPECT_EQ(outcomeOf(GetBuffer(initial),
                      "patch { put holder_vector[0].tail 1 ; "
                      "delete holder_vector[5] }"),
            ApplyOutcome::NotStored);
}

// A vector of structs is laid out at its struct's alignment from the start
// of the buffer, wherever an edit rebuilds it and wherever a copy places it:
// 16 bytes for a struct forced there, 8 for one holding a 64-bit member.
TEST_F(StructVectorTest, KeepsAVectorAtItsStructsAlignment) {
  const auto initial = GetBuffer(
      R"({"i8": 1, "string": "abc", "aligned_vector": [{"x": 1, "y": 2}, )"
      R"({"x": 5, "y": 6}], "struct_vector": [)"
      + std::string{kStructA} + ", " + kStructB + "]}");
  for (const auto* request : {
           "put aligned_vector[0].y 5",
           "put aligned_vector[2] {}",
           R"(put aligned_vector [{"x": 1, "y": 2}, {"x": 3, "y": 4}])",
           "delete aligned_vector[0]",
           "put struct_vector[1].i8 3",
           "put struct_vector[0] {}",
           "delete struct_vector[0]",
           "put string \"abcde\"",
           "patch { put i16 2 ; put aligned_vector[1].x 3 }",
       }) {
    const auto result = applyRequestTo(initial, request);
    const auto* ts = matcher_test::GetTestSchema(result.data());
    const auto offsetOf = [&](const void* data) {
      return static_cast<const uint8_t*>(data) - result.data();
    };
    ASSERT_NE(ts->aligned_vector(), nullptr) << request;
    EXPECT_EQ(offsetOf(ts->aligned_vector()->Data()) % 16, 0) << request;
    ASSERT_NE(ts->struct_vector(), nullptr) << request;
    EXPECT_EQ(offsetOf(ts->struct_vector()->Data()) % 8, 0) << request;
  }
  const auto result =
      applyRequestTo(initial, R"(put aligned_vector[2] {"x": 7})");
  const auto* aligned =
      matcher_test::GetTestSchema(result.data())->aligned_vector();
  ASSERT_EQ(aligned->size(), 3U);
  EXPECT_EQ(aligned->Get(0)->x(), 1);
  EXPECT_EQ(aligned->Get(1)->y(), 6);
  EXPECT_EQ(aligned->Get(2)->x(), 7);
  EXPECT_EQ(aligned->Get(2)->y(), 0);
}

// The members at the edges of what each kind holds, and the floats that are
// not finite, written by element and whole.
TEST_F(StructVectorTest, WritesTheEdgeValuesOfEveryMemberKind) {
  auto result = applyRequestTo(
      GetBuffer("{}"),
      "patch { put wide_vector [{\"ui64_array\": [18446744073709551615, "
      "9223372036854775808], \"b_array\": [true, 0], \"f32_array\": [inf, "
      "-inf]}] ; put wide_vector[1].f32_array[0] nan ; "
      "put wide_vector[1].f32_array[1] 3.4028235e38 ; "
      "put struct_vector[0] {\"i64\": -9223372036854775808, \"i8\": -128, "
      "\"ui8\": 255, \"f64\": -infinity} }");
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->wide_vector(), nullptr);
  ASSERT_EQ(ts->wide_vector()->size(), 2U);
  const auto* first = ts->wide_vector()->Get(0);
  EXPECT_EQ(first->ui64_array()->Get(0), uint64_t{18446744073709551615U});
  EXPECT_EQ(first->ui64_array()->Get(1), uint64_t{1} << 63U);
  EXPECT_TRUE(first->b_array()->Get(0));
  EXPECT_FALSE(first->b_array()->Get(1));
  EXPECT_TRUE(std::isinf(first->f32_array()->Get(0)));
  EXPECT_GT(first->f32_array()->Get(0), 0.0F);
  EXPECT_TRUE(std::isinf(first->f32_array()->Get(1)));
  EXPECT_LT(first->f32_array()->Get(1), 0.0F);
  const auto* second = ts->wide_vector()->Get(1);
  EXPECT_TRUE(std::isnan(second->f32_array()->Get(0)));
  EXPECT_EQ(second->f32_array()->Get(1), std::numeric_limits<float>::max());
  ASSERT_NE(ts->struct_vector(), nullptr);
  const auto* scalars = ts->struct_vector()->Get(0);
  EXPECT_EQ(scalars->i64(), std::numeric_limits<int64_t>::min());
  EXPECT_EQ(scalars->i8(), -128);
  EXPECT_EQ(scalars->ui8(), 255);
  EXPECT_TRUE(std::isinf(scalars->f64()));
  EXPECT_LT(scalars->f64(), 0.0);
}

namespace {
/// The struct `structDef` at `bytes` as a map naming every member, each value
/// spelled so that the value reader reads back the bits stored: an integer
/// in full, a float to the digits that round-trip it, `inf` and `nan`.
std::string structText(const reflection::Schema* schema,
                       const reflection::Object* structDef,
                       const uint8_t* bytes) {
  const auto scalarText = [](reflection::BaseType type, const uint8_t* at) {
    const auto read = [at](auto value) {
      std::memcpy(&value, at, sizeof(value));
      return value;
    };
    auto text = std::array<char, 64>{};
    switch (type) {
      case reflection::Bool:
        return std::string{read(uint8_t{}) != 0 ? "true" : "false"};
      case reflection::Byte:
        return std::to_string(read(int8_t{}));
      case reflection::UByte:
        return std::to_string(read(uint8_t{}));
      case reflection::Short:
        return std::to_string(read(int16_t{}));
      case reflection::UShort:
        return std::to_string(read(uint16_t{}));
      case reflection::Int:
        return std::to_string(read(int32_t{}));
      case reflection::UInt:
        return std::to_string(read(uint32_t{}));
      case reflection::Long:
        return std::to_string(read(int64_t{}));
      case reflection::ULong:
        return std::to_string(read(uint64_t{}));
      case reflection::Float:
        std::snprintf(text.data(), text.size(), "%.9g",
                      static_cast<double>(read(float{})));
        return std::string{text.data()};
      default:
        std::snprintf(text.data(), text.size(), "%.17g", read(double{}));
        return std::string{text.data()};
    }
  };
  auto text = std::string{"{"};
  for (const auto* member : *structDef->fields()) {
    text += (text.size() > 1 ? ", \"" : "\"") + member->name()->str() + "\": ";
    const auto* type = member->type();
    const auto* at = bytes + member->offset();
    if (type->base_type() == reflection::Obj) {
      text += structText(schema, schema->objects()->Get(type->index()), at);
    } else if (type->base_type() == reflection::Array) {
      text += "[";
      const auto size = flatbuffers::GetTypeSize(type->element());
      for (uint16_t i = 0; i < type->fixed_length(); i++) {
        text +=
            (i == 0 ? "" : ", ") + scalarText(type->element(), at + (i * size));
      }
      text += "]";
    } else {
      text += scalarText(type->base_type(), at);
    }
  }
  return text + "}";
}
}  // namespace

// What a vector of structs stores, spelled back element by element, puts the
// same bytes into another buffer: every kind of member at the edges of its
// range, floats that are not finite, and a float that is not exact.
TEST_F(StructVectorTest, PutsBackWhatAVectorStores) {
  const auto source = applyRequestTo(
      GetBuffer("{}"),
      "patch { put holder_vector[1].inner.a -128 ; "
      "put holder_vector[0].inner.arr[2] -32768 ; "
      "put holder_vector[1].tail 2147483647 ; "
      "put marker_vector[0] {\"on\": true, \"color\": 5} ; "
      "put marker_vector[1] {} ; "
      "put wide_vector[0].ui64_array[0] 18446744073709551615 ; "
      "put wide_vector[0].ui64_array[1] 9223372036854775808 ; "
      "put wide_vector[0].f32_array[0] 0.1 ; "
      "put wide_vector[1].f32_array[0] -inf ; "
      "put wide_vector[1].f32_array[1] nan ; "
      "put struct_vector[0] {\"i64\": -9223372036854775808, \"f64\": 0.1, "
      "\"f32\": 3.4028235e38, \"ui32\": 4294967295, \"b\": true} ; "
      "put struct_vector[1].i32_array[3] -1 }");
  const auto* rootDef = schema_->root_table();
  for (const auto* name :
       {"holder_vector", "marker_vector", "wide_vector", "struct_vector"}) {
    const auto* fieldDef = rootDef->fields()->LookupByKey(name);
    const auto* structDef = schema_->objects()->Get(fieldDef->type()->index());
    const auto* stored =
        flatbuffers::GetAnyRoot(source.data())
            ->GetPointer<const flatbuffers::VectorOfAny*>(fieldDef->offset());
    ASSERT_NE(stored, nullptr) << name;
    auto request = std::string{"put "} + name + " [";
    for (flatbuffers::uoffset_t i = 0; i < stored->size(); i++) {
      request += (i == 0 ? "" : ", ")
                 + structText(schema_, structDef,
                              stored->Data() + (i * structDef->bytesize()));
    }
    request += "]";
    const auto result =
        applyRequestTo(GetBuffer(holders(twoHolders())), request);
    const auto* written =
        flatbuffers::GetAnyRoot(result.data())
            ->GetPointer<const flatbuffers::VectorOfAny*>(fieldDef->offset());
    ASSERT_NE(written, nullptr) << request;
    ASSERT_EQ(written->size(), stored->size()) << request;
    EXPECT_EQ(std::memcmp(written->Data(), stored->Data(),
                          stored->size() * structDef->bytesize()),
              0)
        << request;
  }
}

// Every other field of the buffer, of every kind, is copied as it was beside
// an edit of a vector of structs.
TEST_F(StructVectorTest, KeepsEveryOtherFieldAsItWas) {
  const auto withHolders = [](const std::string& elements) {
    return R"({"b": true, "i8": -3, "ui64": 18446744073709551615, )"
           R"("f64": 0.1, "string": "kept", "object": {"i8": 2, )"
           R"("struct_vector": [)"
           + std::string{kStructB}
           + R"(]}, "number_type": "Fraction", "number": {"numerator": 1, )"
             R"("denominator": 2}, "scalars": )"
           + kStructB
           + R"(, "ui64_vector": [18446744073709551615, 1], )"
             R"("string_vector": ["a", "b"], "object_vector": [{"i16": 1}], )"
             R"("number_vector_type": ["Integer", "FloatingPoint"], )"
             R"("number_vector": [{"value": 1}, {"value": 1.5}], )"
             R"("struct_vector": [)"
           + kStructA + ", " + kStructB
           + R"(], "color": "Blue", "color_vector": ["Green", "Red"], )"
             R"("nested": {"inner": {"a": 1, "arr": [1, 2, 3]}, "structs": [)"
             R"({"a": 4, "arr": [5, 6, 7]}, {"a": 8, "arr": [9, 10, 11]}], )"
             R"("tail": 12}, "sparse_type": "Integer", "sparse": {"value": 4}, )"
             R"("wide": {"ui64_array": [18446744073709551615, 2], )"
             R"("b_array": [true, false], "f32_array": [0.5, -0.5]}, )"
             R"("aligned_vector": [{"x": 1, "y": 2}], "holder_vector": [)"
           + elements + "]}";
  };
  const auto initial = withHolders(twoHolders());
  expectEdit(
      initial, "put holder_vector[1].tail 0",
      withHolders(holder(1, {1, 2, 3}, 4) + ", " + holder(5, {6, 7, 8}, 0)));
  expectEdit(initial, "put holder_vector[2] {}",
             withHolders(twoHolders() + ", " + zeroHolder()));
  expectEdit(initial, "delete holder_vector[0]",
             withHolders(holder(5, {6, 7, 8}, 9)));
  expectEdit(initial, "put holder_vector [" + zeroHolder() + "]",
             withHolders(zeroHolder()));
  expectEdit(
      initial, "patch { put holder_vector[0].tail 0 ; put i8 -3 }",
      withHolders(holder(1, {1, 2, 3}, 0) + ", " + holder(5, {6, 7, 8}, 9)));
}

// A put grows a vector of structs only as far as a flatbuffer holds, which
// for a struct is its size per element: a narrow struct reaches further than
// a wide one.
TEST_F(StructVectorTest, GrowsAVectorOfStructsOnlyAsFarAsAFlatbufferHolds) {
  EXPECT_FALSE(parses("put struct_vector[20000000] {}"));
  EXPECT_FALSE(parses("put struct_vector[20000000].i8 1"));
  EXPECT_TRUE(parses("put marker_vector[200000000] {}"));
  EXPECT_FALSE(parses("put marker_vector[600000000] {}"));
}

// A whole-vector payload whose elements are each an offset to one shared
// map is a few kilobytes that would build a vector larger than a flatbuffer
// holds, which the count of its elements bounds.
TEST_F(HandBuiltTest, RefusesAWholeStructVectorPastWhatAFlatbufferHolds) {
  constexpr auto kValues = 8192;
  const auto payload = [](int elements) {
    flexbuffers::Builder builder;
    const auto list = builder.StartVector();
    const auto map = builder.StartMap();
    const auto values = builder.StartVector("values");
    for (auto i = 0; i < kValues; i++) {
      builder.Double(0.5);
    }
    builder.EndVector(values, false, false);
    builder.EndMap(map);
    const auto shared = builder.LastValue();
    for (auto i = 1; i < elements; i++) {
      builder.ReuseValue(shared);
    }
    builder.EndVector(list, false, false);
    builder.Finish();
    return builder.GetBuffer();
  };
  const auto initial = GetBuffer("{}");
  const auto bigVector = fieldOffset("big_vector");
  EXPECT_EQ(putOutcome(initial, {bigVector}, payload(16384)),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {bigVector}, payload(2)),
            ApplyOutcome::Applied);
}

// A patch whose offsets stop at an element of a vector of structs, holding
// puts whose offsets name members of it, writes them into that element.
TEST_F(HandBuiltTest, PatchesAnElementOfAVectorOfStructs) {
  const auto initial =
      GetBuffer(R"({"marker_vector": [{"on": true, "color": "Red"}]})");
  const auto* markerDef =
      schema_->objects()->LookupByKey("matcher_test.Marker");
  const auto color = markerDef->fields()->LookupByKey("color")->offset();
  const auto patchOutcome = [&](uint32_t index, uint32_t member) {
    flatbuffers::FlatBufferBuilder requestBuilder;
    const auto put = serialized::CreatePut(
        requestBuilder, requestBuilder.CreateVector(std::vector{member}),
        requestBuilder.CreateVector(flexPayload("5")));
    const auto patch = serialized::CreatePatch(
        requestBuilder,
        requestBuilder.CreateVector(
            std::vector<uint32_t>{fieldOffset("marker_vector"), index}),
        requestBuilder.CreateVector(std::vector{serialized::Operation::Put}),
        requestBuilder.CreateVector(std::vector{put.Union()}));
    requestBuilder.Finish(serialized::CreateRequest(
        requestBuilder, serialized::Operation::Patch, patch.Union()));
    return outcomeOfRequest(initial, requestBuilder.GetBufferPointer());
  };
  EXPECT_EQ(patchOutcome(0, color), ApplyOutcome::Applied);
  EXPECT_EQ(patchOutcome(1, color), ApplyOutcome::Applied);
  EXPECT_EQ(patchOutcome(0, 7), ApplyOutcome::Refused);
}

TEST_F(HandBuiltTest, RefusesAStructVectorPayloadItCannotWrite) {
  const auto initial =
      GetBuffer(R"({"marker_vector": [{"on": true, "color": "Red"}]})");
  const auto markers = fieldOffset("marker_vector");
  const auto* markerDef =
      schema_->objects()->LookupByKey("matcher_test.Marker");
  const auto on = markerDef->fields()->LookupByKey("on")->offset();
  for (const auto* json : {"5", "{}", "[1]", R"([{"on": true}])",
                           R"([{"on": true, "color": 0}, 7])",
                           R"([{"on": true, "color": 0, "zzz": 1}])",
                           R"([{"on": true, "color": 256}])"}) {
    EXPECT_EQ(putOutcome(initial, {markers}, flexPayload(json)),
              ApplyOutcome::Refused)
        << json;
  }
  for (const auto* json : {"5", "[]", R"({"zzz": 1})", R"({"on": 2})"}) {
    EXPECT_EQ(putOutcome(initial, {markers, 0}, flexPayload(json)),
              ApplyOutcome::Refused)
        << json;
  }
  // A member the struct does not declare, a path past a scalar member, and a
  // value that is not what the member holds.
  EXPECT_EQ(putOutcome(initial, {markers, 0, 7}, flexPayload("1")),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {markers, 0, on, 0}, flexPayload("1")),
            ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {markers, 0, on}, flexPayload("[1]")),
            ApplyOutcome::Refused);
  // An element past what a flatbuffer holds.
  EXPECT_EQ(putOutcome(initial, {markers, 1U << 30U}, flexPayload("{}")),
            ApplyOutcome::Refused);
  // An element of an array of structs inside an element.
  const auto* nestedDef =
      schema_->objects()->LookupByKey("matcher_test.Nested");
  const auto structs = nestedDef->fields()->LookupByKey("structs")->offset();
  EXPECT_EQ(
      putOutcome(initial, {fieldOffset("nested_vector"), 0, structs, 0, 0},
                 flexPayload("1")),
      ApplyOutcome::Refused);
  EXPECT_EQ(putOutcome(initial, {markers},
                       flexPayload(R"([{"on": true, "color": 4}])")),
            ApplyOutcome::Applied);
  EXPECT_EQ(putOutcome(initial, {markers, 0, on}, flexPayload("false")),
            ApplyOutcome::Applied);
  EXPECT_EQ(putOutcome(initial, {markers, 3}, flexPayload("{}")),
            ApplyOutcome::Applied);
}

// A put grows a vector only as far as the bytes the caller's builder holds on
// entry leave room for, and grows every vector it is classified Applied for,
// whatever the apply builds into the builder before it reaches the vector.
// The bound is a gigabyte, so these name a small one in its place, which the
// classify pass alone checks: a builder that checked a bound of its own again,
// against what it had built so far, would leave a vector these name as
// stored.
class GrowthBoundTest : public HandBuiltTest {
 protected:
  // The bytes the bound leaves a grown vector in each test.
  static constexpr uint64_t kBudget = 4096;

  // Fields the apply copies before any of the vectors these grow, since a
  // table's fields are built in the order of their names.
  static std::string siblingsBuiltFirst() {
    auto json = std::string{R"({"b_vector": [)"};
    for (auto i = 0; i < 1024; i++) {
      json += (i == 0) ? "true" : ", true";
    }
    return json + "]}";
  }

  uint32_t memberOffset(const char* object, const char* member) {
    return schema_->objects()
        ->LookupByKey(object)
        ->fields()
        ->LookupByKey(member)
        ->offset();
  }

  static std::vector<uint8_t> putRequest(const std::vector<uint32_t>& path,
                                         const std::vector<uint8_t>& payload) {
    flatbuffers::FlatBufferBuilder requestBuilder;
    requestBuilder.Finish(serialized::CreateRequest(
        requestBuilder, serialized::Operation::Put,
        serialized::CreatePut(requestBuilder, requestBuilder.CreateVector(path),
                              requestBuilder.CreateVector(payload))
            .Union()));
    return {requestBuilder.GetBufferPointer(),
            requestBuilder.GetBufferPointer() + requestBuilder.GetSize()};
  }

  // A patch of the root holding a put of `payload` at `path`.
  static std::vector<uint8_t> patchRequest(
      const std::vector<uint32_t>& path, const std::vector<uint8_t>& payload) {
    flatbuffers::FlatBufferBuilder requestBuilder;
    const auto put =
        serialized::CreatePut(requestBuilder, requestBuilder.CreateVector(path),
                              requestBuilder.CreateVector(payload))
            .Union();
    const auto patch = serialized::CreatePatch(
        requestBuilder, requestBuilder.CreateVector(std::vector<uint32_t>{}),
        requestBuilder.CreateVector(std::vector{serialized::Operation::Put}),
        requestBuilder.CreateVector(std::vector{put}));
    requestBuilder.Finish(serialized::CreateRequest(
        requestBuilder, serialized::Operation::Patch, patch.Union()));
    return {requestBuilder.GetBufferPointer(),
            requestBuilder.GetBufferPointer() + requestBuilder.GetSize()};
  }

  // Applies `request` to `initial` with a builder already holding
  // `heldBytes` bytes of the caller's own, under a bound that leaves kBudget
  // bytes past them. Answers the outcome and, where Applied, the finished
  // buffer; checks that nothing was built otherwise.
  std::pair<ApplyOutcome, std::vector<uint8_t>> apply(
      const std::vector<uint8_t>& initial, const std::vector<uint8_t>& request,
      size_t heldBytes) {
    flatbuffers::FlatBufferBuilder fbb;
    if (heldBytes > 0) {
      fbb.CreateString(std::string(heldBytes, 'x'));
    }
    const auto held = fbb.GetSize();
    const auto result = tryApplyRequestGrowingWithin(
        fbb, schema_, flatbuffers::GetAnyRoot(initial.data()),
        flatbuffers::GetRoot<serialized::Request>(request.data()), false,
        held + kBudget);
    if (result.outcome != ApplyOutcome::Applied) {
      EXPECT_EQ(fbb.GetSize(), held);
      return {result.outcome, {}};
    }
    fbb.Finish(result.root);
    auto verifier =
        flatbuffers::Verifier(fbb.GetBufferPointer(), fbb.GetSize());
    EXPECT_TRUE(matcher_test::VerifyTestSchemaBuffer(verifier));
    return {result.outcome,
            {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()}};
  }

  // One vector kind a put grows: the path to its element `index` and the
  // payload written there, the bytes the bound counts per element, and
  // whether a result holds the element written at `index`.
  struct Kind {
    const char* name;
    uint64_t bytesPerElement;
    std::function<std::vector<uint32_t>(uint32_t)> path;
    std::vector<uint8_t> payload;
    std::function<bool(const matcher_test::TestSchema*, uint32_t)> written;
  };

  std::vector<Kind> kinds() {
    const auto integer = static_cast<uint32_t>(matcher_test::Number::Integer);
    const auto value = memberOffset("matcher_test.Integer", "value");
    const auto color = memberOffset("matcher_test.Marker", "color");
    return {
        {"i32_vector", 4,
         [&](uint32_t i) {
           return std::vector<uint32_t>{fieldOffset("i32_vector"), i};
         },
         flexPayload("7"),
         [](const matcher_test::TestSchema* ts, uint32_t i) {
           return ts->i32_vector() != nullptr
                  and ts->i32_vector()->size() == i + 1
                  and ts->i32_vector()->Get(i) == 7;
         }},
        {"string_vector", 16,
         [&](uint32_t i) {
           return std::vector<uint32_t>{fieldOffset("string_vector"), i};
         },
         flexPayload(R"("seven")"),
         [](const matcher_test::TestSchema* ts, uint32_t i) {
           return ts->string_vector() != nullptr
                  and ts->string_vector()->size() == i + 1
                  and ts->string_vector()->Get(i)->string_view() == "seven";
         }},
        {"object_vector", 16,
         [&](uint32_t i) {
           return std::vector<uint32_t>{fieldOffset("object_vector"), i,
                                        fieldOffset("i32")};
         },
         flexPayload("7"),
         [](const matcher_test::TestSchema* ts, uint32_t i) {
           return ts->object_vector() != nullptr
                  and ts->object_vector()->size() == i + 1
                  and ts->object_vector()->Get(i)->i32() == 7;
         }},
        {"number_vector", 16,
         [=, this](uint32_t i) {
           return std::vector<uint32_t>{fieldOffset("number_vector"), i,
                                        integer, value};
         },
         flexPayload("7"),
         [](const matcher_test::TestSchema* ts, uint32_t i) {
           return ts->number_vector() != nullptr
                  and ts->number_vector()->size() == i + 1
                  and ts->number_vector_type()->size() == i + 1
                  and ts->number_vector_type()->Get(i)
                          == matcher_test::Number::Integer
                  and static_cast<const matcher_test::Integer*>(
                          ts->number_vector()->Get(i))
                              ->value()
                          == 7;
         }},
        {"marker_vector", 2,
         [=, this](uint32_t i) {
           return std::vector<uint32_t>{fieldOffset("marker_vector"), i, color};
         },
         flexPayload("4"),
         [](const matcher_test::TestSchema* ts, uint32_t i) {
           return ts->marker_vector() != nullptr
                  and ts->marker_vector()->size() == i + 1
                  and ts->marker_vector()->Get(i)->color()
                          == matcher_test::Color::Green;
         }},
    };
  }
};

TEST_F(GrowthBoundTest, GrowsEveryVectorKindToTheBoundAndRefusesPastIt) {
  const auto initial = GetBuffer(siblingsBuiltFirst());
  for (const auto& kind : kinds()) {
    const auto last = static_cast<uint32_t>(kBudget / kind.bytesPerElement - 1);
    for (const size_t heldBytes : {0, 1000}) {
      for (const auto patched : {false, true}) {
        const auto request = [&](uint32_t index) {
          return patched ? patchRequest(kind.path(index), kind.payload)
                         : putRequest(kind.path(index), kind.payload);
        };
        const auto [outcome, result] = apply(initial, request(last), heldBytes);
        ASSERT_EQ(outcome, ApplyOutcome::Applied)
            << kind.name << " " << heldBytes << " " << patched;
        const auto* ts = matcher_test::GetTestSchema(result.data());
        EXPECT_TRUE(kind.written(ts, last))
            << kind.name << " " << heldBytes << " " << patched;
        ASSERT_NE(ts->b_vector(), nullptr);
        EXPECT_EQ(ts->b_vector()->size(), 1024U);
        EXPECT_EQ(apply(initial, request(last + 1), heldBytes).first,
                  ApplyOutcome::Refused)
            << kind.name << " " << heldBytes << " " << patched;
      }
    }
  }
}

// A whole vector of structs is bounded by its count, which a payload sharing
// one map between its elements does not bound.
TEST_F(GrowthBoundTest, BuildsAWholeVectorOfStructsToTheBoundAndNoFurther) {
  const auto initial = GetBuffer(siblingsBuiltFirst());
  const auto payload = [](size_t elements) {
    flexbuffers::Builder builder;
    builder.Vector([&] {
      for (size_t i = 0; i < elements; i++) {
        builder.Map([&] {
          builder.Bool("on", true);
          builder.UInt("color", 4);
        });
      }
    });
    builder.Finish();
    return builder.GetBuffer();
  };
  const auto markers = fieldOffset("marker_vector");
  constexpr auto kMarkerBytes = 2;
  constexpr auto kMost = kBudget / kMarkerBytes;
  for (const size_t heldBytes : {0, 1000}) {
    for (const auto patched : {false, true}) {
      const auto request = [&](size_t elements) {
        return patched ? patchRequest({markers}, payload(elements))
                       : putRequest({markers}, payload(elements));
      };
      const auto [outcome, result] = apply(initial, request(kMost), heldBytes);
      ASSERT_EQ(outcome, ApplyOutcome::Applied) << heldBytes << " " << patched;
      const auto* ts = matcher_test::GetTestSchema(result.data());
      ASSERT_NE(ts->marker_vector(), nullptr);
      EXPECT_EQ(ts->marker_vector()->size(), kMost);
      EXPECT_EQ(apply(initial, request(kMost + 1), heldBytes).first,
                ApplyOutcome::Refused)
          << heldBytes << " " << patched;
    }
  }
}

// The parser writes a path for every operation, a payload for every put,
// and a type for every operation a patch holds, and stops a patch only at a
// table or a struct. A hand-built request without one is refused, whatever
// else it holds, rather than read as an edit it does not spell.
class RequestShapeTest : public GrowthBoundTest {
 protected:
  // A request holding one patch along `path`, of the operations `build`
  // adds through `add`.
  template <typename Build>
  std::vector<uint8_t> patchOf(const std::vector<uint32_t>& path, Build build) {
    flatbuffers::FlatBufferBuilder requestBuilder;
    auto types = std::vector<serialized::Operation>{};
    auto values = std::vector<flatbuffers::Offset<void>>{};
    build(requestBuilder, types, values);
    const auto patch = serialized::CreatePatch(
        requestBuilder, requestBuilder.CreateVector(path),
        requestBuilder.CreateVector(types),
        requestBuilder.CreateVector(values));
    requestBuilder.Finish(serialized::CreateRequest(
        requestBuilder, serialized::Operation::Patch, patch.Union()));
    return {requestBuilder.GetBufferPointer(),
            requestBuilder.GetBufferPointer() + requestBuilder.GetSize()};
  }

  static auto putOf(const std::vector<uint32_t>& path,
                    const std::vector<uint8_t>& payload) {
    return [=](flatbuffers::FlatBufferBuilder& builder,
               std::vector<serialized::Operation>& types,
               std::vector<flatbuffers::Offset<void>>& values) {
      types.push_back(serialized::Operation::Put);
      values.push_back(serialized::CreatePut(builder,
                                             builder.CreateVector(path),
                                             builder.CreateVector(payload))
                           .Union());
    };
  }

  static auto deleteOf(const std::vector<uint32_t>& path) {
    return [=](flatbuffers::FlatBufferBuilder& builder,
               std::vector<serialized::Operation>& types,
               std::vector<flatbuffers::Offset<void>>& values) {
      types.push_back(serialized::Operation::Delete);
      values.push_back(
          serialized::CreateDelete(builder, builder.CreateVector(path))
              .Union());
    };
  }

  static auto nothing() {
    return
        [](flatbuffers::FlatBufferBuilder&, std::vector<serialized::Operation>&,
           std::vector<flatbuffers::Offset<void>>&) {};
  }

  std::vector<uint8_t> initial_ = GetBuffer(
      R"({"i8": 1, "i32_vector": [1, 2], "string": "kept", "object": {"i8": 3},)"
      R"( "number_type": "Integer", "number": {"value": 5},)"
      R"( "number_vector_type": ["Integer"], "number_vector": [{"value": 4}],)"
      R"( "struct_vector": [)"
      + std::string(kStructA) + "]}");
};

TEST_F(RequestShapeTest, RefusesAnOperationMissingWhatTheParserWrites) {
  // A put of the whole root, which an absent path would otherwise be read as.
  const auto root = GetBuffer(R"({"i32": 9})");
  flatbuffers::FlatBufferBuilder put;
  put.Finish(serialized::CreateRequest(
      put, serialized::Operation::Put,
      serialized::CreatePut(put, 0, put.CreateVector(root)).Union()));
  EXPECT_EQ(outcomeOfRequest(initial_, put.GetBufferPointer()),
            ApplyOutcome::Refused);

  flatbuffers::FlatBufferBuilder noPayload;
  noPayload.Finish(serialized::CreateRequest(
      noPayload, serialized::Operation::Put,
      serialized::CreatePut(
          noPayload,
          noPayload.CreateVector(std::vector<uint32_t>{fieldOffset("i32")}))
          .Union()));
  EXPECT_EQ(outcomeOfRequest(initial_, noPayload.GetBufferPointer()),
            ApplyOutcome::Refused);

  flatbuffers::FlatBufferBuilder del;
  del.Finish(serialized::CreateRequest(del, serialized::Operation::Delete,
                                       serialized::CreateDelete(del).Union()));
  EXPECT_EQ(outcomeOfRequest(initial_, del.GetBufferPointer()),
            ApplyOutcome::Refused);

  // A patch without its path, or without both its operations and their
  // types, which the Request verifier takes only together; alone or in a
  // patch.
  const auto i8 = std::vector<uint32_t>{fieldOffset("i8")};
  for (const auto& [offsets, types, updates] :
       {std::array{false, true, true}, std::array{true, false, false}}) {
    for (const auto nested : {false, true}) {
      flatbuffers::FlatBufferBuilder builder;
      const auto inner =
          serialized::CreateDelete(builder, builder.CreateVector(i8)).Union();
      auto patch = serialized::CreatePatch(
          builder,
          offsets ? builder.CreateVector(std::vector<uint32_t>{})
                  : flatbuffers::Offset<flatbuffers::Vector<uint32_t>>{},
          types
              ? builder.CreateVector(std::vector{serialized::Operation::Delete})
              : flatbuffers::Offset<
                    flatbuffers::Vector<serialized::Operation>>{},
          updates ? builder.CreateVector(std::vector{inner})
                  : flatbuffers::Offset<
                        flatbuffers::Vector<flatbuffers::Offset<void>>>{});
      if (nested) {
        patch = serialized::CreatePatch(
            builder, builder.CreateVector(std::vector<uint32_t>{}),
            builder.CreateVector(std::vector{serialized::Operation::Patch}),
            builder.CreateVector(std::vector{patch.Union()}));
      }
      builder.Finish(serialized::CreateRequest(
          builder, serialized::Operation::Patch, patch.Union()));
      EXPECT_EQ(outcomeOfRequest(initial_, builder.GetBufferPointer()),
                ApplyOutcome::Refused)
          << offsets << types << updates << nested;
    }
  }

  // An operation without a path inside a patch, which would name what the
  // patch patches: the table `object`, deleted or replaced whole.
  for (const auto replaces : {false, true}) {
    const auto request = patchOf(
        {fieldOffset("object")},
        [&](flatbuffers::FlatBufferBuilder& builder,
            std::vector<serialized::Operation>& types,
            std::vector<flatbuffers::Offset<void>>& values) {
          types.push_back(replaces ? serialized::Operation::Put
                                   : serialized::Operation::Delete);
          values.push_back(replaces
                               ? serialized::CreatePut(
                                     builder, 0, builder.CreateVector(root))
                                     .Union()
                               : serialized::CreateDelete(builder).Union());
        });
    EXPECT_EQ(outcomeOfRequest(initial_, request.data()), ApplyOutcome::Refused)
        << replaces;
  }
}

// The vectors one request grows share the bound: one grown inside an element
// of another, and those the puts of one patch grow.
TEST_F(RequestShapeTest, BoundsTheVectorsOneRequestGrowsTogether) {
  const auto initial = GetBuffer(siblingsBuiltFirst());
  // 100 elements of 16 bytes, which leave 2496 bytes, 624 int32s.
  const auto nested = [&](uint32_t element) {
    return putRequest(
        {fieldOffset("object_vector"), 99, fieldOffset("i32_vector"), element},
        flexPayload("7"));
  };
  const auto [outcome, result] = apply(initial, nested(623), 0);
  ASSERT_EQ(outcome, ApplyOutcome::Applied);
  const auto* ts = matcher_test::GetTestSchema(result.data());
  ASSERT_NE(ts->object_vector(), nullptr);
  ASSERT_EQ(ts->object_vector()->size(), 100U);
  const auto* grown = ts->object_vector()->Get(99)->i32_vector();
  ASSERT_NE(grown, nullptr);
  ASSERT_EQ(grown->size(), 624U);
  EXPECT_EQ(grown->Get(623), 7);
  EXPECT_EQ(apply(initial, nested(624), 0).first, ApplyOutcome::Refused);

  // 2400 bytes of int32s, beside the siblings, leave less than the 816 bytes
  // 51 strings take, which alone fit.
  const auto strings = std::vector<uint32_t>{fieldOffset("string_vector"), 50};
  EXPECT_EQ(apply(initial, putRequest(strings, flexPayload(R"("s")")), 0).first,
            ApplyOutcome::Applied);
  const auto both = [&](uint32_t element) {
    return patchOf({}, [&](flatbuffers::FlatBufferBuilder& builder,
                           std::vector<serialized::Operation>& types,
                           std::vector<flatbuffers::Offset<void>>& values) {
      for (const auto& [path, json] :
           {std::pair{std::vector<uint32_t>{fieldOffset("i32_vector"), element},
                      "7"},
            std::pair{strings, R"("s")"}}) {
        types.push_back(serialized::Operation::Put);
        values.push_back(
            serialized::CreatePut(builder, builder.CreateVector(path),
                                  builder.CreateVector(flexPayload(json)))
                .Union());
      }
    });
  };
  EXPECT_EQ(apply(initial, both(599), 0).first, ApplyOutcome::Refused);
  EXPECT_EQ(apply(initial, both(9), 0).first, ApplyOutcome::Applied);
}

// A whole vector is bounded by what it builds, which a payload sharing one
// string or table between its elements does not bound.
TEST_F(GrowthBoundTest, BuildsAWholeVectorToTheBoundAndNoFurther) {
  const auto initial = GetBuffer(siblingsBuiltFirst());
  const auto table = GetBuffer(R"({"i32": 1})");
  const auto text = std::string(200, 's');
  // A payload of `elements` references to the one value `push` writes.
  const auto shared = [](size_t elements, const auto& push) {
    flexbuffers::Builder builder;
    const auto list = builder.StartVector();
    push(builder);
    const auto value = builder.LastValue();
    for (size_t i = 1; i < elements; i++) {
      builder.ReuseValue(value);
    }
    builder.EndVector(list, false, false);
    builder.Finish();
    return builder.GetBuffer();
  };
  const auto ints = [](size_t elements) {
    flexbuffers::Builder builder;
    builder.Vector([&] {
      for (size_t i = 0; i < elements; i++) {
        builder.Int(1);
      }
    });
    builder.Finish();
    return builder.GetBuffer();
  };
  const auto strings = [&](size_t elements) {
    return shared(elements,
                  [&](flexbuffers::Builder& builder) { builder.String(text); });
  };
  const auto tables = [&](size_t elements) {
    return shared(elements, [&](flexbuffers::Builder& builder) {
      builder.Blob(table.data(), table.size());
    });
  };
  struct Whole {
    const char* name;
    std::function<std::vector<uint8_t>(size_t)> payload;
    size_t most;
  };
  for (const auto& whole : {
           Whole{"i32_vector", ints, kBudget / 4},
           Whole{"string_vector", strings, kBudget / (text.size() + 16)},
           Whole{"object_vector", tables, kBudget / (table.size() + 16)},
       }) {
    const auto field = std::vector<uint32_t>{fieldOffset(whole.name)};
    EXPECT_EQ(
        apply(initial, putRequest(field, whole.payload(whole.most)), 0).first,
        ApplyOutcome::Applied)
        << whole.name;
    EXPECT_EQ(
        apply(initial, putRequest(field, whole.payload(whole.most + 1)), 0)
            .first,
        ApplyOutcome::Refused)
        << whole.name;
  }
}

TEST_F(RequestShapeTest, RefusesAPatchStoppingAtNoTableOrStruct) {
  const auto* integer = schema_->objects()->LookupByKey("matcher_test.Integer");
  const auto value = integer->fields()->LookupByKey("value")->offset();
  const auto kIntegerMember =
      static_cast<uint32_t>(matcher_test::Number::Integer);
  const auto structs = memberOffset("matcher_test.Nested", "structs");
  const auto inner = memberOffset("matcher_test.Nested", "inner");
  for (const auto& path : std::vector<std::vector<uint32_t>>{
           {2},
           {fieldOffset("i8")},
           {fieldOffset("i8"), 5},
           {fieldOffset("string")},
           {fieldOffset("number_type")},
           {fieldOffset("number")},
           {fieldOffset("number"), kNone},
           {fieldOffset("number"), kIntegerMember, value},
           {fieldOffset("i32_vector")},
           {fieldOffset("i32_vector"), 0},
           {fieldOffset("string_vector"), 0},
           {fieldOffset("object_vector")},
           {fieldOffset("number_vector"), 0},
           {fieldOffset("number_vector_type"), 0},
           {fieldOffset("nested"), structs},
           {fieldOffset("nested"), structs, 0},
       }) {
    // Empty, a put the path makes a write of a field, and a delete of an
    // element of the vector it stops at, which concatenated with the path
    // each spell an edit.
    for (const auto& request :
         {patchOf(path, nothing()), patchOf(path, putOf({}, flexPayload("5"))),
          patchOf(path, deleteOf({0}))}) {
      EXPECT_EQ(outcomeOfRequest(initial_, request.data()),
                ApplyOutcome::Refused)
          << ::testing::PrintToString(path);
    }
    // And the same patch inside a patch of the root.
    const auto outer =
        patchOf({}, [&](flatbuffers::FlatBufferBuilder& builder,
                        std::vector<serialized::Operation>& types,
                        std::vector<flatbuffers::Offset<void>>& values) {
          types.push_back(serialized::Operation::Patch);
          values.push_back(
              serialized::CreatePatch(
                  builder, builder.CreateVector(path),
                  builder.CreateVector(std::vector<serialized::Operation>{}),
                  builder.CreateVector(
                      std::vector<flatbuffers::Offset<void>>{}))
                  .Union());
        });
    EXPECT_EQ(outcomeOfRequest(initial_, outer.data()), ApplyOutcome::Refused)
        << ::testing::PrintToString(path);
  }
  // Every place a patch may stop, empty: a copy.
  for (const auto& path : std::vector<std::vector<uint32_t>>{
           {},
           {fieldOffset("object")},
           {fieldOffset("object"), fieldOffset("object")},
           {fieldOffset("number"), kIntegerMember},
           {fieldOffset("object_vector"), 3},
           {fieldOffset("number_vector"), 0, kIntegerMember},
           {fieldOffset("scalars")},
           {fieldOffset("struct_vector"), 0},
           {fieldOffset("nested"), inner},
       }) {
    EXPECT_EQ(outcomeOfRequest(initial_, patchOf(path, nothing()).data()),
              ApplyOutcome::Applied)
        << ::testing::PrintToString(path);
  }
  EXPECT_EQ(outcomeOfRequest(initial_,
                             patchOf({fieldOffset("number"), kIntegerMember},
                                     putOf({value}, flexPayload("6")))
                                 .data()),
            ApplyOutcome::Applied);
}

TEST(PathResolution, ComparesResolvedIndicesAndChecksParents) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "table Child { n:int; } table Root { items:[Child]; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto items = resolvePath(schema, "items");
  ASSERT_TRUE(items);
  auto child = items->append("[1]");
  ASSERT_TRUE(child);
  EXPECT_TRUE(child->isElement());
  auto n = child->append("n");
  ASSERT_TRUE(n);
  EXPECT_EQ(n->text(), "items[1].n");
  EXPECT_EQ(n->type(), reflection::Int);
  EXPECT_TRUE(n->isDescendantOf(*items));
  EXPECT_FALSE(n->isDescendantOf(*n));
  EXPECT_EQ(n, resolvePath(schema, "items[01].n"));
  EXPECT_NE(n, resolvePath(schema, "items[10].n"));
  EXPECT_FALSE(items->append("n"));
  EXPECT_FALSE(resolvePath(schema, "items[1].unknown"));
}

TEST(PublicCopyTableTest, PoolsStringsOnlyWhenAsked) {
  auto bfbs = std::string{};
  ASSERT_TRUE(flatbuffers::LoadFile("test_schema.bfbs", true, &bfbs));
  const auto* schema = reflection::GetSchema(bfbs.data());
  flatbuffers::FlatBufferBuilder source;
  const auto first = source.CreateString("same");
  const auto second = source.CreateString("same");
  const auto strings = source.CreateVector(std::vector{first, second});
  auto builder = matcher_test::TestSchemaBuilder{source};
  builder.add_string_vector(strings);
  source.Finish(builder.Finish());
  for (const auto pooled : {false, true}) {
    flatbuffers::FlatBufferBuilder fbb;
    copyTable(fbb, schema, source.GetBufferPointer(), pooled);
    const auto* copied =
        matcher_test::GetTestSchema(fbb.GetBufferPointer())->string_vector();
    ASSERT_NE(copied, nullptr);
    ASSERT_EQ(copied->size(), 2U);
    EXPECT_EQ(copied->Get(0) == copied->Get(1), pooled);
    EXPECT_EQ(copied->Get(1)->string_view(), "same");
  }
}

TEST(ParseError, IdentifiesNestedOperationAndValue) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  constexpr std::string_view text = "patch { put x 1; patch { put x false } }";
  const auto result = fbrequest::parse(schema, text);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, ErrorCode::InvalidValue);
  EXPECT_EQ(result.error().path, "x");
  EXPECT_EQ(result.error().position, text.find("false"));
  EXPECT_EQ(result.error().operations, (std::vector<size_t>{1, 0}));
  EXPECT_EQ(fbrequest::parse(schema, "put y 1").error().code,
            ErrorCode::InvalidPath);
  EXPECT_EQ(fbrequest::parse(schema, "move x").error().code,
            ErrorCode::UnknownOperation);
  EXPECT_TRUE(fbrequest::parse(schema, "put x 1"));
}

TEST(RequiredFields, RejectsAbsentDeletedAndSynthesizedFields) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
 table Child { label:string (required); n:int; }
 table Root { name:string (required); child:Child; children:[Child]; }
 root_type Root;
 )"));
  parser.Serialize();
  const auto* schema =
      reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder source;
  auto start = source.StartTable();
  source.Finish(
      flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
  EXPECT_FALSE(
      verifyBuffer(schema, {source.GetBufferPointer(), source.GetSize()}));
  source.Clear();
  auto name = source.CreateString("root");
  start = source.StartTable();
  source.AddOffset(4, name);
  source.Finish(
      flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
  ASSERT_TRUE(
      verifyBuffer(schema, {source.GetBufferPointer(), source.GetSize()}));
  for (auto text :
       {"delete name", "put child.n 2", "put children[2].label \"x\"",
        "patch {put child.label \"x\"; delete name}"}) {
    SCOPED_TRACE(text);
    auto bytes = parseFlatbufferRequest(schema, text);
    if (!bytes) continue;
    flatbuffers::FlatBufferBuilder dest;
    auto result = tryApplyRequest(
        dest, schema, flatbuffers::GetAnyRoot(source.GetBufferPointer()),
        serialized::GetRequest(bytes->data()));
    EXPECT_EQ(result.outcome, ApplyOutcome::Refused);
    EXPECT_EQ(dest.GetSize(), 0U);
  }
}
