#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "TestSchema.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/flexbuffers.h"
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

// The bytes of the document a checked edit would produce, normalized.
ByteBuffer rebuilt(const reflection::Schema& schema, const ByteBuffer& bytes,
                   RequestView request) {
  auto result = edit(schema, bytes, request);
  EXPECT_TRUE(result) << result.error().message;
  return result ? copyBuffer(schema, *result).value() : ByteBuffer{};
}

// Applying `request` in place leaves `original` unchanged for a rebuild.
void expectFallback(const reflection::Schema& schema,
                    const ByteBuffer& original, RequestView request) {
  auto bytes = original;
  auto applied = editInPlace(schema, bytes, request);
  ASSERT_TRUE(applied) << applied.error().message;
  EXPECT_FALSE(*applied);
  EXPECT_EQ(bytes, original);
}

TEST_F(EditInPlace, ValidatesRequestsAsCheckedEditsDo) {
  const auto original = document(storedDocument());
  const auto expectSameError = [&](RequestView request) {
    auto expected = edit(*schema_, original, request);
    ASSERT_FALSE(expected);
    auto bytes = original;
    auto applied = editInPlace(*schema_, bytes, request);
    ASSERT_FALSE(applied);
    EXPECT_EQ(applied.error().code, expected.error().code);
    EXPECT_EQ(applied.error().path, expected.error().path);
    EXPECT_EQ(applied.error().operations, expected.error().operations);
    EXPECT_EQ(bytes, original);
  };
  const auto payload = [](flatbuffers::FlatBufferBuilder& b) {
    flexbuffers::Builder flex;
    flex.Int(1);
    flex.Finish();
    return b.CreateVector(flex.GetBuffer());
  };
  const auto request = [](const flatbuffers::FlatBufferBuilder& b) {
    return RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  };
  // A well-formed patch scoped to a scalar, with no children and with one.
  for (bool child : {false, true}) {
    SCOPED_TRACE(child);
    flatbuffers::FlatBufferBuilder b;
    const auto path =
        b.CreateVector(std::vector<uint32_t>{matcher_test::TestSchema::VT_I32});
    const auto empty = b.CreateVector(std::vector<uint32_t>{});
    std::vector<Operation> types;
    std::vector<flatbuffers::Offset<void>> updates;
    if (child) {
      types.push_back(Operation::Put);
      updates.push_back(wire::CreatePut(b, empty, payload(b)).Union());
    }
    const auto scope = wire::CreatePatch(b, path, b.CreateVector(types),
                                         b.CreateVector(updates));
    b.Finish(wire::CreateRequest(b, Operation::Patch, scope.Union()));
    auto scoped = request(b);
    ASSERT_TRUE(scoped);
    expectSameError(*scoped);
  }
  // A put to a vtable slot the schema does not declare.
  {
    flatbuffers::FlatBufferBuilder b;
    const auto path = b.CreateVector(std::vector<uint32_t>{250});
    b.Finish(wire::CreateRequest(b, Operation::Put,
                                 wire::CreatePut(b, path, payload(b)).Union()));
    auto undeclared = request(b);
    ASSERT_TRUE(undeclared);
    expectSameError(*undeclared);
  }
  // Operations at the root, nested or not.
  for (auto type : {Operation::Delete, Operation::Put, Operation::Patch}) {
    SCOPED_TRACE(static_cast<int>(type));
    flatbuffers::FlatBufferBuilder b;
    const auto path = b.CreateVector(std::vector<uint32_t>{});
    const auto data = type == Operation::Delete ? wire::CreateDelete(b).Union()
                      : type == Operation::Put
                          ? wire::CreatePut(b, path).Union()
                          : wire::CreatePatch(b, path).Union();
    b.Finish(wire::CreateRequest(b, type, data));
    auto root = request(b);
    ASSERT_TRUE(root);
    expectSameError(*root);
  }
}

