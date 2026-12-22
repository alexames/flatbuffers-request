#include <cstdint>
#include <string>
#include <vector>

#include "TestSchema.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"
#include "test_schema_generated.h"

namespace {
using namespace fbrequest;

class EditInPlace : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(test::loadTestSchema(schemaBytes_));
    schema_ = reflection::GetSchema(schemaBytes_.data());
  }

  ByteBuffer document(const std::string& json) {
    flatbuffers::Parser parser;
    EXPECT_TRUE(parser.Deserialize(
        reinterpret_cast<const uint8_t*>(schemaBytes_.data()),
        schemaBytes_.size()));
    EXPECT_TRUE(parser.ParseJson(json.c_str())) << parser.error_;
    const auto* data = parser.builder_.GetBufferPointer();
    return ByteBuffer(data, data + parser.builder_.GetSize());
  }

  // A rebuild and a write in place must describe the same document.
  // Copying both normalizes their layouts for a byte comparison.
  void expectInPlace(const ByteBuffer& original, const std::string& text) {
    SCOPED_TRACE(text);
    auto request = parse(*schema_, text);
    ASSERT_TRUE(request) << request.error().message;
    auto rebuilt = edit(*schema_, original, request->view());
    ASSERT_TRUE(rebuilt) << rebuilt.error().message;
    auto bytes = original;
    auto applied = editInPlace(*schema_, bytes, request->view());
    ASSERT_TRUE(applied) << applied.error().message;
    ASSERT_TRUE(*applied);
    EXPECT_EQ(bytes.size(), original.size());
    EXPECT_EQ(copyBuffer(*schema_, bytes).value(),
              copyBuffer(*schema_, *rebuilt).value());
  }

  void expectRebuild(const ByteBuffer& original, const std::string& text) {
    SCOPED_TRACE(text);
    auto request = parse(*schema_, text);
    ASSERT_TRUE(request) << request.error().message;
    auto bytes = original;
    auto applied = editInPlace(*schema_, bytes, request->view());
    ASSERT_TRUE(applied) << applied.error().message;
    EXPECT_FALSE(*applied);
    EXPECT_EQ(bytes, original);
  }

  std::string schemaBytes_;
  const reflection::Schema* schema_ = nullptr;
};

// FlatBuffers JSON takes every member of a struct.
std::string scalarStruct(int i32) {
  return "{b: false, i8: 1, ui8: 2, i16: 3, ui16: 4, i32: " + std::to_string(i32)
         + ", ui32: 6, i64: 7, ui64: 8, f32: 3.0, f64: 4.0, "
           "i32_array: [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]}";
}

std::string storedDocument() {
  const std::string inner = "{a: 1, arr: [1, 2, 3]}";
  return "{b: true, i8: 1, ui8: 2, i16: 3, ui16: 4, i32: 5, ui32: 6, "
         "i64: 7, ui64: 8, f32: 1.5, f64: 2.5, color: Blue, "
         "object: {i32: 10, scalars: " + scalarStruct(1)
         + ", number_type: Integer, number: {value: 3}}, "
           "number_type: Integer, number: {value: 4}, "
           "scalars: " + scalarStruct(2)
         + ", i32_vector: [1, 2, 3], f32_vector: [1.0], "
           "color_vector: [Red, Blue], "
           "struct_vector: [" + scalarStruct(1) + ", " + scalarStruct(2)
         + "], object_vector: [{i32: 1}, {i64: 2}], "
           "nested: {inner: " + inner + ", structs: [" + inner + ", " + inner
         + "], tail: 4}, "
           "by_id: [{id: 1, value: 10}, {id: 2, value: 20}], "
           "by_code: [{code: 1}, {code: 2}], ui64_vector: [1]}";
}

TEST_F(EditInPlace, OverwritesStoredScalarsStructsAndElements) {
  const auto original = document(storedDocument());
  for (const char* text : {
           "put b false",
           "put i8 -128",
           "put ui8 255",
           "put i16 -2",
           "put ui16 65535",
           "put i32 -7",
           "put ui32 4294967295",
           "put i64 -9223372036854775808",
           "put ui64 18446744073709551615",
           "put f32 nan",
           "put f32 -0.0",
           "put f64 1e300",
           "put color 4",
           "put object.i32 11",
           "put object.number.Integer.value 9",
           "put number.Integer.value 8",
           "put scalars.i32 -1",
           "put scalars.i32_array[2] 7",
           "put scalars.i32_array [9]",
           "put i32_vector[2] 30",
           "put f32_vector[0] -1.25",
           "put color_vector[1] 0",
           "put struct_vector[1].i32 22",
           "put struct_vector[0] {}",
           "put object_vector[0].i32 100",
           "put object_vector[1].i64 200",
           "put nested.inner.arr[1] 5",
           "put nested {tail: 6}",
           "put by_id[1].value 21",
           "put ui64_vector[0] 2",
           "patch { put i32 1; put i32 2 }",
           "patch scalars { put i32 1; put f32 2 }",
           "patch { put scalars {i32: 5}; put scalars.i8 6 }",
           "patch object { put i32 3; patch scalars { put i32 4 } }",
       })
    expectInPlace(original, text);
}

TEST_F(EditInPlace, LeavesTheDocumentForARebuild) {
  const auto original = document(storedDocument());
  for (const char* text : {
           // Absent fields, parents or elements.
           "put ui8_vector[0] 1",
           "put object.i8 1",
           "put object.object.i32 1",
           "put i32_vector[3] 1",
           "put defaults.ordinary 1",
           // Payloads and operations that change the layout.
           "put string \"x\"",
           "put object {i32: 1}",
           "put i32_vector [1]",
           "insert i32_vector[0] 1",
           "delete i32",
           "patch { delete i8 }",
           "patch { put i32 1; delete i8 }",
           // A member other than the stored one.
           "put number.FloatingPoint.value 1",
           // Keys place an element in its sorted vector.
           "put by_id[0].id 5",
           "put by_code[0].code 5",
           "put by_code[0] {code: 5}",
       })
    expectRebuild(original, text);
}

TEST_F(EditInPlace, RefusesTargetsReachedThroughSharedReferences) {
  // The rebuild copies each reference separately, so it changes only the
  // named one. In place, both would change.
  flatbuffers::FlatBufferBuilder fbb;
  matcher_test::TestSchemaBuilder child(fbb);
  child.add_i32(1);
  const auto shared = child.Finish();
  const auto vector = fbb.CreateVector(std::vector{shared, shared});
  const auto ints = fbb.CreateVector(std::vector<int32_t>{1, 2});
  matcher_test::TestSchemaBuilder root(fbb);
  root.add_object(shared);
  root.add_object_vector(vector);
  root.add_i32_vector(ints);
  root.add_ui32(9);
  fbb.Finish(root.Finish());
  const ByteBuffer original(fbb.GetBufferPointer(),
                            fbb.GetBufferPointer() + fbb.GetSize());
  for (const char* text : {"put object.i32 2", "put object_vector[0].i32 2",
                           "patch { put ui32 1; put object_vector[1].i32 2 }"})
    expectRebuild(original, text);
  expectInPlace(original, "put ui32 1");
  expectInPlace(original, "put i32_vector[1] 5");

  // A union member also referenced from a vector of unions.
  flatbuffers::FlatBufferBuilder unions;
  const auto integer = matcher_test::CreateInteger(unions, 3);
  const auto tags = unions.CreateVector(
      std::vector<matcher_test::Number>{matcher_test::Number::Integer});
  const auto members = unions.CreateVector(
      std::vector<flatbuffers::Offset<void>>{integer.Union()});
  matcher_test::TestSchemaBuilder owner(unions);
  owner.add_number_type(matcher_test::Number::Integer);
  owner.add_number(integer.Union());
  owner.add_number_vector_type(tags);
  owner.add_number_vector(members);
  unions.Finish(owner.Finish());
  const ByteBuffer sharedUnion(unions.GetBufferPointer(),
                               unions.GetBufferPointer() + unions.GetSize());
  expectRebuild(sharedUnion, "put number.Integer.value 4");
  expectRebuild(sharedUnion, "put number_vector[0].Integer.value 4");

  // A scalar vector two fields share.
  flatbuffers::FlatBufferBuilder twice;
  const auto values = twice.CreateVector(std::vector<int32_t>{1, 2});
  matcher_test::TestSchemaBuilder both(twice);
  both.add_i32_vector(values);
  both.add_ui32_vector(
      flatbuffers::Offset<flatbuffers::Vector<uint32_t>>(values.o));
  twice.Finish(both.Finish());
  const ByteBuffer aliased(twice.GetBufferPointer(),
                           twice.GetBufferPointer() + twice.GetSize());
  expectRebuild(aliased, "put i32_vector[0] 3");
}

// Point `field`'s vtable entry in the root table at `target`, a byte offset
// into the document. The verifier accepts overlapping objects.
void repoint(ByteBuffer& bytes, flatbuffers::voffset_t field, size_t target) {
  auto* root =
      const_cast<flatbuffers::Table*>(flatbuffers::GetAnyRoot(bytes.data()));
  auto* base = reinterpret_cast<uint8_t*>(root);
  auto* vtable = const_cast<uint8_t*>(root->GetVTable());
  flatbuffers::WriteScalar<flatbuffers::voffset_t>(
      vtable + field,
      static_cast<flatbuffers::voffset_t>(target - (base - bytes.data())));
}