TEST_F(EditInPlace, ReadsOnlyVerifiedScalarPayloads) {
  const auto original = document(storedDocument());
  // The second put's FlexBuffers payload no longer verifies.
  auto request = parse(*schema_, "patch {put i32 1; put ui32 2}");
  ASSERT_TRUE(request);
  auto bytes = std::move(*request).release();
  const auto* patch = wire::GetRequest(bytes.data())->operation_as_Patch();
  const auto* payload =
      static_cast<const wire::Put*>(patch->updates()->Get(1))->payload();
  bytes[static_cast<size_t>(payload->data() - bytes.data()) + payload->size()
        - 1] = 0;
  auto replay = RequestView::fromBytes(bytes);
  ASSERT_TRUE(replay);
  auto failed = edit(*schema_, original, *replay);
  ASSERT_FALSE(failed);
  auto input = original;
  auto inPlace = editInPlace(*schema_, input, *replay);
  ASSERT_FALSE(inPlace);
  EXPECT_EQ(inPlace.error().code, ErrorCode::InvalidValue);
  EXPECT_EQ(inPlace.error().message, failed.error().message);
  EXPECT_EQ(inPlace.error().path, "ui32");
  EXPECT_EQ(inPlace.error().operations, std::vector<size_t>{1});
  EXPECT_EQ(input, original);

  // A replacement table holds a FlatBuffer, never read as FlexBuffers.
  auto table = parse(*schema_, "put object {i32: 1, string: \"x\"}");
  ASSERT_TRUE(table);
  expectFallback(*schema_, original, table->view());
}

TEST_F(EditInPlace, LeavesWhatACopyCannotKeepForARebuild) {
  // A field at a vtable slot the schema does not declare.
  uint16_t past = 0;
  for (const auto* field : *schema_->root_table()->fields())
    past = std::max<uint16_t>(past, field->offset());
  flatbuffers::FlatBufferBuilder newer;
  const auto start = newer.StartTable();
  newer.AddElement<int32_t>(matcher_test::TestSchema::VT_I32, 1, 0);
  newer.AddElement<int32_t>(past + 2, 7, 0);
  newer.Finish(flatbuffers::Offset<void>(newer.EndTable(start)));
  const ByteBuffer unknown(newer.GetBufferPointer(),
                           newer.GetBufferPointer() + newer.GetSize());
  ASSERT_TRUE(verifyBuffer(*schema_, unknown));
  for (const char* text : {"put i32 2", "patch {}"}) {
    SCOPED_TRACE(text);
    auto request = parse(*schema_, text);
    ASSERT_TRUE(request);
    EXPECT_FALSE(edit(*schema_, unknown, request->view()));
    expectFallback(*schema_, unknown, request->view());
  }

  // One table read as both a TestSchema and an Integer.
  flatbuffers::FlatBufferBuilder fbb;
  const auto integer = matcher_test::CreateInteger(fbb, 3);
  matcher_test::TestSchemaBuilder root(fbb);
  root.add_object(flatbuffers::Offset<matcher_test::TestSchema>(integer.o));
  root.add_number_type(matcher_test::Number::Integer);
  root.add_number(integer.Union());
  root.add_ui32(1);
  fbb.Finish(root.Finish());
  const ByteBuffer twice(fbb.GetBufferPointer(),
                         fbb.GetBufferPointer() + fbb.GetSize());
  ASSERT_TRUE(verifyBuffer(*schema_, twice));
  auto request = parse(*schema_, "put ui32 2");
  ASSERT_TRUE(request);
  expectFallback(*schema_, twice, request->view());
}