TEST_F(EditInPlace, RefusesWritesIntoOverlappingObjects) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto ints = fbb.CreateVector(std::vector<int32_t>{1, 2});
  matcher_test::TestSchemaBuilder root(fbb);
  root.add_i32(1);
  root.add_ui32(2);
  root.add_i32_vector(ints);
  fbb.Finish(root.Finish());
  const ByteBuffer original(fbb.GetBufferPointer(),
                            fbb.GetBufferPointer() + fbb.GetSize());
  const auto* table =
      flatbuffers::GetRoot<matcher_test::TestSchema>(original.data());
  const auto offsetOf = [&](const void* at) {
    return static_cast<size_t>(static_cast<const uint8_t*>(at)
                               - original.data());
  };
  const auto i32 =
      offsetOf(reinterpret_cast<const flatbuffers::Table*>(table)->GetAddressOf(
          matcher_test::TestSchema::VT_I32));
  const auto length = offsetOf(table->i32_vector());  // Its length prefix.

  // ui32 shares i32's bytes, so writing either would change both.
  auto sibling = original;
  repoint(sibling, matcher_test::TestSchema::VT_UI32, i32);
  ASSERT_TRUE(verifyBuffer(*schema_, sibling));
  expectRebuild(sibling, "put i32 5");
  expectRebuild(sibling, "put ui32 5");

  // ui32 lies over the vector's length, which a write would corrupt.
  auto prefix = original;
  repoint(prefix, matcher_test::TestSchema::VT_UI32, length);
  ASSERT_TRUE(verifyBuffer(*schema_, prefix));
  expectRebuild(prefix, "put ui32 1000");
  expectInPlace(prefix, "put i32 5");

  // i16 lies over the upper half of the table's own vtable offset. Entry 0
  // would mean an absent field.
  auto header = original;
  repoint(header, matcher_test::TestSchema::VT_I16,
          offsetOf(flatbuffers::GetAnyRoot(original.data())) + 2);
  ASSERT_TRUE(verifyBuffer(*schema_, header));
  expectRebuild(header, "put i16 1");
}

TEST(EditInPlaceEmbedded, LeavesNestedBuffersForARebuild) {
  constexpr auto source = R"(namespace matcher_test;
  table NestedDocument {
  v:int;
  payload:[ubyte] (nested_flatbuffer: "NestedDocument");
  d:double;
}
  root_type NestedDocument;)";
  flatbuffers::IDLOptions opts;
  opts.binary_schema_builtins = true;
  flatbuffers::Parser parser(opts);
  ASSERT_TRUE(parser.Parse(source)) << parser.error_;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder inner;
  inner.Finish(matcher_test::CreateNestedDocument(inner, 1));
  flatbuffers::FlatBufferBuilder outer;
  const auto payload =
      outer.CreateVector(inner.GetBufferPointer(), inner.GetSize());
  outer.Finish(matcher_test::CreateNestedDocument(outer, 2, payload));
  ByteBuffer bytes(outer.GetBufferPointer(),
                   outer.GetBufferPointer() + outer.GetSize());
  const auto original = bytes;
  auto request = parse(schema, "put payload[0] 9");
  ASSERT_TRUE(request);
  auto applied = editInPlace(schema, bytes, request->view());
  ASSERT_TRUE(applied);
  EXPECT_FALSE(*applied);
  EXPECT_EQ(bytes, original);
  auto scalar = parse(schema, "put v 3");
  ASSERT_TRUE(scalar);
  EXPECT_TRUE(editInPlace(schema, bytes, scalar->view()).value_or(false));
}

TEST_F(EditInPlace, ReportsErrorsWithoutWriting) {
  auto bytes = document(storedDocument());
  const auto original = bytes;
  auto request = parse(*schema_, "put i32 1");
  ASSERT_TRUE(request);

  Limits small;
  small.maxOutputBytes = bytes.size() - 1;
  auto limited = editInPlace(*schema_, bytes, request->view(), small);
  ASSERT_FALSE(limited);
  EXPECT_EQ(limited.error().code, ErrorCode::ResourceLimit);

  Limits operations;
  operations.maxOperations = 0;
  auto refused = editInPlace(*schema_, bytes, request->view(), operations);
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(bytes, original);

  auto corrupt = bytes;
  corrupt.resize(corrupt.size() / 2);
  auto invalid = editInPlace(*schema_, corrupt, request->view());
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error().code, ErrorCode::InvalidSource);
}
}  // namespace