TEST(EditInPlaceUnions, CountsStringMembersOfUnionVectors) {
  constexpr auto source = R"(
  union Pick { Text: string }
  table Root { data: [ubyte]; choices: [Pick]; x: int; }
  root_type Root;)";
  flatbuffers::IDLOptions opts;
  opts.binary_schema_builtins = true;
  // Strings as union members need a language that supports them.
  opts.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser(opts);
  ASSERT_TRUE(parser.Parse(source)) << parser.error_;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto field = [&](const char* name) {
    return schema.root_table()->fields()->LookupByKey(name)->offset();
  };

  // One string supplies both the byte vector and the union member.
  flatbuffers::FlatBufferBuilder b;
  const auto text = b.CreateString("alpha");
  const auto tags = b.CreateVector(std::vector<uint8_t>{1});
  const auto members = b.CreateVector(std::vector{text.Union()});
  const auto start = b.StartTable();
  b.AddOffset(field("data"), flatbuffers::Offset<void>(text.o));
  b.AddOffset(field("choices_type"), tags);
  b.AddOffset(field("choices"), members);
  b.AddElement<int32_t>(field("x"), 5, 0);
  b.Finish(flatbuffers::Offset<void>(b.EndTable(start)));
  const ByteBuffer shared(b.GetBufferPointer(),
                          b.GetBufferPointer() + b.GetSize());
  ASSERT_TRUE(verifyBuffer(schema, shared));

  auto element = parse(schema, "put data[0] 90");
  ASSERT_TRUE(element);
  expectFallback(schema, shared, element->view());

  auto scalar = parse(schema, "put x 6");
  ASSERT_TRUE(scalar);
  auto bytes = shared;
  auto applied = editInPlace(schema, bytes, scalar->view());
  ASSERT_TRUE(applied);
  ASSERT_TRUE(*applied);
  EXPECT_EQ(copyBuffer(schema, bytes).value(),
            rebuilt(schema, shared, scalar->view()));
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
  const auto original = document(storedDocument());
  auto request = parse(*schema_, "patch {put i32 1; put object.i32 2}");
  ASSERT_TRUE(request);

  // Request limits fail as a checked edit does.
  Limits operations;
  operations.maxOperations = 2;
  Limits depth;
  depth.maxPathDepth = 1;
  Limits size;
  size.maxRequestBytes = request->bytes().size() - 1;
  for (const auto& limits : {operations, depth, size}) {
    auto expected =
        edit(*schema_, original, request->view(), {.limits = limits});
    ASSERT_FALSE(expected);
    auto bytes = original;
    auto refused = editInPlace(*schema_, bytes, request->view(), limits);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, expected.error().code);
    EXPECT_EQ(refused.error().operations, expected.error().operations);
    EXPECT_EQ(bytes, original);
  }

  auto corrupt = original;
  corrupt.resize(corrupt.size() / 2);
  auto invalid = editInPlace(*schema_, corrupt, request->view());
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error().code, ErrorCode::InvalidSource);
}

TEST_F(EditInPlace, IgnoresOutputAndBuilderLimits) {
  // Nothing is built and the document keeps its size, whatever a rebuild's
  // output would take.
  const auto original = document(storedDocument());
  auto request = parse(*schema_, "put ui32 1");
  ASSERT_TRUE(request);
  Limits limits;
  limits.maxOutputBytes = 1;
  limits.maxBuilderBytes = 0;
  ASSERT_FALSE(edit(*schema_, original, request->view(), {.limits = limits}));
  auto bytes = original;
  auto applied = editInPlace(*schema_, bytes, request->view(), limits);
  ASSERT_TRUE(applied);
  ASSERT_TRUE(*applied);
  EXPECT_EQ(copyBuffer(*schema_, bytes).value(),
            rebuilt(*schema_, original, request->view()));
}

TEST_F(EditInPlace, LeavesADiscriminantWithoutItsValueForARebuild) {
  // A rebuild writes union types only beside their values.
  flatbuffers::FlatBufferBuilder fbb;
  const auto types = fbb.CreateVector(std::vector<matcher_test::Sparse>{});
  matcher_test::TestSchemaBuilder root(fbb);
  root.add_i32(5);
  root.add_sparse_vector_type(types);
  fbb.Finish(root.Finish());
  const ByteBuffer original(fbb.GetBufferPointer(),
                            fbb.GetBufferPointer() + fbb.GetSize());
  ASSERT_TRUE(verifyBuffer(*schema_, original));
  auto request = parse(*schema_, "put i32 7");
  ASSERT_TRUE(request);
  ASSERT_TRUE(edit(*schema_, original, request->view()));
  expectFallback(*schema_, original, request->view());
}

TEST_F(EditInPlace, RefusesWritesOverStringsAndVtables) {
  // i32 lies over a string's characters.
  {
    flatbuffers::FlatBufferBuilder fbb;
    const auto text = fbb.CreateString("abcdefgh");
    matcher_test::TestSchemaBuilder root(fbb);
    root.add_string(text);
    root.add_i32(1);
    fbb.Finish(root.Finish());
    ByteBuffer bytes(fbb.GetBufferPointer(),
                     fbb.GetBufferPointer() + fbb.GetSize());
    const auto* table =
        flatbuffers::GetRoot<matcher_test::TestSchema>(bytes.data());
    const auto characters = static_cast<size_t>(
        reinterpret_cast<const uint8_t*>(table->string()->data())
        - bytes.data());
    repoint(bytes, matcher_test::TestSchema::VT_I32, characters);
    ASSERT_TRUE(verifyBuffer(*schema_, bytes));
    auto request = parse(*schema_, "put i32 7");
    ASSERT_TRUE(request);
    expectFallback(*schema_, bytes, request->view());
  }
  // A copy of the root's vtable after the root, so ui32 can lie over it.
  {
    flatbuffers::FlatBufferBuilder fbb;
    matcher_test::TestSchemaBuilder root(fbb);
    root.add_i32(1);
    root.add_ui32(2);
    fbb.Finish(root.Finish());
    ByteBuffer bytes(fbb.GetBufferPointer(),
                     fbb.GetBufferPointer() + fbb.GetSize());
    const auto base = static_cast<size_t>(
        reinterpret_cast<const uint8_t*>(flatbuffers::GetAnyRoot(bytes.data()))
        - bytes.data());
    const auto* vtable = flatbuffers::GetAnyRoot(bytes.data())->GetVTable();
    const ByteBuffer copy(
        vtable,
        vtable + flatbuffers::ReadScalar<flatbuffers::voffset_t>(vtable));
    bytes.resize((bytes.size() + 3) & ~size_t{3});
    const auto moved = bytes.size();
    bytes.insert(bytes.end(), copy.begin(), copy.end());
    flatbuffers::WriteScalar<flatbuffers::soffset_t>(
        bytes.data() + base, static_cast<flatbuffers::soffset_t>(
                                 static_cast<int64_t>(base) - moved));
    repoint(bytes, matcher_test::TestSchema::VT_UI32, moved);
    ASSERT_TRUE(verifyBuffer(*schema_, bytes));
    auto request = parse(*schema_, "put ui32 7");
    ASSERT_TRUE(request);
    expectFallback(*schema_, bytes, request->view());
  }
}
TEST(EditInPlaceUnions, CountsStructMembersOfUnions) {
  constexpr auto source = R"(
  struct Point { x: int; }
  union Pick { Text: string, P: Point }
  table Root {
    data: [ubyte]; pick: Pick; choices: [Pick]; old: int (deprecated); x: int;
  }
  root_type Root;)";
  flatbuffers::IDLOptions opts;
  opts.binary_schema_builtins = true;
  opts.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser(opts);
  ASSERT_TRUE(parser.Parse(source)) << parser.error_;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto field = [&](const char* name) {
    return schema.root_table()->fields()->LookupByKey(name)->offset();
  };
  // The union's Point lies over data[0..3], the vector's over data[4..7].
  flatbuffers::FlatBufferBuilder b;
  const auto data = b.CreateVector(std::vector<uint8_t>(8, 1));
  const flatbuffers::Offset<void> first(data.o - 4);
  const flatbuffers::Offset<void> second(data.o - 8);
  const auto tags = b.CreateVector(std::vector<uint8_t>{2});
  const auto members = b.CreateVector(std::vector{second});
  const auto start = b.StartTable();
  b.AddOffset(field("data"), data);
  b.AddElement<uint8_t>(field("pick_type"), 2, 0);
  b.AddOffset(field("pick"), first);
  b.AddOffset(field("choices_type"), tags);
  b.AddOffset(field("choices"), members);
  b.AddElement<int32_t>(field("old"), 1, 0);
  b.AddElement<int32_t>(field("x"), 5, 0);
  b.Finish(flatbuffers::Offset<void>(b.EndTable(start)));
  const ByteBuffer shared(b.GetBufferPointer(),
                          b.GetBufferPointer() + b.GetSize());
  ASSERT_TRUE(verifyBuffer(schema, shared));
  for (const char* text : {"put data[0] 9", "put data[4] 9"}) {
    SCOPED_TRACE(text);
    auto request = parse(schema, text);
    ASSERT_TRUE(request) << request.error().message;
    expectFallback(schema, shared, request->view());
  }
  auto scalar = parse(schema, "put x 6");
  ASSERT_TRUE(scalar);
  auto bytes = shared;
  ASSERT_TRUE(editInPlace(schema, bytes, scalar->view()).value_or(false));
  EXPECT_EQ(copyBuffer(schema, bytes).value(),
            rebuilt(schema, shared, scalar->view()));
  // A deprecated field is left for a rebuild to decide.
  auto old = parse(schema, "put old 2");
  ASSERT_TRUE(old);
  expectFallback(schema, shared, old->view());
}
}  // namespace
