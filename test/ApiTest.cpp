#include <algorithm>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "../tools/ReadJson.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"
#include "src/FlexVerification.hpp"
#include "src/RequestApply.hpp"
#include "test_schema_generated.h"
using namespace fbrequest;

TEST(EnumNames, FlagNamesAreSingleFlagsAndTypedStringsStayLiteral) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "enum F:ubyte (bit_flags) { A, B, C } table R { f:F; } root_type R;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto named = parse(schema, "put f C");
  auto value = parse(schema, "put f 4");
  ASSERT_TRUE(named);
  ASSERT_TRUE(value);
  EXPECT_EQ(describe(schema, named->view())->format(),
            describe(schema, value->view())->format());
  // Combined flags take a numeric mask, as in table JSON.
  EXPECT_FALSE(parse(schema, R"(put f "A B")"));
  EXPECT_FALSE(parse(schema, "put f A|B"));
  // A typed string is literal text, never an enum name.
  auto path = resolvePath(schema, "f");
  ASSERT_TRUE(path);
  EXPECT_FALSE(put(*path, "C"));
  EXPECT_TRUE(put(*path, 4));
}

TEST(EnumNames, EncodeExactlyAsTheirNumeralsAndReplayBound) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "enum E:ulong { Zero = 0, One = 1, Top = 9223372036854775807, "
      "Past = 9223372036854775808, High = 18446744073709551615 } "
      "enum S:byte { Low = -128, Mid = 0 } "
      "table R { e:E; es:[E]; s:S; } root_type R;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const std::pair<const char*, const char*> spellings[] = {
      {"put e One", "put e 1"},
      {"put e Top", "put e 9223372036854775807"},
      {"put e Past", "put e 9223372036854775808"},
      {"put e High", "put e 18446744073709551615"},
      {"put es [One, High, Top]",
       "put es [1, 18446744073709551615, 9223372036854775807]"},
      {"put s Low", "put s -128"},
  };
  for (const auto& [named, numeral] : spellings) {
    SCOPED_TRACE(named);
    auto byName = parse(schema, named);
    auto byNumber = parse(schema, numeral);
    ASSERT_TRUE(byName);
    ASSERT_TRUE(byNumber);
    const auto a = byName->view().bytes();
    const auto b = byNumber->view().bytes();
    EXPECT_TRUE(std::ranges::equal(a, b));
    auto bound = bindSchema(byName->view(), "enums/1");
    ASSERT_TRUE(bound);
    auto replayed = readBound(*bound, "enums/1");
    ASSERT_TRUE(replayed);
    EXPECT_TRUE(std::ranges::equal(replayed->bytes(), b));
  }
}

namespace {
// Overwrite a stored Type::index in a serialized schema.
void setIndex(const reflection::Type* type, int32_t index) {
  auto* slot = const_cast<uint8_t*>(
      reinterpret_cast<const flatbuffers::Table*>(type)->GetAddressOf(
          reflection::Type::VT_INDEX));
  ASSERT_NE(slot, nullptr);
  flatbuffers::WriteScalar<int32_t>(slot, index);
}
}  // namespace

TEST(SchemaBuffer, RefusesTypeIndicesOutsideTheSchema) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "table C { x:int; } struct S { a:int; } struct P { s:S; } "
      "enum E:byte { A, B } union U { C } "
      "table R { child:C; e:E; u:U; list:[C]; p:P; es:[E]; } root_type R;"));
  parser.Serialize();
  const auto* begin = parser.builder_.GetBufferPointer();
  const ByteBuffer original(begin, begin + parser.builder_.GetSize());
  ASSERT_TRUE(SchemaBuffer::fromBytes(original));

  auto objectIndex = [](const reflection::Schema& schema, const char* name) {
    for (uint32_t i = 0; i < schema.objects()->size(); ++i)
      if (schema.objects()->Get(i)->name()->string_view() == name)
        return static_cast<int32_t>(i);
    return -1;
  };
  auto field = [](const reflection::Schema& schema, const char* object,
                  const char* name) {
    const auto* def = schema.objects()->LookupByKey(object);
    return def->fields()->LookupByKey(name)->type();
  };
  struct Case {
    const char* what;
    std::function<void(const reflection::Schema&)> mutate;
  };
  const Case cases[] = {
      {"table field", [&](auto& s) { setIndex(field(s, "R", "child"), 1000); }},
      {"negative table field",
       [&](auto& s) { setIndex(field(s, "R", "child"), -2); }},
      {"enum field", [&](auto& s) { setIndex(field(s, "R", "e"), 1000); }},
      {"union field", [&](auto& s) { setIndex(field(s, "R", "u"), 1000); }},
      {"union tag field",
       [&](auto& s) { setIndex(field(s, "R", "u_type"), 1000); }},
      {"table vector element",
       [&](auto& s) { setIndex(field(s, "R", "list"), 1000); }},
      {"enum vector element",
       [&](auto& s) { setIndex(field(s, "R", "es"), 1000); }},
      {"union member",
       [&](auto& s) {
         const auto* u = s.enums()->LookupByKey("U");
         setIndex(u->values()->LookupByKey(1)->union_type(), 1000);
       }},
      {"enum underlying type",
       [&](auto& s) {
         setIndex(s.enums()->LookupByKey("E")->underlying_type(), 1000);
       }},
      {"struct containing a table",
       [&](auto& s) { setIndex(field(s, "P", "s"), objectIndex(s, "C")); }},
      {"struct containing itself",
       [&](auto& s) { setIndex(field(s, "P", "s"), objectIndex(s, "P")); }},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.what);
    auto bytes = original;
    c.mutate(*reflection::GetSchema(bytes.data()));
    auto loaded = SchemaBuffer::fromBytes(std::move(bytes));
    EXPECT_FALSE(loaded);
    if (loaded) continue;
    EXPECT_EQ(loaded.error().code, ErrorCode::InvalidSchema);
    EXPECT_TRUE(loaded.error().message.starts_with("invalid binary schema: "))
        << loaded.error().message;
  }
}

TEST(SchemaBuffer, RefusesARootTableOutsideTheObjects) {
  // A valid objects vector, and a separately stored root whose only field
  // names a missing object. Paths start at the root, so it must be checked.
  flatbuffers::FlatBufferBuilder fbb;
  auto intType = reflection::CreateType(fbb, reflection::Int);
  auto x = reflection::CreateFieldDirect(fbb, "x", intType, 0, 4);
  std::vector<flatbuffers::Offset<reflection::Field>> fields{x};
  auto listed = reflection::CreateObjectDirect(fbb, "R", &fields);
  auto badType =
      reflection::CreateType(fbb, reflection::Obj, reflection::None, 1000);
  auto child = reflection::CreateFieldDirect(fbb, "child", badType, 0, 4);
  std::vector<flatbuffers::Offset<reflection::Field>> rootFields{child};
  auto separate = reflection::CreateObjectDirect(fbb, "R", &rootFields);
  std::vector<flatbuffers::Offset<reflection::Object>> objects{listed};
  std::vector<flatbuffers::Offset<reflection::Enum>> enums;
  fbb.Finish(reflection::CreateSchemaDirect(fbb, &objects, &enums, nullptr,
                                            nullptr, separate),
             reflection::SchemaIdentifier());
  ByteBuffer bytes(fbb.GetBufferPointer(),
                   fbb.GetBufferPointer() + fbb.GetSize());
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  ASSERT_TRUE(reflection::VerifySchemaBuffer(verifier));
  auto loaded = SchemaBuffer::fromBytes(std::move(bytes));
  ASSERT_FALSE(loaded);
  EXPECT_EQ(loaded.error().code, ErrorCode::InvalidSchema);
}

TEST(SchemaBuffer, VerifiesRootAndPreservesBorrowedPathsAcrossMoves) {
  static_assert(!std::is_copy_constructible_v<SchemaBuffer>);
  auto serialize = [](const char* definition) {
    flatbuffers::Parser parser;
    EXPECT_TRUE(parser.Parse(definition));
    parser.Serialize();
    const auto* begin = parser.builder_.GetBufferPointer();
    return ByteBuffer(begin, begin + parser.builder_.GetSize());
  };
  EXPECT_EQ(SchemaBuffer::fromBytes({}).error().code, ErrorCode::InvalidSchema);
  EXPECT_EQ(
      SchemaBuffer::fromBytes(serialize("table Root { x:int; }")).error().code,
      ErrorCode::InvalidSchema);
  auto bytes = serialize("table Root { x:int; } root_type Root;");
  auto owner = SchemaBuffer::fromBytes(bytes);
  ASSERT_TRUE(owner);
  bytes[4] ^= 1;
  EXPECT_EQ(SchemaBuffer::fromBytes(bytes).error().code,
            ErrorCode::InvalidSchema);
  bytes[4] ^= 1;
  bytes.resize(bytes.size() / 2);
  EXPECT_EQ(SchemaBuffer::fromBytes(bytes).error().code,
            ErrorCode::InvalidSchema);
  auto path = resolvePath(owner->schema(), "x");
  ASSERT_TRUE(path);
  auto moved = std::move(*owner);
  EXPECT_EQ(&path->schema(), &moved.schema());
  auto other = SchemaBuffer::fromBytes(serialize("table T {} root_type T;"));
  ASSERT_TRUE(other);
  *other = std::move(moved);
  EXPECT_EQ(&path->schema(), &other->schema());
  EXPECT_TRUE(put(*path, 42));
  EXPECT_TRUE(PatchBuilder(other->schema()).put("x", 42).finish());
}

TEST(Replay, VerifiesSchemaIdentityBeforeExposingOriginalBytes) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; } root_type Root;"));
  parser.Serialize();
  auto request = fbrequest::parse(
      *reflection::GetSchema(parser.builder_.GetBufferPointer()), "put x 1");
  ASSERT_TRUE(request);
  EXPECT_EQ(bindSchema(request->view(), "").error().code,
            ErrorCode::InvalidArgument);
  auto envelope = bindSchema(request->view(), "example/1");
  ASSERT_TRUE(envelope);
  EXPECT_EQ(readBound(*envelope, "").error().code, ErrorCode::InvalidArgument);
  auto replay = readBound(*envelope, "example/1");
  ASSERT_TRUE(replay);
  Request retained(*replay);
  EXPECT_NE(retained.bytes().data(), replay->bytes().data());
  auto inspected = BoundRequestView::fromBytes(*envelope);
  ASSERT_TRUE(inspected);
  EXPECT_EQ(inspected->schemaId(), "example/1");
  EXPECT_EQ(inspected->schemaId().data(),
            flatbuffers::GetRoot<wire::BoundRequest>(envelope->data())
                ->schema_id()
                ->c_str());
  EXPECT_EQ(inspected->request().bytes().data(), replay->bytes().data());
  EXPECT_TRUE(std::ranges::equal(replay->bytes(), request->bytes()));
  EXPECT_EQ(readBound(*envelope, "example/2").error().code,
            ErrorCode::SchemaMismatch);
  EXPECT_FALSE(readBound(request->bytes(), "example/1"));
  EXPECT_TRUE(RequestView::fromBytes(request->bytes()));
  EXPECT_FALSE(BoundRequestView::fromBytes(request->bytes()));
  (*envelope)[4] ^= 1;
  EXPECT_FALSE(BoundRequestView::fromBytes(*envelope));
  envelope->resize(7);
  EXPECT_FALSE(BoundRequestView::fromBytes(*envelope));
  EXPECT_FALSE(readBound(*envelope, "example/1"));
  envelope->clear();
  EXPECT_TRUE(std::ranges::equal(retained.bytes(), request->bytes()));
  EXPECT_EQ(retained.operation(), Operation::Put);
}

TEST(Replay, RejectsEmptyStoredIdentityAndMalformedNestedRequests) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; } root_type Root;"));
  parser.Serialize();
  auto request = fbrequest::parse(
      *reflection::GetSchema(parser.builder_.GetBufferPointer()), "put x 1");
  ASSERT_TRUE(request);
  for (bool empty : {true, false}) {
    flatbuffers::FlatBufferBuilder b;
    const auto id = b.CreateString(empty ? "" : "example/1");
    const auto data =
        empty ? b.CreateVector(request->bytes().data(), request->bytes().size())
              : b.CreateVector(std::vector<uint8_t>{1, 2, 3});
    b.Finish(wire::CreateBoundRequest(b, id, data), "FBRQ");
    std::span<const uint8_t> bytes(b.GetBufferPointer(), b.GetSize());
    auto result = BoundRequestView::fromBytes(bytes);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::InvalidRequest);
    EXPECT_EQ(readBound(bytes, "other").error().code,
              ErrorCode::SchemaMismatch);
    if (!empty) {
      auto nested = readBound(bytes, "example/1");
      ASSERT_FALSE(nested);
      EXPECT_EQ(nested.error().code, ErrorCode::InvalidRequest);
      EXPECT_EQ(nested.error().message,
                "invalid embedded request: invalid request size");
      EXPECT_EQ(result.error().message, nested.error().message);
    }
    EXPECT_EQ(RequestView::fromBytes(bytes).error().message,
              "bound request requires readBound or BoundRequestView");
    EXPECT_EQ(Request::fromBytes(ByteBuffer(bytes.begin(), bytes.end()))
                  .error()
                  .message,
              "bound request requires readBound or BoundRequestView");
  }
}

TEST(Replay, PreservesLoaderDiagnosticsForOwnedAndBorrowedRequests) {
  auto check = [](std::span<const uint8_t> bytes, std::string_view message) {
    auto view = RequestView::fromBytes(bytes);
    ASSERT_FALSE(view);
    EXPECT_EQ(view.error().code, ErrorCode::InvalidRequest);
    EXPECT_EQ(view.error().message, message);
    auto owner = Request::fromBytes(ByteBuffer(bytes.begin(), bytes.end()));
    ASSERT_FALSE(owner);
    EXPECT_EQ(owner.error().code, view.error().code);
    EXPECT_EQ(owner.error().message, message);
  };
  alignas(8) uint8_t buffer[16]{};
  auto misaligned =
      RequestView::fromBytes(std::span<const uint8_t>(buffer).subspan(1));
  ASSERT_FALSE(misaligned);
  EXPECT_EQ(misaligned.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(misaligned.error().message, "unaligned request storage");
  check(buffer, "invalid request envelope");
  flatbuffers::FlatBufferBuilder b;
  wire::FinishRequestBuffer(b, wire::CreateRequest(b));
  check({b.GetBufferPointer(), b.GetSize()}, "missing request operation");
  b.Clear();
  wire::FinishRequestBuffer(b,
                            wire::CreateRequest(b, static_cast<Operation>(255),
                                                wire::CreateDelete(b).Union()));
  check({b.GetBufferPointer(), b.GetSize()}, "unknown request operation");
}

TEST(Diagnostics, OwnsDynamicMessagesAndPreservesInvalidReadPaths) {
  const auto detail = std::string("unsupported field ");
  Error error{ErrorCode::InvalidArgument, detail + "n", 5};
  EXPECT_EQ(error.message, "unsupported field n");
  EXPECT_EQ(error.position, 5U);
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { n:int; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto invalid = exists(schema, {}, "missing.n");
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error().path, "missing");
  EXPECT_EQ(invalid.error().position, 0u);
  EXPECT_EQ(invalid.error().code, ErrorCode::InvalidPath);
}

TEST(PathDiagnostics, ResolvesAndAppendsWithLocalDiagnostics) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Item { n:int; } union Pick { Item } table Root { "
                   "child:Root; list:[Item]; pick:Pick; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto list = resolvePath(schema, "list");
  ASSERT_TRUE(list);
  auto member = list->append("[1].n");
  ASSERT_TRUE(member);
  EXPECT_EQ(member->text(), "list[1].n");
  EXPECT_EQ(&member->schema(), &schema);
  EXPECT_EQ(list->append("").error().message, "empty relative path");
  EXPECT_EQ(list->append("[x]").error().path, "[x]");
  EXPECT_EQ(list->append("n").error().path, "n");
  EXPECT_EQ(list->append("[0].unknown.more").error().path, "[0].unknown");
  auto suffix = list->append("[1]x");
  ASSERT_FALSE(suffix);
  EXPECT_EQ(suffix.error().path, "[1]x");
  EXPECT_EQ(suffix.error().position, 3u);
  EXPECT_EQ(suffix.error().message, "unexpected text after path");
  for (auto text : {"", "[x]", "n", "[0].unknown.more"}) {
    SCOPED_TRACE(text);
    auto failed = list->append(text);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().code, ErrorCode::InvalidPath);
    EXPECT_EQ(failed.error().position,
              std::string_view(text).starts_with("[0]") ? 4u : 0u);
  }
  auto child = resolvePath(schema, "child");
  ASSERT_TRUE(child);
  auto failed = child->append("list[1].bad.n");
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().path, "list[1].bad");
  EXPECT_EQ(failed.error().position, 8u);
  auto trailing = resolvePath(schema, "list[1].n x");
  ASSERT_FALSE(trailing);
  EXPECT_EQ(trailing.error().message, "unexpected text after path");
  EXPECT_EQ(trailing.error().position, 9u);

  flatbuffers::Parser structs;
  ASSERT_TRUE(structs.Parse("table T { x:int; }"));
  structs.Serialize();
  const auto& rootless =
      *reflection::GetSchema(structs.builder_.GetBufferPointer());
  auto unresolved = resolvePath(rootless, "x");
  ASSERT_FALSE(unresolved);
  EXPECT_EQ(unresolved.error().code, ErrorCode::InvalidSchema);
  EXPECT_EQ(unresolved.error().message, "schema needs a root table");
}

TEST(PathDiagnostics, LocatesSegmentsInLocalAndRequestText) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Item { n:int; } union Pick { Item } table Root { "
                   "child:Root; list:[Item]; pick:Pick; } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{}"));
  const ByteBuffer source(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto check = [&](std::string name, size_t start, std::string prefix) {
    SCOPED_TRACE(name);
    auto path = resolvePath(schema, name);
    ASSERT_FALSE(path);
    EXPECT_EQ(path.error().path, prefix);
    EXPECT_EQ(path.error().position, start);
    auto read = get(schema, source, name);
    ASSERT_FALSE(read);
    EXPECT_EQ(read.error().path, prefix);
    EXPECT_EQ(read.error().position, start);
    auto write = put(schema, name, 3);
    ASSERT_FALSE(write);
    EXPECT_EQ(write.error().path, prefix);
    EXPECT_EQ(write.error().position, start);
    auto scoped = PatchBuilder(schema, "child").put(name, 3).finish();
    ASSERT_FALSE(scoped);
    EXPECT_EQ(scoped.error().path, prefix);
    EXPECT_EQ(scoped.error().position, start);
    const std::string before = "patch child {delete list; put ";
    auto parsed = parse(schema, before + name + " 3}");
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().operations, std::vector<size_t>{1});
    EXPECT_EQ(parsed.error().path, prefix);
    EXPECT_EQ(parsed.error().position, before.size() + start);
  };
  check("list.n", 4, "list");
  check("child.list.n", 10, "child.list");
  check("list[-1].n", 4, "list[-1]");
  check("list[4294967296].n", 4, "list[4294967296]");
  check("list[1.n", 4, "list[1");
  check("list[1].unknown.n", 8, "list[1].unknown");
  check("pick.Other.n", 5, "pick.Other");
  check("child..list", 6, "child.");
  std::string deep;
  for (int i = 0; i < 80; ++i) deep += "child.";
  check(deep + "unknown.tail", deep.size(), deep + "unknown");
  auto missing = get(schema, source, "pick.Item.n");
  ASSERT_TRUE(missing);
  EXPECT_FALSE(missing->stored);
}

TEST(RequestGrammar, RequiresTokenBoundariesAndRootTable) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; xs:[int]; }"));
  parser.Serialize();
  const auto* schema =
      reflection::GetSchema(parser.builder_.GetBufferPointer());
  ASSERT_EQ(schema->root_table(), nullptr);
  EXPECT_EQ(parse(*schema, "patch {}").error().code, ErrorCode::InvalidSchema);
  auto checkPaths = [](const reflection::Schema& s, ErrorCode code) {
    EXPECT_EQ(put(s, "missing", 1).error().code, code);
    EXPECT_EQ(remove(s, "missing").error().code, code);
    EXPECT_EQ(insert(s, "missing[0]", 1).error().code, code);
    EXPECT_EQ(get(s, {}, "missing").error().code, code);
    EXPECT_EQ(exists(s, {}, "missing").error().code, code);
    EXPECT_EQ(edit(s, {}, "put missing 1").error().code, code);
    EXPECT_EQ(PatchBuilder(s).remove("missing").finish().error().code, code);
  };
  checkPaths(*schema, ErrorCode::InvalidSchema);
  EXPECT_FALSE(verifyBuffer(*schema, {}));
  EXPECT_EQ(copyBuffer(*schema, {}).error().code, ErrorCode::InvalidSchema);
  flatbuffers::Parser rooted;
  ASSERT_TRUE(rooted.Parse("table Root { x:int; xs:[int]; } root_type Root;"));
  rooted.Serialize();
  schema = reflection::GetSchema(rooted.builder_.GetBufferPointer());
  checkPaths(*schema, ErrorCode::InvalidPath);
  EXPECT_EQ(get(*schema, {}, "x").error().code, ErrorCode::InvalidSource);
  EXPECT_EQ(edit(*schema, {}, "put x 1").error().code,
            ErrorCode::InvalidSource);
  for (auto text : {"putx 5", "deletex", "put xs[0]5", "patch {putx 1}"})
    EXPECT_FALSE(parse(*schema, text)) << text;
  EXPECT_TRUE(parse(*schema, "put xs[0] 5"));
  EXPECT_TRUE(parse(*schema, "patch {delete x; put x 1}"));
  EXPECT_FALSE(parse(*schema, std::string_view("put x 1\0x", 9)));
}

TEST(RequestGrammar, SkipsWhitespaceInPatchesAndTableLists) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Child { x:int; } table Root { x:int; child:Child; "
                   "items:[Child]; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto equivalent = [&](std::string_view compact,
                              std::string_view spaced) {
    SCOPED_TRACE(spaced);
    auto expected = parse(schema, compact);
    auto actual = parse(schema, spaced);
    ASSERT_TRUE(expected);
    ASSERT_TRUE(actual);
    EXPECT_TRUE(std::ranges::equal(expected->bytes(), actual->bytes()));
  };
  equivalent("patch {put x 1}", "patch  {put x 1}");
  equivalent("patch {}", "patch\t{\r\n  }");
  equivalent("patch {put x 1; patch child {put x 2}}",
             "patch \n{\n put x 1 \t ;   \npatch child{\tput x 2\r\n}\n}");
  equivalent("put items []", "put items \t [ \n ]");
  equivalent("put items [{x:1}]", "put items [{x:1}  ]");
  equivalent("patch {put items [{x:1},{x:2}]; put x 3}",
             "patch {\nput items  [ {x:1} ,\n {x:2},\t] ;  put x 3\n}");
  for (auto text :
       {"put items [,]", "put items [{x:1},,]", "put items [{x:1} {x:2}]",
        "put items[0]{x:1}", "patch {put x 1; \n}"})
    EXPECT_FALSE(parse(schema, text)) << text;

  constexpr std::string_view unknown = "patch {\n put x 1;  \t move x 2 }";
  auto failed = parse(schema, unknown);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().code, ErrorCode::UnknownOperation);
  EXPECT_EQ(failed.error().position, unknown.find("move"));
  EXPECT_TRUE(failed.error().path.empty());
  EXPECT_EQ(failed.error().operations, (std::vector<size_t>{1}));
  constexpr std::string_view separator = "patch {put x 1  \r\n delete x}";
  failed = parse(schema, separator);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(failed.error().position, separator.find("delete"));
  EXPECT_TRUE(failed.error().path.empty());
  EXPECT_TRUE(failed.error().operations.empty());

  constexpr std::string_view missing = "patch {patch child {put x 1 ";
  failed = parse(schema, missing);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(failed.error().position, missing.size());
  EXPECT_EQ(failed.error().path, "child");
  EXPECT_EQ(failed.error().operations, (std::vector<size_t>{0}));

  constexpr std::string_view nested =
      "patch {put x 1; patch child {put x 2; put bad 3}}";
  failed = parse(schema, nested);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().code, ErrorCode::InvalidPath);
  EXPECT_EQ(failed.error().position, nested.find("bad"));
  EXPECT_EQ(failed.error().path, "bad");
  EXPECT_EQ(failed.error().operations, (std::vector<size_t>{1, 1}));
}

TEST(NestedDocument, ChecksEmbeddedRootsWithSharedDepthBudget) {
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
  auto wrap = [](const ByteBuffer& child) {
    flatbuffers::FlatBufferBuilder b;
    b.Finish(matcher_test::CreateNestedDocument(b, 123, b.CreateVector(child)));
    return ByteBuffer(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
  };
  auto generated = [](const ByteBuffer& bytes) {
    flatbuffers::Verifier verifier(bytes.data(), bytes.size());
    return verifier.VerifyBuffer<matcher_test::NestedDocument>(nullptr);
  };
  flatbuffers::FlatBufferBuilder b;
  b.Finish(matcher_test::CreateNestedDocument(b, 5));
  ByteBuffer leaf(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
  // A plain byte vector need only be 4-aligned. The double is 8-aligned
  // relative to the embedded buffer even when its absolute address is not.
  flatbuffers::FlatBufferBuilder inner;
  inner.Finish(matcher_test::CreateNestedDocument(inner, 1, 0, 3.5));
  bool sawMisaligned = false;
  for (size_t pad = 1; pad <= 4; ++pad) {
    flatbuffers::FlatBufferBuilder outer;
    outer.CreateVector(ByteBuffer(pad));
    auto payload =
        outer.CreateVector(inner.GetBufferPointer(), inner.GetSize());
    outer.Finish(matcher_test::CreateNestedDocument(outer, 1, payload));
    ByteBuffer doc(outer.GetBufferPointer(),
                   outer.GetBufferPointer() + outer.GetSize());
    const auto* root =
        flatbuffers::GetRoot<matcher_test::NestedDocument>(doc.data());
    sawMisaligned |= (root->payload()->data() - doc.data()) % 8 == 4;
    ASSERT_TRUE(generated(doc));
    EXPECT_TRUE(verifyBuffer(schema, doc));
    EXPECT_TRUE(edit(schema, doc, "put v 2"));
    EXPECT_TRUE(copyBuffer(schema, doc));
  }
  EXPECT_TRUE(sawMisaligned);
  auto input = wrap(leaf);
  ASSERT_TRUE(generated(input));
  ASSERT_TRUE(verifyBuffer(schema, input));
  std::string replacement = "put payload [";
  for (auto byte : input) replacement += std::to_string(byte) + ",";
  replacement += "]";
  for (const auto& text : {std::string("patch {}"), replacement}) {
    auto result = edit(schema, input, text);
    ASSERT_TRUE(result) << result.error().message;
    EXPECT_TRUE(generated(*result));
  }
  auto truncated = leaf;
  truncated.erase(truncated.begin());
  for (const auto& bad : {ByteBuffer{}, ByteBuffer{1, 2, 3}, truncated}) {
    auto invalid = wrap(bad);
    EXPECT_FALSE(generated(invalid));
    EXPECT_FALSE(verifyBuffer(schema, invalid));
    EXPECT_FALSE(edit(schema, invalid, "patch {}"));
  }
  for (const char* text :
       {"put payload []", "put payload [1,2,3]", "delete payload[0]"})
    EXPECT_FALSE(edit(schema, input, text)) << text;
  flatbuffers::Parser stripped;
  ASSERT_TRUE(stripped.Parse(source));
  stripped.Serialize();
  const auto& opaque =
      *reflection::GetSchema(stripped.builder_.GetBufferPointer());
  EXPECT_TRUE(verifyBuffer(opaque, wrap({1, 2, 3})));
  for (unsigned depth = 2; depth < 64; ++depth) input = wrap(input);
  EXPECT_TRUE(verifyBuffer(schema, input));
  EXPECT_FALSE(verifyBuffer(schema, wrap(input)));
}

TEST(NestedDocument, FlexbufferAttributesUseTheirOwnVerifier) {
  flatbuffers::IDLOptions opts;
  opts.binary_schema_builtins = true;
  flatbuffers::Parser parser(opts);
  ASSERT_TRUE(parser.Parse(
      "table Root { data:[ubyte] (flexbuffer); } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder b;
  b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(b.StartTable())));
  const std::span<const uint8_t> empty(b.GetBufferPointer(), b.GetSize());
  EXPECT_TRUE(edit(schema, empty, "put data [1,4,1]"));
  EXPECT_FALSE(edit(schema, empty, "put data [1,2,3]"));
  EXPECT_FALSE(edit(schema, empty, "put data []"));
}

namespace {
ByteBuffer nestedFlex(size_t depth, bool share) {
  flexbuffers::Builder builder;
  std::vector<size_t> starts;
  for (size_t i = 0; i < depth; ++i) starts.push_back(builder.StartVector());
  builder.Int(1);
  while (!starts.empty()) {
    if (share) builder.ReuseValue(builder.LastValue());
    builder.EndVector(starts.back(), false, false);
    starts.pop_back();
  }
  builder.Finish();
  return builder.GetBuffer();
}
}  // namespace

namespace {
// Wraps `value` in `levels` vectors, the innermost holding it alone.
ByteBuffer wrappedFlex(size_t levels, auto value) {
  flexbuffers::Builder builder;
  std::vector<size_t> starts;
  for (size_t i = 0; i < levels; ++i) starts.push_back(builder.StartVector());
  value(builder);
  while (!starts.empty()) {
    builder.EndVector(starts.back(), false, false);
    starts.pop_back();
  }
  builder.Finish();
  return builder.GetBuffer();
}
}  // namespace

TEST(RequestValidation, BoundsSharedVectorVisitsAndContainerDepth) {
  // The library's limit counts every vector-like value, leaves included.
  const auto integer = [](flexbuffers::Builder& b) { b.Int(1); };
  const auto string = [](flexbuffers::Builder& b) { b.String("x"); };
  const auto typed = [](flexbuffers::Builder& b) {
    b.Vector(std::vector<int>{1, 2});
  };
  for (size_t levels : {63, 64, 65}) {
    for (auto* value : {+integer, +string, +typed}) {
      auto bytes = wrappedFlex(levels, *value);
      const bool fits = levels + (value != +integer) <= 64;
      EXPECT_EQ(flexbuffers::VerifyBuffer(bytes.data(), bytes.size()), fits);
      EXPECT_EQ(detail::verifyFlexBuffer(bytes), fits) << levels;
    }
  }
  EXPECT_TRUE(detail::verifyFlexBuffer(nestedFlex(64, false)));
  EXPECT_FALSE(detail::verifyFlexBuffer(nestedFlex(64, true)));

  // Each malformed length or offset is caught by the walk, before the
  // library verifier, so these never reach it.
  const ByteBuffer shortVector{3, 0, 4, 2, 40, 1};   // No type bytes.
  const ByteBuffer farOffset{3, 1, 2, 3, 9, 40, 1};  // Before the start.
  const ByteBuffer noLength{0, 40, 1};               // Length before 0.
  const ByteBuffer badWidth{1, 0, 4, 2, 40, 3};      // Root width 3.
  const ByteBuffer cycle{1, 0, 40, 2, 40, 1};
  // A width-8 slot that runs past the end, so its type byte would too.
  const ByteBuffer wideSlot{1, 0, 0, 0, 0, 0, 0, 0, 0, 43, 1};
  // An empty vector, but behind a three-byte root offset.
  const ByteBuffer oddRoot{0, 0, 0, 1, 0, 0, 40, 3};
  for (const auto* bytes : {&shortVector, &farOffset, &noLength, &badWidth,
                            &cycle, &wideSlot, &oddRoot})
    EXPECT_FALSE(detail::FlexShape(*bytes).valid());
  // A map whose keys vector claims a width of three bytes.
  flexbuffers::Builder single;
  auto map = single.StartMap();
  single.Int("a", 1);
  single.EndMap(map);
  single.Finish();
  auto oddKeys = single.GetBuffer();
  ASSERT_TRUE(detail::FlexShape(oddKeys).valid());
  const size_t width = size_t{1} << (oddKeys[oddKeys.size() - 2] & 3);
  ASSERT_EQ(oddKeys.back(), 1u);
  const auto slot = oddKeys.size() - 3;
  const auto start = slot - oddKeys[slot];
  oddKeys[start - 2 * width] = 3;
  EXPECT_FALSE(detail::FlexShape(oddKeys).valid());

  // Every use of a shared child counts towards one entry per byte. This
  // child spends three bytes per entry, so even a few uses of it exceed
  // the budget.
  flexbuffers::Builder builder;
  auto outer = builder.StartVector();
  auto inner = builder.StartVector();
  for (int i = 0; i < 4000; ++i) builder.Int(i);
  builder.EndVector(inner, false, false);
  const auto child = builder.LastValue();
  for (int i = 1; i < 8; ++i) builder.ReuseValue(child);
  builder.EndVector(outer, false, false);
  builder.Finish();
  EXPECT_FALSE(detail::verifyFlexBuffer(builder.GetBuffer()));
}

namespace {
void putUint(ByteBuffer& bytes, size_t pos, uint64_t value, size_t width) {
  for (size_t i = 0; i < width; ++i)
    bytes[pos + i] = static_cast<uint8_t>(value >> (8 * i));
}
}  // namespace

// The library checks a key by scanning past zero bytes and loops over
// every element of each distinct key vector, even overlapping ones. The
// walk charges both and requires each key to end inside the buffer.
TEST(RequestValidation, BoundsKeyVerificationWork) {
  // No zero byte follows the key at offset 0.
  const ByteBuffer unterminated{'a', 1, 2, 1, 1, 1, 5, 4, 2, 36, 1};
  EXPECT_FALSE(detail::verifyFlexBuffer(unterminated));

  // A root key vector whose keys start at successive bytes of one run of
  // zeros, so the library would scan the rest of the run for each key.
  constexpr size_t run = 4096;
  constexpr size_t count = run / 4 + 1;
  ByteBuffer scan(run + 4 + 4 * count + 6, 0);
  putUint(scan, run, count, 4);
  for (size_t i = 0; i < count; ++i)
    putUint(scan, run + 4 + 4 * i, run + 4 + 4 * i - i, 4);
  putUint(scan, run + 4 + 4 * count, 4 * count, 4);
  scan[scan.size() - 2] = (flexbuffers::FBT_VECTOR_KEY << 2) | 2;
  scan[scan.size() - 1] = 4;
  EXPECT_FALSE(detail::FlexShape(scan).valid());
  // With few enough keys, the same layout fits the budget.
  ByteBuffer few(run + 4 + 4 + 6, 0);
  putUint(few, run, 1, 4);
  putUint(few, run + 4, run + 4 - run / 2, 4);
  putUint(few, run + 8, 4, 4);
  few[few.size() - 2] = (flexbuffers::FBT_VECTOR_KEY << 2) | 2;
  few[few.size() - 1] = 4;
  EXPECT_TRUE(detail::FlexShape(few).valid());

  // Many key vectors whose lengths and offsets overlap in one region of
  // equal words, each claiming about half of the region.
  constexpr size_t words = 4096;
  constexpr size_t length = (words / 2 & ~size_t{3}) | 1;
  constexpr size_t first = length / 4 + 1;
  constexpr size_t children = words - 1 - length - first;
  constexpr size_t start = 4 * words + 4;
  ByteBuffer overlap(start + 5 * children + 6, 0);
  for (size_t w = 0; w < words; ++w) putUint(overlap, 4 * w, length, 4);
  putUint(overlap, 4 * words, children, 4);
  for (size_t i = 0; i < children; ++i) {
    const auto slot = start + 4 * i;
    putUint(overlap, slot, slot - (4 * (first + i) + 4), 4);
    overlap[start + 4 * children + i] = (flexbuffers::FBT_VECTOR_KEY << 2) | 2;
  }
  putUint(overlap, start + 5 * children, 5 * children, 4);
  overlap[overlap.size() - 2] = (flexbuffers::FBT_VECTOR << 2) | 2;
  overlap[overlap.size() - 1] = 4;
  EXPECT_FALSE(detail::FlexShape(overlap).valid());

  // Keys stored as values get the same checks: a root key and a vector
  // element with no zero byte after them, and many keys starting inside
  // one run of zeros.
  const ByteBuffer rootKey{'a', 1, flexbuffers::FBT_KEY << 2, 1};
  const ByteBuffer keyElement{
      'a', 1, 2, flexbuffers::FBT_KEY << 2, 2, flexbuffers::FBT_VECTOR << 2, 1};
  EXPECT_FALSE(detail::verifyFlexBuffer(rootKey));
  EXPECT_FALSE(detail::verifyFlexBuffer(keyElement));
  ByteBuffer keyValues(run + 4 + 5 * count + 6, 0);
  putUint(keyValues, run, count, 4);
  for (size_t i = 0; i < count; ++i) {
    putUint(keyValues, run + 4 + 4 * i, run + 4 + 4 * i - i, 4);
    keyValues[run + 4 + 4 * count + i] = flexbuffers::FBT_KEY << 2;
  }
  putUint(keyValues, run + 4 + 5 * count, 5 * count, 4);
  keyValues[keyValues.size() - 2] = (flexbuffers::FBT_VECTOR << 2) | 2;
  keyValues[keyValues.size() - 1] = 4;
  EXPECT_FALSE(detail::FlexShape(keyValues).valid());

  // The library scans each key start once, so a shared empty key followed
  // by a long run of zero bytes costs its scan only once. Default builder
  // flags share keys, and each empty string adds two zero bytes.
  flexbuffers::Builder empty;
  auto maps = empty.StartVector();
  for (int m = 0; m < 8; ++m) {
    auto map = empty.StartMap();
    empty.Key("");
    auto strings = empty.StartVector();
    for (int i = 0; i < (m ? 1 : 1000); ++i) empty.String("");
    empty.EndVector(strings, false, false);
    empty.EndMap(map);
  }
  empty.EndVector(maps, false, false);
  empty.Finish();
  EXPECT_TRUE(flexbuffers::VerifyBuffer(empty.GetBuffer().data(),
                                        empty.GetBuffer().size()));
  EXPECT_TRUE(detail::verifyFlexBuffer(empty.GetBuffer()));

  // Unshared empty keys in a row start inside one run of zeros, which the
  // library scans from each start. The allowance accepts small cases.
  for (int keys : {100, 2000}) {
    flexbuffers::Builder unshared(512, flexbuffers::BUILDER_FLAG_NONE);
    auto list = unshared.StartVector();
    for (int i = 0; i < keys; ++i) unshared.Key("");
    unshared.EndVector(list, false, false);
    unshared.Finish();
    EXPECT_EQ(detail::verifyFlexBuffer(unshared.GetBuffer()), keys == 100);
  }

  // Builder output that shares keys and key vectors among many maps.
  flexbuffers::Builder shared(256, flexbuffers::BUILDER_FLAG_SHARE_ALL);
  auto list = shared.StartVector();
  for (int i = 0; i < 1000; ++i) {
    auto map = shared.StartMap();
    shared.Int("identifier", i);
    shared.Int("timestamp", i);
    shared.EndMap(map);
  }
  shared.EndVector(list, false, false);
  shared.Finish();
  EXPECT_TRUE(detail::verifyFlexBuffer(shared.GetBuffer()));
}

// FlatBuffers 25.12 leaves its nesting counter raised after each hit on a
// shared vector-like child, so a tracked verifier alone rejects payloads
// that share a string or vector more than 62 times.
TEST(RequestValidation, AcceptsManyReferencesToSharedChildren) {
  flexbuffers::Builder strings(256, flexbuffers::BUILDER_FLAG_SHARE_ALL);
  auto list = strings.StartVector();
  for (int i = 0; i < 500; ++i) {
    auto map = strings.StartMap();
    strings.String("name", "alice");
    strings.EndMap(map);
  }
  strings.EndVector(list, false, false);
  strings.Finish();
  EXPECT_TRUE(detail::verifyFlexBuffer(strings.GetBuffer()));

  // A map root sharing one vector among its values. The budget counts
  // each use, so the same sharing fails once the vector is wide.
  for (int width : {2, 64}) {
    flexbuffers::Builder builder;
    auto map = builder.StartMap();
    builder.Key("k0");
    builder.Vector(std::vector<int>(width, 7));
    const auto shared = builder.LastValue();
    // An untyped vector, which the walk descends into, unlike a typed one.
    builder.Key("k1");
    auto vector = builder.StartVector();
    for (int i = 0; i < width; ++i) builder.Int(i);
    builder.EndVector(vector, false, false);
    const auto untyped = builder.LastValue();
    for (int i = 2; i < 200; ++i) {
      builder.Key(("k" + std::to_string(i)).c_str());
      builder.ReuseValue(i % 2 ? untyped : shared);
    }
    builder.EndMap(map);
    builder.Finish();
    std::vector<uint8_t> seen;
    EXPECT_EQ(detail::verifyFlexBuffer(builder.GetBuffer(), seen), width == 2);
    // The tracked verifier marks each distinct value: the map, its keys
    // vector, 200 keys and the two shared vectors.
    if (width == 2)
      EXPECT_EQ(std::ranges::count_if(seen, [](auto mark) { return mark; }),
                204);
  }
}

TEST(NestedDocument, FlexFieldsRejectCyclesAndKeepSharedStrings) {
  flatbuffers::IDLOptions opts;
  opts.binary_schema_builtins = true;
  flatbuffers::Parser parser(opts);
  ASSERT_TRUE(
      parser.Parse("table Root { data:[ubyte] (flexbuffer); names:[string]; } "
                   "root_type Root;"));
  ASSERT_TRUE(parser.Parse("{}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto data = resolvePath(schema, "data");
  ASSERT_TRUE(data);
  const auto check = [&](const ByteBuffer& bytes, bool valid) {
    flatbuffers::FlatBufferBuilder b;
    auto payload = b.CreateVector(bytes);
    auto start = b.StartTable();
    b.AddOffset(4, payload);
    b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
    std::span<const uint8_t> document(b.GetBufferPointer(), b.GetSize());
    EXPECT_EQ(verifyBuffer(schema, document), valid);
    EXPECT_EQ(DocumentView::fromBytes(schema, document).has_value(), valid);
    auto write = put(*data, Value(std::span{bytes}));
    ASSERT_TRUE(write);
    EXPECT_EQ(edit(schema, input, write->view()).has_value(), valid);
  };
  const ByteBuffer cycle{1, 0, 40, 2, 40, 1};
  const auto expanded = nestedFlex(64, true);
  for (const auto* invalid : {&cycle, &expanded}) {
    check(*invalid, false);
    flatbuffers::FlatBufferBuilder b;
    const auto offsets = data->offsets();
    auto write =
        wire::CreatePut(b, b.CreateVector(offsets.data(), offsets.size()),
                        b.CreateVector(*invalid));
    wire::FinishRequestBuffer(
        b, wire::CreateRequest(b, Operation::Put, write.Union()));
    auto request = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
    ASSERT_TRUE(request);
    auto result = validate(schema, *request);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::InvalidValue);
  }
  flexbuffers::Builder shared(256, flexbuffers::BUILDER_FLAG_SHARE_STRINGS);
  auto map = shared.StartMap();
  for (int i = 0; i < 100; ++i)
    shared.String(std::to_string(i).c_str(), "alice");
  shared.EndMap(map);
  shared.Finish();
  check(shared.GetBuffer(), true);

  flexbuffers::Builder strings(256, flexbuffers::BUILDER_FLAG_SHARE_STRINGS);
  auto list = strings.StartVector();
  for (int i = 0; i < 100; ++i) strings.String("alice");
  strings.EndVector(list, false, false);
  strings.Finish();
  flatbuffers::FlatBufferBuilder b;
  auto names = resolvePath(schema, "names");
  ASSERT_TRUE(names);
  const auto offsets = names->offsets();
  auto write =
      wire::CreatePut(b, b.CreateVector(offsets.data(), offsets.size()),
                      b.CreateVector(strings.GetBuffer()));
  wire::FinishRequestBuffer(
      b, wire::CreateRequest(b, Operation::Put, write.Union()));
  auto request = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  ASSERT_TRUE(request);
  EXPECT_TRUE(validate(schema, *request));
  EXPECT_TRUE(edit(schema, input, *request));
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
      ASSERT_FALSE(bytes);
      EXPECT_EQ(bytes.error().code, ErrorCode::Refused);
      auto view = DocumentView::fromBytes(schema, input);
      ASSERT_TRUE(view);
      EXPECT_EQ(copyBuffer(*view).error().code, ErrorCode::Refused);
      EXPECT_EQ(target.GetSize(), 0U);
    } else {
      ASSERT_FALSE(root.IsNull());
      finishBuffer(target, schema, root);
      ASSERT_TRUE(bytes);
      EXPECT_TRUE(verifyBuffer(schema, *bytes));
      EXPECT_EQ(flatbuffers::GetAnyRoot(bytes->data())->GetField<int32_t>(4, 0),
                3);
    }
  }
  EXPECT_EQ(copyBuffer(schema, {}).error().code, ErrorCode::InvalidSource);
}

TEST(EditLimits, ExternalPresetBoundaries) {
  static_assert(std::is_aggregate_v<Limits>);
  constexpr auto limits = Limits::external();
  static_assert(
      limits.maxRequestBytes == 65536 && limits.maxOutputBytes == 4194304
      && limits.maxVectorBytes == 1048576 && limits.maxOperations == 64
      && limits.maxPatchDepth == 8 && limits.maxPathDepth == 32);
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "table Root { x:int; v:[ubyte]; child:Root; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto limited = [](const auto& result) {
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
  };
  std::string text = "put x 1";
  text.resize(limits.maxRequestBytes, ' ');
  EXPECT_TRUE(parse(schema, text, limits));
  limited(parse(schema, text + " ", limits));

  std::string patch = "patch {put x 1";
  for (size_t i = 2; i < limits.maxOperations; ++i) patch += ";put x 1";
  EXPECT_TRUE(parse(schema, patch + "}", limits));
  limited(parse(schema, patch + ";put x 1}", limits));
  text = "put x 1";
  for (size_t i = 0; i < limits.maxPatchDepth; ++i)
    text = "patch {" + text + "}";
  EXPECT_TRUE(parse(schema, text, limits));
  limited(parse(schema, "patch {" + text + "}", limits));
  std::string path = "x";
  for (size_t i = 1; i < limits.maxPathDepth; ++i) path = "child." + path;
  EXPECT_TRUE(parse(schema, "put " + path + " 1", limits));
  limited(parse(schema, "put child." + path + " 1", limits));

  const auto source = [](size_t size) {
    flatbuffers::FlatBufferBuilder b;
    const auto bytes = b.CreateVector(std::vector<uint8_t>(size));
    auto start = b.StartTable();
    b.AddOffset(6, bytes);
    b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
    return ByteBuffer(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
  };
  EditOptions options{.limits = limits};
  auto small = source(4);
  ASSERT_TRUE(edit(schema, small, "put v[1048575] 1", options));
  limited(edit(schema, small, "put v[1048576] 1", options));
  // A copied vector consumes only the finished output allowance. Calibrate
  // the table overhead at the same alignment as the full-size output.
  auto sample = edit(schema, small, "put x 1", options);
  ASSERT_TRUE(sample);
  auto large = source(limits.maxOutputBytes - (sample->size() - 4));
  auto exact = edit(schema, large, "put x 1", options);
  ASSERT_TRUE(exact);
  ASSERT_EQ(exact->size(), limits.maxOutputBytes);
  --options.limits.maxOutputBytes;
  limited(edit(schema, large, "put x 1", options));

  auto wire = parse(schema, "put x 1");
  ASSERT_TRUE(wire);
  options.limits.maxRequestBytes = wire->bytes().size();
  EXPECT_TRUE(edit(schema, small, wire->view(), options));
  --options.limits.maxRequestBytes;
  limited(edit(schema, small, wire->view(), options));
  limited(parse(schema, "put x 1", options.limits));
}

TEST(EditLimits, CountsRepeatedOffsetsAndPublishesOnlySuccessfulBuilds) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Root { x:int; names:[string]; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder source;
  const auto str = source.CreateString(std::string(300, 's'));
  const auto names = source.CreateVector(std::vector(64, str));
  const auto start = source.StartTable();
  source.AddOffset(6, names);
  source.Finish(
      flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
  const std::span<const uint8_t> bytes(source.GetBufferPointer(),
                                       source.GetSize());
  const auto doc = DocumentView::fromBytes(schema, bytes);
  ASSERT_TRUE(doc);
  const auto request = parse(schema, "put x 2");
  ASSERT_TRUE(request);
  const auto limited = [](const auto& result) {
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
  };

  // Each occurrence gets an offset. Pooling reuses the single string body.
  Limits limits;
  limits.maxBuilderBytes = 1536;
  limits.maxVectorBytes = 0;
  const auto unpooled = copyBuffer(schema, bytes);
  ASSERT_TRUE(unpooled);
  EXPECT_EQ(copyBuffer(*doc, {}).value(), *unpooled);
  limited(copyBuffer(schema, bytes, {.limits = limits}));
  limited(copyBuffer(*doc, {.limits = limits}));

  CopyOptions pooled{.useStringPooling = true, .limits = limits};
  const auto copy = copyBuffer(*doc, pooled);
  ASSERT_TRUE(copy);
  EXPECT_LT(copy->size(), unpooled->size());
  EXPECT_EQ(copyBuffer(schema, bytes, pooled).value(), *copy);
  pooled.limits.maxOutputBytes = copy->size();
  EXPECT_EQ(copyBuffer(*doc, pooled).value(), *copy);
  EXPECT_EQ(copyBuffer(schema, bytes, pooled).value(), *copy);
  --pooled.limits.maxOutputBytes;
  limited(copyBuffer(*doc, pooled));
  limited(copyBuffer(schema, bytes, pooled));

  struct CountingAllocator final : flatbuffers::Allocator {
    size_t allocations = 0;
    uint8_t* allocate(size_t size) override {
      ++allocations;
      return new uint8_t[size];
    }
    void deallocate(uint8_t* p, size_t) override { delete[] p; }
  } allocator;
  flatbuffers::FlatBufferBuilder output(1024, &allocator);
  EditOptions options;
  options.limits.maxVectorBytes = 0;
  options.limits.maxBuilderBytes = 1536;
  const auto apply = [&] {
    return editInto(output, *doc, request->view(), options);
  };
  limited(apply());
  EXPECT_EQ(allocator.allocations, 0U);
  options.useStringPooling = true;
  auto ok = apply();
  ASSERT_TRUE(ok);
  EXPECT_EQ(allocator.allocations, 1U);
  const ByteBuffer published(ok->bytes().begin(), ok->bytes().end());
  // The builder and the entire offset array are live simultaneously.
  constexpr size_t peak = 1024 + 64 * sizeof(flatbuffers::uoffset_t);
  options.limits.maxBuilderBytes = peak;
  options.limits.maxOutputBytes = published.size();
  ASSERT_TRUE(apply());
  options.limits.maxBuilderBytes = peak - 1;
  limited(apply());
  options.limits.maxBuilderBytes = peak;
  --options.limits.maxOutputBytes;
  limited(apply());
  EXPECT_EQ(allocator.allocations, 1U);
  ASSERT_EQ(output.GetSize(), published.size());
  EXPECT_TRUE(std::ranges::equal(
      published, std::span(output.GetBufferPointer(), output.GetSize())));
}

TEST(EditLimits, SharesCapacityAcrossPatchBuildersAndAllowsShrinkingDeletes) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; s:string; } root_type Root;"));
  ASSERT_TRUE(parser.Parse(R"({s:"hello"})"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  EditOptions options;
  options.limits.maxBuilderBytes = 1536;
  EXPECT_TRUE(edit(schema, input, "put x 2", options));
  auto patch = R"(patch {put s "1";patch {put s "2"};put x 3})";
  auto result = edit(schema, input, patch, options);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(result.error().operations, (std::vector<size_t>{1, 0}));
  EXPECT_EQ(result.error().path, "s");
  options.limits.maxBuilderBytes = 4096;
  EXPECT_TRUE(edit(schema, input, patch, options));
  auto large = edit(schema, input, "put s \"" + std::string(16384, 'x') + "\"");
  ASSERT_TRUE(large);
  options.limits.maxBuilderBytes.reset();
  options.limits.maxOutputBytes = 64;
  auto refused = edit(schema, *large, "put x 2", options);
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().code, ErrorCode::ResourceLimit);
  EXPECT_NE(refused.error().message.find("builder"), std::string::npos);
  EXPECT_TRUE(edit(schema, *large, "delete s", options));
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
TEST(EditLimits, CapsIndividualVectorsAcrossPatchesAndTablePayloads) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Item { nums:[int]; }
    table Root { x:int; v:[int]; items:[Item]; item:Item; }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse("{}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto check = [&](std::string_view text, uint64_t bytes) {
    SCOPED_TRACE(text);
    auto request = parse(schema, text);
    ASSERT_TRUE(request);
    EditOptions options;
    options.limits.maxVectorBytes = bytes;
    auto direct = edit(schema, input, text, options);
    ASSERT_TRUE(direct);
    options.limits.maxOutputBytes = direct->size();
    auto replay = edit(schema, input, request->view(), options);
    ASSERT_TRUE(replay);
    EXPECT_EQ(*direct, *replay);
    options.limits.maxVectorBytes = bytes - 1;
    flatbuffers::FlatBufferBuilder scratch;
    auto refused = editInto(scratch, schema, input, request->view(), options);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(scratch.GetSize(), 0U);
    EXPECT_FALSE(edit(schema, input, text, options));
  };
  for (auto text :
       {"put v[1] 7", "put v [1,2]", "patch {put x 1;put v[1] 7}",
        "patch {put v[1] 7;put x 1}", "patch {put x 1; patch {put v [1,2]}}",
        "patch {put v [1,2]; put items[1].nums [3,4]}", "put items [{},{}]"})
    check(text, 8);
  for (auto text :
       {"put items[0].nums [1,2,3,4,5,6]", "put items[0] {nums:[1,2,3,4,5,6]}",
        "put item {nums:[1,2,3,4,5,6]}", "put items [{nums:[1,2,3,4,5,6]}]",
        "patch {put x 1;patch items[0] {put nums [1,2,3,4,5,6]}}"})
    check(text, 24);

  auto existing = edit(schema, input, "put v [1,2]");
  ASSERT_TRUE(existing);
  EditOptions zero;
  zero.limits.maxVectorBytes = 0;
  EXPECT_TRUE(edit(schema, *existing, "put v[1] 7", zero));
  EXPECT_TRUE(edit(schema, *existing, "put v []", zero));
  EXPECT_FALSE(edit(schema, *existing, "put v[2] 7", zero));
}

TEST(EditLimits, StopsAggregateVectorGrowthBeforeFinishingThePatch) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "table Item { nums:[int]; } table Root { items:[Item]; names:[string]; } "
      "root_type Root;"));
  ASSERT_TRUE(parser.Parse("{}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  EditOptions options;
  options.limits.maxOutputBytes = 4096;
  for (auto text :
       {"patch {put items[0].nums[599] 1; patch items[1] {put nums[599] 1}}",
        "patch {put items[0].nums[599] 1; put items[1].nums[599] 1}"}) {
    auto request = parse(schema, text);
    ASSERT_TRUE(request);
    flatbuffers::FlatBufferBuilder scratch;
    auto result = editInto(scratch, schema, input, request->view(), options);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(scratch.GetSize(), 0U);
  }
  // Offsets alone would fit. Refuse before creating the padding targets.
  options.limits.maxOutputBytes = 4000;
  for (auto text : {R"(put names[999] "x")", "put items[999] {}"}) {
    SCOPED_TRACE(text);
    auto request = parse(schema, text);
    ASSERT_TRUE(request);
    flatbuffers::FlatBufferBuilder scratch;
    auto result = editInto(scratch, schema, input, request->view(), options);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(scratch.GetSize(), 0U);
  }
  // Growing the same vector twice charges the first 400 elements only once.
  EXPECT_TRUE(edit(schema, input,
                   "patch {put items[0].nums[399] 1; put items[0].nums[799] 2}",
                   options));
}

TEST(RequestValidation, ChecksRequestLimitsWithoutRequiringAStoredSource) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table R { child:R; xs:[int]; } root_type R;"));
  ASSERT_TRUE(parser.Parse("{}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto request = parse(schema, "patch {patch child {insert xs[5] 3}}");
  ASSERT_TRUE(request);
  auto saved = bindSchema(request->view(), "r");
  ASSERT_TRUE(saved);
  auto bound = readBound(*saved, "r");
  ASSERT_TRUE(bound);
  Limits limits;
  limits.maxRequestBytes = bound->bytes().size();
  limits.maxOperations = 3;
  limits.maxPatchDepth = 2;
  limits.maxPathDepth = 3;
  limits.maxOutputBytes = limits.maxVectorBytes = limits.maxDescriptionBytes =
      0;
  limits.maxBuilderBytes = 0;
  EXPECT_TRUE(validate(schema, *bound, limits));
  auto missing = edit(schema, input, *bound);
  ASSERT_FALSE(missing);
  EXPECT_EQ(missing.error().code, ErrorCode::NotStored);
  for (auto* cap : {&limits.maxOperations, &limits.maxPatchDepth,
                    &limits.maxPathDepth, &limits.maxRequestBytes}) {
    --*cap;
    auto validation = validate(schema, *bound, limits);
    ASSERT_FALSE(validation);
    EXPECT_EQ(validation.error().code, ErrorCode::ResourceLimit);
    ++*cap;
  }
  flatbuffers::Parser noRoot;
  ASSERT_TRUE(noRoot.Parse("table R { child:R; }"));
  noRoot.Serialize();
  EXPECT_EQ(validate(*reflection::GetSchema(noRoot.builder_.GetBufferPointer()),
                     *bound)
                .error()
                .code,
            ErrorCode::InvalidSchema);
}

TEST(RequestValidation,
     ReportsRelativePathAndIndicesForIncompatibleWirePayloads) {
  flatbuffers::Parser source;
  ASSERT_TRUE(
      source.Parse("table R { child:R; a:int; rows:[R]; } root_type R;"));
  source.Serialize();
  const auto& schema =
      *reflection::GetSchema(source.builder_.GetBufferPointer());
  flatbuffers::Parser dest;
  ASSERT_TRUE(
      dest.Parse("table R { child:R; a:byte; rows:[R]; } root_type R;"));
  dest.Serialize();
  const auto& other = *reflection::GetSchema(dest.builder_.GetBufferPointer());
  for (auto path : {"a", "rows", "child"}) {
    auto request =
        parse(schema, std::string("patch {delete a; patch child {put ") + path
                          + (std::string_view(path) == "a"      ? " 300}}"
                             : std::string_view(path) == "rows" ? " [{a:1}]}}"
                                                                : " {a:1}}}"));
    ASSERT_TRUE(request);
    EXPECT_TRUE(validate(schema, request->view()));
    ByteBuffer bytes(request->bytes().begin(), request->bytes().end());
    if (std::string_view(path) != "a") {
      const auto* outer = wire::GetRequest(bytes.data())->operation_as_Patch();
      const auto* nested =
          static_cast<const wire::Patch*>(outer->updates()->Get(1));
      const auto* payload =
          static_cast<const wire::Put*>(nested->updates()->Get(0))->payload();
      std::fill_n(bytes.data() + (payload->data() - bytes.data()),
                  payload->size(), uint8_t{0});
    }
    auto view = RequestView::fromBytes(bytes);
    ASSERT_TRUE(view);
    auto failed = validate(other, *view);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().code, std::string_view(path) == "rows"
                                       ? ErrorCode::InvalidValue
                                       : ErrorCode::Refused);
    EXPECT_EQ(failed.error().path, path);
    EXPECT_EQ(failed.error().operations, (std::vector<size_t>{1, 0}));
  }
  flatbuffers::Parser smaller;
  ASSERT_TRUE(smaller.Parse("table R { child:R; } root_type R;"));
  smaller.Serialize();
  auto badPath = parse(schema, "patch child {put a 1}");
  ASSERT_TRUE(badPath);
  auto result =
      validate(*reflection::GetSchema(smaller.builder_.GetBufferPointer()),
               badPath->view());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, ErrorCode::InvalidPath);
  EXPECT_EQ(result.error().operations, std::vector<size_t>{0});
}

TEST(RequestValidation, BoundsRepeatedVisitsToSharedStructMaps) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "struct S { a:[int:32]; } table R { items:[S]; } root_type R;"));
  ASSERT_TRUE(parser.Parse("{}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto path = resolvePath(schema, "items");
  ASSERT_TRUE(path);
  for (int copies : {2, 16}) {
    flexbuffers::Builder flex;
    auto items = flex.StartVector();
    auto item = flex.StartMap();
    flex.Key("a");
    auto list = flex.StartVector();
    for (int i = 0; i < 32; ++i) flex.Int(i);
    flex.EndVector(list, false, false);
    flex.EndMap(item);
    auto first = flex.LastValue();
    for (int i = 1; i < copies; ++i) flex.ReuseValue(first);
    flex.EndVector(items, false, false);
    flex.Finish();
    flatbuffers::FlatBufferBuilder b;
    const auto offsets = path->offsets();
    auto write =
        wire::CreatePut(b, b.CreateVector(offsets.data(), offsets.size()),
                        b.CreateVector(flex.GetBuffer()));
    wire::FinishRequestBuffer(
        b, wire::CreateRequest(b, Operation::Put, write.Union()));
    auto request = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
    ASSERT_TRUE(request);
    auto valid = validate(schema, *request);
    auto desc = describe(schema, *request);
    auto result = edit(schema, input, *request);
    if (copies == 2) {
      EXPECT_TRUE(valid);
      EXPECT_TRUE(desc);
      EXPECT_TRUE(result);
    } else {
      ASSERT_FALSE(valid);
      ASSERT_FALSE(desc);
      ASSERT_FALSE(result);
      EXPECT_EQ(valid.error().code, ErrorCode::InvalidValue);
      EXPECT_EQ(desc.error().code, ErrorCode::InvalidValue);
      EXPECT_EQ(result.error().code, ErrorCode::InvalidValue);
    }
  }
  // FlatBuffers 25.12 alone rejects a tracked payload after 62 hits on
  // shared vectors. Each use of this small vector also stays within the
  // entry budget.
  flatbuffers::Parser second;
  ASSERT_TRUE(
      second.Parse("struct T { a:[short:2]; } table U { items:[T]; } "
                   "root_type U;"));
  ASSERT_TRUE(second.Parse("{}"));
  input.assign(second.builder_.GetBufferPointer(),
               second.builder_.GetBufferPointer() + second.builder_.GetSize());
  second.Serialize();
  const auto& small =
      *reflection::GetSchema(second.builder_.GetBufferPointer());
  path = resolvePath(small, "items");
  ASSERT_TRUE(path);
  flexbuffers::Builder flex;
  auto items = flex.StartVector();
  std::optional<flexbuffers::Builder::Value> shared;
  for (int i = 0; i < 200; ++i) {
    auto item = flex.StartMap();
    flex.Key("a");
    if (shared) {
      flex.ReuseValue(*shared);
    } else {
      auto pair = flex.StartVector();
      flex.Int(1);
      flex.Int(2);
      flex.EndVector(pair, false, false);
      shared = flex.LastValue();
    }
    flex.EndMap(item);
  }
  flex.EndVector(items, false, false);
  flex.Finish();
  flatbuffers::FlatBufferBuilder b;
  const auto offsets = path->offsets();
  auto write =
      wire::CreatePut(b, b.CreateVector(offsets.data(), offsets.size()),
                      b.CreateVector(flex.GetBuffer()));
  wire::FinishRequestBuffer(
      b, wire::CreateRequest(b, Operation::Put, write.Union()));
  auto request = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  ASSERT_TRUE(request);
  EXPECT_TRUE(validate(small, *request));
  auto described = describe(small, *request);
  EXPECT_TRUE(described) << toString(described.error());
  auto result = edit(small, input, *request);
  ASSERT_TRUE(result) << toString(result.error());
  auto items200 = get(small, *result, "items");
  ASSERT_TRUE(items200);
  EXPECT_EQ(std::get<Sequence>(items200->value).size, 200u);
}

TEST(RequestValidation, RejectsMismatchedNestedMapCountsBeforeWriting) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("struct Pair { x:int; y:int; } struct S { p:Pair; } table R "
                   "{ n:int; s:S; } root_type R;"));
  ASSERT_TRUE(parser.Parse("{n:1,s:{p:{x:1,y:2}}}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto valid = parse(schema, "patch {put n 5; patch {put s {p:{x:7,y:8}}}}");
  ASSERT_TRUE(valid);
  auto bytes = std::move(*valid).release();
  const auto* outer = wire::GetRequest(bytes.data())->operation_as_Patch();
  const auto* inner = static_cast<const wire::Patch*>(outer->updates()->Get(1));
  const auto* payload =
      static_cast<const wire::Put*>(inner->updates()->Get(0))->payload();
  // In this small map the one-byte key count follows the two C strings.
  // Keep both values, but make the key vector expose just the first key.
  const ByteBuffer marker{'x', 0, 'y', 0, 2};
  auto data =
      std::span{bytes}.subspan(payload->data() - bytes.data(), payload->size());
  auto keys = std::ranges::search(data, marker);
  ASSERT_FALSE(keys.empty());
  keys.back() = 1;
  auto request = RequestView::fromBytes(bytes);
  ASSERT_TRUE(request);
  auto document = input;
  const auto check = [](const auto& result) {
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::InvalidValue);
    EXPECT_EQ(result.error().path, "s");
    EXPECT_EQ(result.error().operations, (std::vector<size_t>{1, 0}));
  };
  check(describe(schema, *request));
  check(validate(schema, *request));
  check(edit(schema, input, *request));
  check(editInPlace(schema, document, *request));
  EXPECT_EQ(document, input);
  flatbuffers::FlatBufferBuilder builder;
  EXPECT_EQ(tryApplyRequest(builder, schema,
                            *flatbuffers::GetAnyRoot(input.data()), *request)
                .outcome,
            ApplyOutcome::Refused);
  EXPECT_EQ(builder.GetSize(), 0u);
}

TEST(RequestValidation, MatchesEditForWireWritesAndFailureOrder) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
 struct S { a:int; b:int; }
 table R { child:R; ss:[S]; x:int; }
 root_type R;
 )"));
  ASSERT_TRUE(parser.Parse(R"({ss:[{a:1,b:2}],x:3})"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto check = [&](RequestView request, ErrorCode code) {
    auto actual = validate(schema, request);
    auto applied = edit(schema, input, request);
    ASSERT_FALSE(actual);
    ASSERT_FALSE(applied);
    EXPECT_EQ(actual.error().code, code);
    EXPECT_EQ(actual.error().code, applied.error().code);
    EXPECT_EQ(actual.error().message, applied.error().message);
    EXPECT_EQ(actual.error().path, applied.error().path);
    EXPECT_EQ(actual.error().operations, applied.error().operations);
  };
  auto partial = parse(schema, "put ss[0] {a:1}");
  ASSERT_TRUE(partial);
  EXPECT_TRUE(validate(schema, partial->view()));
  wire::RequestT native;
  partial->view().serialized().UnPackTo(&native);
  auto* put = native.operation.AsPut();
  for (bool malformed : {false, true}) {
    flatbuffers::FlatBufferBuilder b;
    if (malformed) put->payload = {0};
    auto insert = wire::CreateInsertDirect(b, &put->offsets, &put->payload);
    wire::FinishRequestBuffer(
        b, wire::CreateRequest(b, Operation::Insert, insert.Union()));
    auto view = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
    ASSERT_TRUE(view);
    check(*view, malformed ? ErrorCode::InvalidValue : ErrorCode::Refused);
  }
  flatbuffers::FlatBufferBuilder b;
  const std::vector<uint32_t> empty, invalid{999};
  const std::vector<Operation> types{Operation::Put, Operation::Delete};
  const std::vector<flatbuffers::Offset<void>> ops{
      wire::CreatePutDirect(b, &put->offsets, &put->payload).Union(),
      wire::CreateDeleteDirect(b, &invalid).Union()};
  auto patch = wire::CreatePatchDirect(b, &empty, &types, &ops);
  wire::FinishRequestBuffer(
      b, wire::CreateRequest(b, Operation::Patch, patch.Union()));
  auto mixed = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  ASSERT_TRUE(mixed);
  check(*mixed, ErrorCode::InvalidPath);

  auto noop = parse(schema, "put ss[0] {}");
  ASSERT_TRUE(noop);
  wire::RequestT old;
  noop->view().serialized().UnPackTo(&old);
  auto* element = old.operation.AsPut();
  b.Clear();
  const std::vector<Operation> one{Operation::Put};
  const std::vector<flatbuffers::Offset<void>> updates{
      wire::CreatePutDirect(b, &empty, &element->payload).Union()};
  auto scoped = wire::CreatePatchDirect(b, &element->offsets, &one, &updates);
  wire::FinishRequestBuffer(
      b, wire::CreateRequest(b, Operation::Patch, scoped.Union()));
  auto replay = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  ASSERT_TRUE(replay);
  EXPECT_TRUE(validate(schema, *replay));
  EXPECT_TRUE(edit(schema, input, *replay));

  std::string deep = "put ";
  for (size_t i = 0; i < flatbuffers::Verifier::Options{}.max_depth; ++i)
    deep += "child.";
  auto request = parse(schema, deep + "x 1");
  ASSERT_TRUE(request);
  check(request->view(), ErrorCode::ResourceLimit);
}

TEST(CheckedEdit, DistinguishesMissingWireFieldsFromBudgetExhaustion) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  constexpr auto unknown = static_cast<Operation>(255);
  for (size_t depth : {0u, 1u, 2u}) {
    for (auto type :
         {Operation::Delete, Operation::Put, Operation::Patch, unknown}) {
      if (!depth && type == unknown) continue;
      SCOPED_TRACE(depth);
      SCOPED_TRACE(static_cast<int>(type));
      flatbuffers::FlatBufferBuilder b;
      const auto path = b.CreateVector(std::vector<uint32_t>{});
      auto data = type == Operation::Delete ? wire::CreateDelete(b).Union()
                  : type == Operation::Put  ? wire::CreatePut(b, path).Union()
                                           : wire::CreatePatch(b, path).Union();
      auto outer = type;
      for (size_t i = 0; i < depth; ++i) {
        data = wire::CreatePatch(b, path, b.CreateVector(std::vector{outer}),
                                 b.CreateVector(std::vector{data}))
                   .Union();
        outer = Operation::Patch;
      }
      b.Finish(wire::CreateRequest(b, outer, data));
      auto request =
          RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
      ASSERT_TRUE(request);
      flatbuffers::FlatBufferBuilder scratch;
      auto result = editInto(scratch, schema, input, *request);
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error().code, ErrorCode::InvalidRequest);
      EXPECT_EQ(scratch.GetSize(), 0U);
      std::vector<size_t> indices(depth, 0);
      EXPECT_EQ(result.error().operations, indices);
      auto description = describe(schema, *request);
      ASSERT_FALSE(description);
      EXPECT_EQ(description.error().code, ErrorCode::InvalidRequest);
      EXPECT_EQ(description.error().operations, indices);
      auto validation = validate(schema, *request);
      ASSERT_FALSE(validation);
      EXPECT_EQ(validation.error().code, ErrorCode::InvalidRequest);
      EXPECT_EQ(validation.error().operations, indices);
      auto appended = PatchBuilder(schema)
                          .remove("x")
                          .append(*request)
                          .remove("bad")
                          .finish();
      ASSERT_FALSE(appended);
      indices.insert(indices.begin(), 1);
      EXPECT_EQ(appended.error().code, ErrorCode::InvalidRequest);
      EXPECT_EQ(appended.error().operations, indices);
      EXPECT_EQ(appended.error().path, result.error().path);
    }
  }
}

TEST(CheckedEdit, BoundsTableDepthIndependentlyOfOffsetCount) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Node { next:Node; x:int; } root_type Node;"));
  ASSERT_TRUE(parser.Parse("{}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  std::string prefix;
  for (int i = 1; i < 64; ++i) prefix += "next.";
  auto valid = edit(schema, input, "put " + prefix + "x 1");
  ASSERT_TRUE(valid);
  EXPECT_TRUE(verifyBuffer(schema, *valid));
  EditOptions options;
  options.limits.maxPathDepth = 63;
  EXPECT_EQ(edit(schema, input, "put " + prefix + "x 1", options).error().code,
            ErrorCode::ResourceLimit);
  for (auto text :
       {"put " + prefix + "next.x 1", "patch next {put " + prefix + "x 1}"}) {
    auto request = parse(schema, text);
    ASSERT_TRUE(request);
    flatbuffers::FlatBufferBuilder scratch;
    auto result = editInto(scratch, schema, input, request->view());
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(scratch.GetSize(), 0U);
  }
  for (bool tooDeep : {false, true}) {
    const auto path = prefix + (tooDeep ? "next.x" : "x");
    auto direct = put(schema, path, 1);
    auto typed = PatchBuilder(schema).put(path, 1).finish();
    ASSERT_TRUE(direct && typed);
    auto scoped = PatchBuilder(schema, "next").append(direct->view()).finish();
    ASSERT_TRUE(scoped);
    for (auto request : {direct->view(), typed->view(), scoped->view()}) {
      auto text = describe(schema, request);
      ASSERT_TRUE(text);
      EXPECT_TRUE(parse(schema, text->format()));
      auto checked = edit(schema, input, request);
      flatbuffers::FlatBufferBuilder builder;
      auto raw = tryApplyRequest(builder, &schema,
                                 flatbuffers::GetAnyRoot(input.data()),
                                 &request.serialized(), false);
      EXPECT_EQ(checked.has_value(), !tooDeep);
      EXPECT_EQ(raw.outcome,
                tooDeep ? ApplyOutcome::Refused : ApplyOutcome::Applied);
      if (tooDeep) {
        ASSERT_FALSE(checked);
        EXPECT_EQ(checked.error().code, ErrorCode::ResourceLimit);
        EXPECT_EQ(builder.GetSize(), 0u);
      }
    }
  }
  // The payload adds another table beyond the limits of the path alone.
  auto result =
      edit(schema, input,
           "put " + prefix.substr(0, prefix.size() - 1) + " {next:{x:1}}");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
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
  auto output = editInto(dest, schema, *edited, request->view());
  ASSERT_TRUE(output);
  EXPECT_EQ(&output->schema(), &schema);
  EXPECT_EQ(output->bytes().data(), dest.GetBufferPointer());
  EXPECT_EQ(output->bytes().size(), dest.GetSize());
  EXPECT_FALSE(output->exists("x").value());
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
  auto root = tryCopyTable(copy, schema, builder.GetBufferSpan());
  ASSERT_FALSE(root.IsNull());
  finishBuffer(copy, schema, root);
  EXPECT_TRUE(
      flatbuffers::BufferHasIdentifier(copy.GetBufferPointer(), "DEMO"));
}

TEST(DiagnosticFormat, OmitsMissingContextAndKeepsByteZero) {
  Error error{ErrorCode::InvalidSource, "invalid source"};
  EXPECT_EQ(toString(error), "InvalidSource: invalid source");
  error.position = 0;
  EXPECT_EQ(toString(error), "InvalidSource: invalid source at byte 0");
  EXPECT_EQ(toString(Error{ErrorCode::InvalidArgument, ""}), "InvalidArgument");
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
  EXPECT_EQ(
      toString(result.error()),
      "InvalidValue: value does not match the field type or range at byte "
          + std::to_string(text.find("false"))
          + " (x) in operation[1] in operation[0]");
  EXPECT_EQ(fbrequest::parse(schema, "put y 1").error().code,
            ErrorCode::InvalidPath);
  EXPECT_EQ(fbrequest::parse(schema, "move x").error().code,
            ErrorCode::UnknownOperation);
  EXPECT_TRUE(fbrequest::parse(schema, "put x 1"));
}

TEST(RequestTokensTest, KeepsExactSuffixAndPartialInput) {
  constexpr auto text = std::string_view("  put   items[2].name  \"a b\"  ");
  constexpr auto tokens = fbrequest::tokenize(text);
  static_assert(tokens.path == "items[2].name");
  static_assert(tokens.value == text.substr(tokens.valueOffset));
  EXPECT_EQ(tokens.value, "\"a b\"  ");
  constexpr auto tab = fbrequest::tokenize("put\tx\r\n3 \t");
  static_assert(tab.operation == "put" && tab.path == "x");
  static_assert(tab.valueOffset == 7 && tab.value == "3 \t");
  for (std::string_view input :
       {"patch{}", "patch \t{\r\nput x 1}  ",
        "patch child{patch grandchild {}}", "patch\tchild\r\n{put x 1"}) {
    const auto result = fbrequest::tokenize(input);
    EXPECT_EQ(result.operation, "patch");
    EXPECT_EQ(result.path, input.contains("child") ? "child" : "");
    EXPECT_EQ(result.valueOffset, input.find('{'));
    EXPECT_EQ(result.value.data(), input.data() + result.valueOffset);
    EXPECT_EQ(result.value, input.substr(result.valueOffset));
    if (input.ends_with("1")) {
      EXPECT_FALSE(fbrequest::split(input));
    } else {
      auto parts = fbrequest::split(input);
      ASSERT_TRUE(parts);
      EXPECT_EQ(result.path, parts->path);
    }
  }
  EXPECT_EQ(fbrequest::tokenize("put\titems[").path, "items[");
  EXPECT_EQ(fbrequest::tokenize("put\tx\r\n").valueOffset, 7U);
  EXPECT_TRUE(fbrequest::tokenize("put x").value.empty());
  EXPECT_EQ(fbrequest::tokenize("delete x ").valueOffset, 9U);
  EXPECT_FALSE(fbrequest::split("put x"));
}

TEST(OperationPaths, ResolvedWritesMatchTextAndKeepValidation) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    struct Point { coords:[int:2]; }
    table Child { n:int; }
    union Choice { Child }
    table Root { n:int; point:Point; item:Choice; xs:[int] (required); }
    root_type Root;
  )"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto compare = [](const auto& text, const auto& resolved) {
    ASSERT_EQ(text.has_value(), resolved.has_value());
    if (text) {
      EXPECT_TRUE(std::ranges::equal(text->bytes(), resolved->bytes()));
    } else {
      EXPECT_EQ(text.error().code, resolved.error().code);
      EXPECT_EQ(text.error().path, resolved.error().path);
    }
  };
  for (auto name : {"n", "point.coords[1]", "item.Child.n", "xs[01]",
                    "xs[4294967295]", "xs"}) {
    SCOPED_TRACE(name);
    const auto path = resolvePath(schema, name);
    ASSERT_TRUE(path);
    for (int value : {3, 4})
      compare(put(schema, name, value), put(*path, value));
    compare(fbrequest::remove(schema, name), fbrequest::remove(*path));
  }
  const auto required = resolvePath(schema, "xs");
  ASSERT_TRUE(required);
  EXPECT_EQ(fbrequest::remove(*required).error().code,
            ErrorCode::RequiredField);
  const auto far = required->append("[4294967295]");
  ASSERT_TRUE(far);
  EXPECT_EQ(put(*far, 1).error().code, ErrorCode::InvalidPath);
}

TEST(OperationPaths, ChecksWriteReachabilityWithoutRestrictingReads) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    struct Element { n:int; }
    struct Container { items:[Element:2]; }
    table Child { n:int; nums:[int]; }
    table Root { xs:[int]; children:[Child]; data:Container; }
    root_type Root;
  )"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (auto name :
       {"xs[4294967295]", "data.items[0].n", "children[4294967295].nums[0]"}) {
    SCOPED_TRACE(name);
    auto resolved = resolvePath(schema, name);
    ASSERT_TRUE(resolved);
    auto typed = put(*resolved, 1);
    auto patch = PatchBuilder(schema).put(*resolved, 1).finish();
    ASSERT_FALSE(patch);
    EXPECT_EQ(patch.error().code, ErrorCode::InvalidPath);
    auto parsed = parse(schema, std::string("put ") + name + " 1");
    ASSERT_FALSE(typed);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(typed.error().code, ErrorCode::InvalidPath);
    EXPECT_EQ(parsed.error().code, typed.error().code);
  }
  EXPECT_TRUE(fbrequest::remove(schema, "xs[4294967295]"));
  for (auto scope : {"children[4294967295]", "data.items[0]", "children"}) {
    EXPECT_FALSE(PatchBuilder(schema, scope).finish());
    EXPECT_FALSE(parse(schema, std::string("patch ") + scope + " {}"));
  }
  auto failed =
      PatchBuilder(schema).put("xs[0]", 1).put("xs[4294967295]", 1).finish();
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().operations, (std::vector<size_t>{1}));
}

TEST(OperationPaths, RequiredFieldErrorsAgreeAcrossConstructionAndReplay) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Root { xs:[int] (required); } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{xs:[1]}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto typed = fbrequest::remove(schema, "xs");
  auto parsed = parse(schema, "delete xs");
  auto edited = edit(schema, input, "delete xs");
  ASSERT_FALSE(typed);
  ASSERT_FALSE(parsed);
  ASSERT_FALSE(edited);
  EXPECT_EQ(typed.error().code, ErrorCode::RequiredField);
  EXPECT_EQ(parsed.error().code, typed.error().code);
  EXPECT_EQ(edited.error().code, typed.error().code);

  auto element = fbrequest::remove(schema, "xs[0]");
  ASSERT_TRUE(element);
  auto removed = edit(schema, input, element->view());
  ASSERT_TRUE(removed);
  EXPECT_TRUE(exists(schema, *removed, "xs").value());
  EXPECT_FALSE(exists(schema, *removed, "xs[0]").value());

  constexpr auto text = "patch {delete xs[0]; patch {delete xs}}";
  auto nested = parse(schema, text);
  ASSERT_FALSE(nested);
  EXPECT_EQ(nested.error().code, ErrorCode::RequiredField);
  EXPECT_EQ(nested.error().path, "xs");
  EXPECT_EQ(nested.error().operations, (std::vector<size_t>{1, 0}));

  // Recheck offsets even when a different producer allowed this deletion.
  flatbuffers::Parser producer;
  ASSERT_TRUE(producer.Parse("table Root { xs:[int]; } root_type Root;"));
  producer.Serialize();
  auto request =
      parse(*reflection::GetSchema(producer.builder_.GetBufferPointer()), text);
  ASSERT_TRUE(request);
  auto replay = edit(schema, input, request->view());
  ASSERT_FALSE(replay);
  EXPECT_EQ(replay.error().code, nested.error().code);
  EXPECT_EQ(replay.error().operations, nested.error().operations);
  flatbuffers::FlatBufferBuilder dest;
  EXPECT_EQ(
      tryApplyRequest(dest, &schema, flatbuffers::GetAnyRoot(input.data()),
                      &request->serialized())
          .outcome,
      ApplyOutcome::Refused);
  EXPECT_EQ(dest.GetSize(), 0U);
}

TEST(OperationPaths, RejectsReadOnlyUnionMembersBeforeRequiredChecks) {
  flatbuffers::IDLOptions options;
  options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser(options);
  ASSERT_TRUE(parser.Parse(R"(
    struct S { x:int; }
    table T { n:int; }
    union U { T, St:S, Str:string }
    table Root { ru:U (required); us:[U]; }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse(R"({ru_type:"T",ru:{n:1}})"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (auto name : {"ru.St", "ru.Str"}) {
    auto typed = fbrequest::remove(schema, name);
    auto patch = PatchBuilder(schema).remove(name).finish();
    auto text = parse(schema, std::string("delete ") + name);
    for (auto* result : {&typed, &patch, &text}) {
      ASSERT_FALSE(*result);
      EXPECT_EQ(result->error().code, ErrorCode::InvalidPath);
    }
    auto path = resolvePath(schema, name);
    ASSERT_TRUE(path);
    flatbuffers::FlatBufferBuilder b;
    auto offsets = path->offsets();
    auto del =
        wire::CreateDelete(b, b.CreateVector(offsets.data(), offsets.size()));
    wire::FinishRequestBuffer(
        b, wire::CreateRequest(b, Operation::Delete, del.Union()));
    auto request = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
    ASSERT_TRUE(request);
    auto replay = edit(schema, input, *request);
    auto desc = describe(schema, *request);
    ASSERT_FALSE(replay);
    ASSERT_FALSE(desc);
    EXPECT_EQ(replay.error().code, ErrorCode::InvalidPath);
    EXPECT_EQ(desc.error().code, ErrorCode::InvalidPath);
    EXPECT_EQ(replay.error().path, name);
    EXPECT_EQ(desc.error().path, name);
  }
  for (auto name : {"ru", "us[0]"}) {
    auto typed = put(schema, name, 1);
    auto text = parse(schema, std::string("put ") + name + " 1");
    ASSERT_FALSE(typed);
    ASSERT_FALSE(text);
    EXPECT_EQ(typed.error().code, ErrorCode::InvalidPath);
    EXPECT_EQ(text.error().code, ErrorCode::InvalidPath);
  }
}

TEST(OperationPaths, DeletingARequiredUnionMemberClearsTheField) {
  flatbuffers::IDLOptions options;
  options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser(options);
  ASSERT_TRUE(parser.Parse(R"(
    table T { n:int; }
    table Other { m:int; }
    union U { T, Other }
    table Root { ru:U (required); us:[U] (required); }
    root_type Root;
  )"));
  ASSERT_TRUE(
      parser.Parse(R"({ru_type:"T",ru:{n:1},us_type:["T"],us:[{n:2}]})"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  for (auto name : {"ru.T", "ru.Other"}) {
    SCOPED_TRACE(name);
    auto typed = fbrequest::remove(schema, name);
    ASSERT_FALSE(typed);
    EXPECT_EQ(typed.error().code, ErrorCode::RequiredField);
    auto patch = PatchBuilder(schema).remove(name).finish();
    ASSERT_FALSE(patch);
    EXPECT_EQ(patch.error().code, typed.error().code);
    const auto direct = std::string("delete ") + name;
    for (const auto& text : {direct, "patch { " + direct + " }"}) {
      auto parsed = parse(schema, text);
      auto edited = edit(schema, input, text);
      ASSERT_FALSE(parsed);
      ASSERT_FALSE(edited);
      EXPECT_EQ(parsed.error().code, typed.error().code);
      EXPECT_EQ(edited.error().code, typed.error().code);
      EXPECT_EQ(edited.error().path, name);
      if (text != direct)
        EXPECT_EQ(edited.error().operations, (std::vector<size_t>{0}));
    }
  }
  EXPECT_TRUE(fbrequest::remove(schema, "us[0].T"));
  EXPECT_TRUE(edit(schema, input, "delete us[0].T"));
  EXPECT_TRUE(edit(schema, input, "delete ru.T.n"));
  EXPECT_TRUE(edit(schema, input, "patch ru.T {delete n}"));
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
      verifyBuffer(*schema, {source.GetBufferPointer(), source.GetSize()}));
  source.Clear();
  auto name = source.CreateString("root");
  start = source.StartTable();
  source.AddOffset(4, name);
  source.Finish(
      flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
  ASSERT_TRUE(
      verifyBuffer(*schema, {source.GetBufferPointer(), source.GetSize()}));
  for (auto text :
       {"delete name", "put child.n 2", "put children[2].label \"x\"",
        "patch {put child.label \"x\"; delete name}"}) {
    SCOPED_TRACE(text);
    auto request = parse(*schema, text);
    if (!request) continue;
    flatbuffers::FlatBufferBuilder dest;
    auto result = tryApplyRequest(
        dest, schema, flatbuffers::GetAnyRoot(source.GetBufferPointer()),
        &request->serialized());
    EXPECT_EQ(result.outcome, ApplyOutcome::Refused);
    EXPECT_EQ(dest.GetSize(), 0U);
  }
}

namespace {
template <typename T>
concept SingleValue = requires(const reflection::Schema& schema, T value) {
  put(schema, "field", value);
};
template <typename T>
concept PatchValue =
    requires(PatchBuilder& patch, T value) { patch.put("field", value); };

template <typename T>
constexpr bool rejectedValue =
    !std::is_constructible_v<Value, T> && !SingleValue<T> && !PatchValue<T>;

static_assert(rejectedValue<int*>);
static_assert(rejectedValue<void*>);
static_assert(rejectedValue<decltype(L"false")>);
static_assert(rejectedValue<decltype(u8"x")>);
static_assert(rejectedValue<decltype(u"x")>);
static_assert(rejectedValue<decltype(U"x")>);
static_assert(rejectedValue<std::nullptr_t>);
static_assert(SingleValue<bool> && PatchValue<bool>);
static_assert(SingleValue<const char*> && PatchValue<const char*>);
static_assert(SingleValue<int8_t> && PatchValue<uint8_t>);
}  // namespace

TEST(TypedRequests, DistinguishesBooleansStringsAndCharacterCodes) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "table Root { flag:bool; text:string; code:int; } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{}"));
  ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  EXPECT_FALSE(put(schema, "flag", "false"));
  EXPECT_FALSE(PatchBuilder(schema).put("flag", "false").finish());
  auto single = put(schema, "flag", true);
  ASSERT_TRUE(single);
  auto first = edit(schema, input, single->view());
  ASSERT_TRUE(first);
  EXPECT_TRUE(std::get<bool>(get(schema, *first, "flag")->value));
  auto patch = PatchBuilder(schema)
                   .put("flag", false)
                   .put("text", "false")
                   .put("code", 'a')
                   .finish();
  ASSERT_TRUE(patch);
  auto result = edit(schema, *first, patch->view());
  ASSERT_TRUE(result);
  EXPECT_FALSE(std::get<bool>(get(schema, *result, "flag")->value));
  EXPECT_EQ(std::get<std::string_view>(get(schema, *result, "text")->value),
            "false");
  EXPECT_EQ(std::get<int64_t>(get(schema, *result, "code")->value),
            int64_t{'a'});
}

TEST(TypedRequests, ScopedResolvedPathsCheckSchemaAndNumericPrefix) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Child { n:byte; data:[int]; }
    union Choice { A:Child, B:Child }
    table Root { items:[Child]; choice:Choice; }
    root_type Root;
  )")) << parser.error_;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto field = resolvePath(schema, "items[1].n");
  auto vector = resolvePath(schema, "items[1].data");
  auto sibling = resolvePath(schema, "items[10].n");
  auto parent = resolvePath(schema, "items[1]");
  auto a = resolvePath(schema, "choice.A.n");
  auto b = resolvePath(schema, "choice.B.n");
  ASSERT_TRUE(field && vector && sibling && parent && a && b);
  auto element = vector->append("[2]");
  ASSERT_TRUE(element);
  auto scoped = PatchBuilder(schema, "items[01]")
                    .put(*field, 4)
                    .put(*element, 7)
                    .remove(*field)
                    .finish();
  auto strings = PatchBuilder(schema, "items[1]")
                     .put("n", 4)
                     .put("data[2]", 7)
                     .remove("n")
                     .finish();
  ASSERT_TRUE(scoped && strings);
  EXPECT_TRUE(std::ranges::equal(scoped->bytes(), strings->bytes()));
  EXPECT_TRUE(PatchBuilder(schema).put(*a, 1).finish());
  auto other = PatchBuilder(schema, "choice.A").put(*a, 1).put(*b, 2).finish();
  ASSERT_FALSE(other);
  EXPECT_EQ(other.error().code, ErrorCode::InvalidPath);
  EXPECT_EQ(other.error().operations, (std::vector<size_t>{1}));
  EXPECT_FALSE(PatchBuilder(schema, "items[1]").remove(*parent).finish());
  PatchBuilder nested(schema, "items[1]");
  nested.put(*field, 1).remove(*sibling).put(*field, 999);
  auto failed = PatchBuilder(schema).append(nested).finish();
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().path, sibling->text());
  EXPECT_EQ(failed.error().operations, (std::vector<size_t>{0, 1}));
  const ByteBuffer copy(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  auto mismatch = PatchBuilder(*reflection::GetSchema(copy.data()), "items[1]")
                      .remove(*field)
                      .finish();
  ASSERT_FALSE(mismatch);
  EXPECT_EQ(mismatch.error().code, ErrorCode::SchemaMismatch);
}

TEST(TypedRequests, ConstructsAndAppliesScopedOperationsWithoutText) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Child { n:byte; s:string; } table Root { "
                   "child:Child; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder source;
  auto start = source.StartTable();
  source.Finish(
      flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
  std::span<const uint8_t> bytes(source.GetBufferPointer(), source.GetSize());
  EXPECT_FALSE(put(schema, "child.n", 128));
  EXPECT_FALSE(put(schema, "child.s", false));
  EXPECT_TRUE(fbrequest::remove(schema, "child.n"));
  auto patch = PatchBuilder(schema, "child")
                   .put("n", 7)
                   .put("s", "hello")
                   .remove("n")
                   .finish();
  ASSERT_TRUE(patch);
  auto result = edit(schema, bytes, patch->view());
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, edit(schema, bytes,
                          R"(patch child { put n 7; put s "hello"; delete n })")
                         .value());
  auto invalid = PatchBuilder(schema).put("child.n", 2).put("bad", 3).finish();
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error().operations.front(), 1U);
  EXPECT_TRUE(PatchBuilder(schema).finish());
}

TEST(PatchComposition, CopiesRootRequestsAndRebasesOnlyTheOuterScope) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Item { n:int; nums:[int]; }
    table Root { item:Item; x:int; }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse("{}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  PatchBuilder root(schema);
  {
    auto table = parse(schema, "put item {n:1}");
    auto list = parse(schema, "put item.nums [2,3]");
    auto nested = parse(schema, "patch item {patch {put n 4}}");
    auto empty = parse(schema, "patch {}");
    ASSERT_TRUE(table && list && nested && empty);
    PatchBuilder child(schema, "item");
    child.append(list->view()).append(nested->view()).put("nums[1]", 5);
    root.put("x", 1).append(table->view()).append(child).append(empty->view());
    child.remove("n");
  }
  auto request = root.put("x", 2).finish();
  ASSERT_TRUE(request);
  auto updated = edit(schema, input, request->view());
  ASSERT_TRUE(updated);
  auto expected = edit(schema, input,
                       "patch {put x 1; put item {n:1}; put item.nums [2,3]; "
                       "put item.n 4; put item.nums[1] 5; put x 2}");
  ASSERT_TRUE(expected);
  EXPECT_EQ(*updated, *expected);
  auto missing = fbrequest::remove(schema, "item.nums[9]");
  ASSERT_TRUE(missing);
  auto rollback = root.append(missing->view()).finish();
  ASSERT_TRUE(rollback);
  flatbuffers::FlatBufferBuilder destination;
  auto failed = editInto(destination, schema, input, rollback->view());
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().code, ErrorCode::NotStored);
  EXPECT_EQ(destination.GetSize(), 0U);
}

TEST(PatchComposition, ReplaceScopeFromParentAndKeepWireReplay) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Root { x:int; child:Root; } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{child:{child:{x:1}}}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto putChild = parse(schema, "put child.child {x:7}");
  auto removeChild = remove(schema, "child.child");
  ASSERT_TRUE(putChild && removeChild);
  for (auto op : {putChild->view(), removeChild->view()}) {
    auto bad = PatchBuilder(schema, "child.child")
                   .put("x", 2)
                   .append(op)
                   .put("x", 8)
                   .finish();
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidPath);
    EXPECT_EQ(bad.error().path, "child.child");
    EXPECT_EQ(bad.error().operations, (std::vector<size_t>{1}));
  }

  PatchBuilder child(schema, "child.child");
  child.put("x", 8);
  auto patch = PatchBuilder(schema, "child")
                   .append(putChild->view())
                   .append(child)
                   .finish();
  ASSERT_TRUE(patch);
  auto description = describe(schema, patch->view());
  ASSERT_TRUE(description);
  auto result = edit(schema, input, description->format());
  ASSERT_TRUE(result);
  auto expected = edit(schema, input, "put child.child {x:8}");
  ASSERT_TRUE(expected);
  EXPECT_EQ(*result, *expected);

  // The old builder wrote a present, empty offsets vector.
  wire::RequestT old;
  putChild->view().serialized().UnPackTo(&old);
  const auto* put = old.operation.AsPut();
  flatbuffers::FlatBufferBuilder b;
  const std::vector<uint32_t> empty;
  const std::vector<Operation> types{Operation::Put};
  const std::vector<flatbuffers::Offset<void>> ops{
      wire::CreatePutDirect(b, &empty, &put->payload).Union()};
  auto scope = wire::CreatePatchDirect(b, &put->offsets, &types, &ops);
  wire::FinishRequestBuffer(
      b, wire::CreateRequest(b, Operation::Patch, scope.Union()));
  auto replay = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  ASSERT_TRUE(replay);
  EXPECT_TRUE(validate(schema, *replay));
  auto unspellable = describe(schema, *replay);
  ASSERT_FALSE(unspellable);
  EXPECT_EQ(unspellable.error().code, ErrorCode::InvalidPath);
  EXPECT_EQ(unspellable.error().operations, std::vector<size_t>{0});
  for (auto scopeName : {"", "child", "child.child"}) {
    auto rejected = PatchBuilder(schema, scopeName)
                        .put("x", 1)
                        .append(*replay)
                        .put("x", 9)
                        .finish();
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code, ErrorCode::InvalidPath);
    EXPECT_EQ(rejected.error().operations, (std::vector<size_t>{1, 0}));
  }
  auto restored = edit(schema, input, *replay);
  ASSERT_TRUE(restored) << restored.error().message;
  auto replaced = edit(schema, input, putChild->view());
  ASSERT_TRUE(replaced);
  EXPECT_EQ(*restored, *replaced);
}

TEST(PatchComposition, BuilderSnapshotsMatchSerializedChildren) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Root { x:int; a:Root; b:Root; } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{a:{x:1}}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  PatchBuilder child(schema, "a");
  child.put("x", 2).append(PatchBuilder(schema, "a"));
  auto original = child.finish();
  ASSERT_TRUE(original);
  PatchBuilder parent(schema, "a");
  parent.append(child);
  child.put("x", 3);
  auto expected = PatchBuilder(schema, "a").append(original->view()).finish();
  auto actual = parent.finish();
  ASSERT_TRUE(expected && actual);
  EXPECT_TRUE(std::ranges::equal(actual->bytes(), expected->bytes()));
  auto result = edit(schema, input, actual->view());
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, edit(schema, input, "put a.x 2").value());
  auto sibling = PatchBuilder(schema, "b").append(child).finish();
  ASSERT_FALSE(sibling);
  EXPECT_EQ(sibling.error().code, ErrorCode::InvalidPath);

  parent.append(parent);
  auto self = parent.finish();
  auto viaWire = PatchBuilder(schema, "a")
                     .append(original->view())
                     .append(actual->view())
                     .finish();
  ASSERT_TRUE(self && viaWire);
  EXPECT_TRUE(std::ranges::equal(self->bytes(), viaWire->bytes()));
}

TEST(PatchComposition, ConstructionLimitsCountScopeAndNestedOperationsOnce) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; a:Root; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  PatchBuilder child(schema, "a.a");
  child.put("x", 1);
  auto wire = child.finish();
  ASSERT_TRUE(wire);
  Limits limits;
  limits.maxOperations = 4;
  limits.maxPathDepth = 3;
  limits.maxPatchDepth = 2;
  const auto build = [&](bool viaWire) {
    PatchBuilder outer(schema, "a", limits);
    outer.put("x", 0);
    if (viaWire)
      outer.append(wire->view());
    else
      outer.append(child);
    return outer.finish();
  };
  constexpr auto text = "patch a {put x 0; patch a {put x 1}}";
  auto full = build(false);
  ASSERT_TRUE(full);
  EXPECT_TRUE(build(true));
  EXPECT_TRUE(parse(schema, text, limits));
  EXPECT_TRUE(describe(schema, full->view(), limits));
  for (auto* cap :
       {&limits.maxOperations, &limits.maxPatchDepth, &limits.maxPathDepth}) {
    --*cap;
    for (bool viaWire : {true, false}) {
      auto failed = build(viaWire);
      ASSERT_FALSE(failed);
      EXPECT_EQ(failed.error().code, ErrorCode::ResourceLimit);
      EXPECT_EQ(failed.error().operations, cap == &limits.maxPatchDepth
                                               ? std::vector<size_t>{1}
                                               : (std::vector<size_t>{1, 0}));
    }
    EXPECT_FALSE(parse(schema, text, limits));
    EXPECT_FALSE(describe(schema, full->view(), limits));
    ++*cap;
  }
  limits.maxRequestBytes = full->bytes().size();
  EXPECT_TRUE(build(false));
  EXPECT_TRUE(build(true));
  --limits.maxRequestBytes;
  EXPECT_EQ(build(false).error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(build(true).error().code, ErrorCode::ResourceLimit);
}

TEST(PatchComposition, ConstructionLimitsRetainFirstFailure) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:string; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  Limits limits;
  limits.maxOperations = 0;
  EXPECT_EQ(PatchBuilder(schema, {}, limits).finish().error().code,
            ErrorCode::ResourceLimit);
  limits.maxOperations = 4;
  PatchBuilder self(schema, {}, limits);
  self.put("x", "a").append(self);
  ASSERT_TRUE(self.finish());
  auto failed = self.append(self).remove("bad").finish();
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().operations, std::vector<size_t>{2});
  EXPECT_EQ(failed.error().code, ErrorCode::ResourceLimit);
  limits.maxOperations = Limits{}.maxOperations;
  limits.maxRequestBytes = 256;
  auto oversize = PatchBuilder(schema, {}, limits)
                      .put("x", std::string(260, 'x'))
                      .remove("bad")
                      .finish();
  ASSERT_FALSE(oversize);
  EXPECT_EQ(oversize.error().operations, std::vector<size_t>{0});
  EXPECT_EQ(oversize.error().code, ErrorCode::ResourceLimit);
  PatchBuilder child(schema);
  child.put("x", std::string(140, 'x'));
  auto total =
      PatchBuilder(schema, {}, limits).append(child).append(child).finish();
  ASSERT_FALSE(total);
  EXPECT_EQ(total.error().operations, (std::vector<size_t>{1, 0}));
  EXPECT_EQ(total.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(total.error().message, "request exceeds byte limit");
  EXPECT_EQ(total.error().path, "x");
  auto serialized = child.finish();
  ASSERT_TRUE(serialized);
  auto viaWire = PatchBuilder(schema, {}, limits)
                     .append(serialized->view())
                     .append(serialized->view())
                     .finish();
  ASSERT_FALSE(viaWire);
  EXPECT_EQ(viaWire.error().message, total.error().message);
  EXPECT_EQ(viaWire.error().operations, total.error().operations);
  EXPECT_EQ(viaWire.error().path, total.error().path);
}

TEST(PatchComposition, SharesTheConstructionBudgetAcrossStructElements) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "struct S { a:[int:4]; } table R { items:[S]; } root_type R;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const int data[] = {1, 2, 3, 4};
  auto item = Value::structure({{"a", Value(std::span{data})}});
  auto list = Value::structures({item, item});
  auto patch = PatchBuilder(schema).put("items", list).finish();
  ASSERT_TRUE(patch);
  Limits limits;
  limits.maxRequestBytes = patch->view().bytes().size();
  EXPECT_TRUE(PatchBuilder(schema, {}, limits).put("items", list).finish());

  // Each item fits alone. Together they exceed the remaining eleven
  // bytes before encoding can reject the second item's unknown field.
  limits.maxRequestBytes = 16 + 11;
  auto bad = Value::structure({{"bad", Value(std::span{data})}});
  auto mixed = Value::structures({item, bad});
  auto result = PatchBuilder(schema, {}, limits).put("items", mixed).finish();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(result.error().path, "items");
  auto unlimited = PatchBuilder(schema).put("items", mixed).finish();
  ASSERT_FALSE(unlimited);
  EXPECT_EQ(unlimited.error().code, ErrorCode::InvalidValue);
}

TEST(PatchComposition, ChildrenKeepTheirOwnByteLimit) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:string; a:Root; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto child = [&](std::optional<Limits> limits) {
    return PatchBuilder(schema, "a", limits).put("x", std::string(40, 'x'));
  };
  const auto exact = child({}).finish()->bytes().size();
  for (const auto& parentLimits :
       {std::optional<Limits>{}, std::optional{Limits{}}}) {
    Limits limits;
    limits.maxRequestBytes = exact;
    EXPECT_TRUE(
        PatchBuilder(schema, {}, parentLimits).append(child(limits)).finish());
    // The payload still fits, so only the finished size exceeds the limit.
    --limits.maxRequestBytes;
    const auto small = child(limits);
    ASSERT_FALSE(small.finish());
    auto result = PatchBuilder(schema, {}, parentLimits)
                      .put("x", "first")
                      .append(small)
                      .remove("bad")
                      .finish();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(result.error().message, small.finish().error().message);
    EXPECT_EQ(result.error().operations, std::vector<size_t>{1});
    EXPECT_EQ(result.error().path, "a");
  }
}

TEST(PatchComposition, ChildByteLimitCoversEveryKindOfChild) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Root { x:string; a:Root; b:Root; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto payload = std::string(40, 'x');
  const auto view = put(schema, "a.x", payload);
  ASSERT_TRUE(view);
  // Each child is one byte over its limit, or exactly at it.
  const auto check = [&](auto build) {
    Limits limits;
    limits.maxRequestBytes =
        build(PatchBuilder(schema, "a")).finish()->bytes().size();
    const auto exact = build(PatchBuilder(schema, "a", limits));
    EXPECT_TRUE(PatchBuilder(schema).append(exact).finish());
    --limits.maxRequestBytes;
    const auto over = build(PatchBuilder(schema, "a", limits));
    auto result = PatchBuilder(schema).append(over).finish();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(result.error().operations, std::vector<size_t>{0});
    // The failure passes through a middle builder without limits.
    auto nested =
        PatchBuilder(schema).append(PatchBuilder(schema).append(over)).finish();
    ASSERT_FALSE(nested);
    EXPECT_EQ(nested.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(nested.error().operations, (std::vector<size_t>{0, 0}));
    auto self = over;
    EXPECT_FALSE(self.append(self).finish());
    // A scope mismatch is reported first, since no limit would fix it.
    auto outside = PatchBuilder(schema, "b").append(over).finish();
    ASSERT_FALSE(outside);
    EXPECT_EQ(outside.error().code, ErrorCode::InvalidPath);
  };
  check([](PatchBuilder child) { return child; });
  check([&](PatchBuilder child) { return child.put("x", payload); });
  check([&](PatchBuilder child) { return child.append(view->view()); });

  // Too deep for the verifier as well, but the byte limit is checked first,
  // as in finish.
  PatchBuilder deep(schema);
  while (PatchBuilder(schema).append(deep).finish())
    deep = PatchBuilder(schema).append(deep);
  Limits limits;
  limits.maxRequestBytes = 1000;
  limits.maxPatchDepth = 1000;
  PatchBuilder child(schema, {}, limits);
  child.append(deep);
  const auto alone = child.finish();
  const auto appended = PatchBuilder(schema).append(child).finish();
  ASSERT_FALSE(alone);
  ASSERT_FALSE(appended);
  EXPECT_EQ(alone.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(appended.error().code, alone.error().code);
}

TEST(PatchComposition, ChecksLimitsBeforeAndAfterPayloadEncoding) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:string; n:int; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  Limits limits;
  limits.maxRequestBytes = 20;
  // Five bytes do not fit even before checking the destination type.
  auto before = PatchBuilder(schema, {}, limits).put("n", "abcde").finish();
  ASSERT_FALSE(before);
  EXPECT_EQ(before.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(before.error().message, "request exceeds byte limit");
  EXPECT_EQ(before.error().path, "n");
  // Four characters fit until FlexBuffers adds the string length and tag.
  auto after =
      PatchBuilder(schema, {}, limits).put("x", "abcd").remove("bad").finish();
  ASSERT_FALSE(after);
  EXPECT_EQ(after.error().message, before.error().message);
  EXPECT_EQ(after.error().operations, std::vector<size_t>{0});
  EXPECT_EQ(after.error().path, "x");
  limits = Limits{};
  limits.maxOperations = 1;
  auto bad = PatchBuilder(schema, {}, limits).put("bad", 1).finish();
  ASSERT_FALSE(bad);
  EXPECT_EQ(bad.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(bad.error().message,
            parse(schema, "patch {put bad 1}", limits).error().message);
}

TEST(PatchComposition, LimitsLocateRelativePathOfNativeGrandchild) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table R { a:R; x:int; } root_type R;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  Limits limits;
  limits.maxPathDepth = 2;
  EXPECT_TRUE(PatchBuilder(schema, "a.a", limits).finish());
  auto scope = PatchBuilder(schema, "a.a.a", limits).finish();
  ASSERT_FALSE(scope);
  EXPECT_EQ(scope.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(scope.error().path, "a.a.a");
  PatchBuilder inner(schema, "a.a");
  inner.put("x", 1);
  PatchBuilder child(schema, "a");
  child.append(inner);
  auto wire = child.finish();
  ASSERT_TRUE(wire);
  auto full = PatchBuilder(schema).append(child).finish();
  ASSERT_TRUE(full);
  constexpr auto text = "patch {patch a {patch a {put x 1}}}";
  for (auto* cap :
       {&limits.maxPathDepth, &limits.maxPatchDepth, &limits.maxOperations}) {
    limits = Limits{};
    *cap = cap == &limits.maxPatchDepth   ? 2
           : cap == &limits.maxOperations ? 3
                                          : 2;
    auto native = PatchBuilder(schema, {}, limits).append(child).finish();
    auto replay =
        PatchBuilder(schema, {}, limits).append(wire->view()).finish();
    auto parsed = parse(schema, text, limits);
    auto inspected = describe(schema, full->view(), limits);
    ASSERT_FALSE(native || replay || parsed || inspected);
    for (const Error* error : {&native.error(), &replay.error(),
                               &parsed.error(), &inspected.error()}) {
      EXPECT_EQ(error->code, ErrorCode::ResourceLimit);
      EXPECT_EQ(error->message, native.error().message);
      EXPECT_EQ(error->operations, native.error().operations);
    }
    if (cap == &limits.maxPathDepth) {
      EXPECT_EQ(native.error().operations, (std::vector<size_t>{0, 0, 0}));
      EXPECT_EQ(native.error().path, "x");
      EXPECT_EQ(native.error().path, parsed.error().path);
      EXPECT_EQ(native.error().path, replay.error().path);
    }
  }
}

TEST(PatchComposition, BuilderAppendRetainsChildVerifierDepthLimit) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse("table Root { x:int; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  PatchBuilder child(schema);
  for (size_t i = 2; i < flatbuffers::Verifier::Options{}.max_depth; ++i) {
    PatchBuilder parent(schema);
    parent.append(child);
    child = std::move(parent);
  }
  ASSERT_TRUE(child.finish());
  PatchBuilder deep(schema);
  deep.append(child);
  auto tooDeep = deep.finish();
  ASSERT_FALSE(tooDeep);
  EXPECT_EQ(tooDeep.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(tooDeep.error().message, "invalid request envelope");
  auto rejected =
      PatchBuilder(schema).put("x", 1).append(deep).remove("bad").finish();
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(rejected.error().operations, std::vector<size_t>{1});
}

TEST(PatchComposition, WireTableVectorReportsCorruptPayloadAndUnknownOffset) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Child { name:string; } table Root { x:int; "
                   "kids:[Child]; } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto patch = parse(schema, R"(patch {put x 1;put kids [{name:"a"}]})");
  ASSERT_TRUE(patch);
  for (bool invalidOffset : {false, true}) {
    ByteBuffer bytes(patch->bytes().begin(), patch->bytes().end());
    const auto* child =
        static_cast<const wire::Put*>(wire::GetRequest(bytes.data())
                                          ->operation_as_Patch()
                                          ->updates()
                                          ->Get(1));
    if (invalidOffset) {
      const auto* offset =
          reinterpret_cast<const uint8_t*>(child->offsets()->data());
      flatbuffers::WriteScalar<uint32_t>(bytes.data() + (offset - bytes.data()),
                                         65534);
    } else {
      const auto* payload = child->payload();
      bytes[static_cast<size_t>(payload->data() - bytes.data())
            + payload->size() - 1] = 0;
    }
    auto view = RequestView::fromBytes(bytes);
    ASSERT_TRUE(view);
    auto result = edit(schema, input, *view);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().operations, std::vector<size_t>{1});
    EXPECT_EQ(result.error().code,
              invalidOffset ? ErrorCode::InvalidPath : ErrorCode::InvalidValue);
    EXPECT_EQ(result.error().path, invalidOffset ? "<offset 65534>" : "kids");
    if (!invalidOffset)
      EXPECT_EQ(result.error().message, "malformed FlexBuffers put payload");
  }
}

TEST(PatchComposition, DescriptionKeepsRelativeTargetsAndUnionAliases) {
  flatbuffers::IDLOptions options;
  options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser(options);
  ASSERT_TRUE(parser.Parse(R"(
    struct Pair { values:[int:2]; }
    table Leaf { n:int; p:Pair; }
    union Choice { First:Leaf = 2, Second:Leaf = 7 }
    table Root { child:Root; us:[Choice]; items:[Leaf]; }
    root_type Root;
  )")) << parser.error_;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto request =
      parse(schema,
            "patch child {patch us[1].Second {put p.values[0] 9; put n 3}; put "
            "items [{n:5}]; put items[0] {n:4}; put us[0].First {n:1}}");
  ASSERT_TRUE(request);
  auto description = describe(schema, request->view());
  ASSERT_TRUE(description);
  ASSERT_EQ(description->children.size(), 4u);
  const auto& nested = description->children[0];
  EXPECT_EQ(nested.path, "us[1].Second");
  ASSERT_EQ(nested.children.size(), 2u);
  EXPECT_EQ(nested.children[0].path, "p.values[0]");
  EXPECT_EQ(nested.children[1].path, "n");
  EXPECT_EQ(description->children[3].path, "us[0].First");
  auto replay = parse(schema, description->format());
  ASSERT_TRUE(replay);
  EXPECT_EQ(describe(schema, replay->view())->format(), description->format());
}

TEST(PatchComposition, SharedValidationAgreesAcrossRequestSources) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Root { child:Root; xs:[int]; } root_type Root;"));
  ASSERT_TRUE(parser.Parse("{child:{xs:[1,2]}}"));
  ByteBuffer source(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto parsed =
      parse(schema,
            "patch {patch child {insert xs[1] 3; put xs[0] 4; delete xs[2]}}");
  PatchBuilder child(schema, "child");
  child.insert("xs[1]", 3).put("xs[0]", 4).remove("xs[2]");
  auto typed = PatchBuilder(schema).append(child).finish();
  auto serialized = child.finish();
  ASSERT_TRUE(parsed && typed && serialized);
  auto appended = PatchBuilder(schema).append(serialized->view()).finish();
  auto raw = RequestView::fromBytes(parsed->bytes());
  auto bound = bindSchema(typed->view(), "v1");
  ASSERT_TRUE(appended && raw && bound);
  auto replay = readBound(*bound, "v1");
  ASSERT_TRUE(replay);
  auto expected = edit(schema, source, "put child.xs [4,3]");
  ASSERT_TRUE(expected);
  for (auto request :
       {parsed->view(), typed->view(), appended->view(), *raw, *replay}) {
    auto description = describe(schema, request);
    ASSERT_TRUE(description);
    EXPECT_EQ(edit(schema, source, description->format()).value(), *expected);
    EXPECT_EQ(edit(schema, source, request).value(), *expected);
    EditOptions options;
    options.limits.maxOperations = 4;
    flatbuffers::FlatBufferBuilder builder;
    auto limited = editInto(builder, schema, source, request, options);
    ASSERT_FALSE(limited);
    EXPECT_EQ(limited.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(limited.error().operations, (std::vector<size_t>{0, 2}));
    EXPECT_EQ(limited.error().path, "xs[2]");
    EXPECT_EQ(builder.GetSize(), 0u);
  }
}

TEST(PatchComposition, RejectsInvalidChildrenAndRetainsFirstFailure) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table Root { x:int; child:Root; } root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto outside = put(schema, "x", 3);
  ASSERT_TRUE(outside);
  PatchBuilder inner(schema, "child");
  inner.put("x", 2).append(outside->view()).put("bad", 1);
  auto result =
      PatchBuilder(schema).put("x", 1).append(inner).remove("bad").finish();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, ErrorCode::InvalidPath);
  EXPECT_EQ(result.error().operations, (std::vector<size_t>{1, 1}));
  auto sibling = ByteBuffer(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  PatchBuilder other(*reflection::GetSchema(sibling.data()));
  auto mismatch = PatchBuilder(schema).append(other).finish();
  ASSERT_FALSE(mismatch);
  EXPECT_EQ(mismatch.error().code, ErrorCode::SchemaMismatch);
  flatbuffers::FlatBufferBuilder b;
  b.Finish(
      wire::CreateRequest(b, Operation::Delete, wire::CreateDelete(b).Union()));
  auto bad = RequestView::fromBytes({b.GetBufferPointer(), b.GetSize()});
  ASSERT_TRUE(bad);
  auto malformed = PatchBuilder(schema).append(*bad).finish();
  ASSERT_FALSE(malformed);
  EXPECT_EQ(malformed.error().code, ErrorCode::InvalidRequest);
}

TEST(Inspection, ReadsPresenceDefaultsSubscriptsAndUnionTags) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      "table Child { s:string; } union Choice { Child } table Root { n:int=7; "
      "items:[Child]; choice:Choice; } root_type Root;"));
  ASSERT_TRUE(
      parser.Parse(R"({items:[{s:"a"}],choice_type:"Child",choice:{s:"b"}})"));
  ByteBuffer bytes(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto absent = get(schema, bytes, "n");
  ASSERT_TRUE(absent);
  EXPECT_FALSE(absent->stored);
  EXPECT_EQ(std::get<int64_t>(absent->value), 7);
  auto stored = edit(schema, bytes, "put n 7");
  ASSERT_TRUE(stored);
  EXPECT_TRUE(exists(schema, *stored, "n").value());
  EXPECT_FALSE(exists(schema, bytes, "items[1].s").value());
  EXPECT_EQ(std::get<std::string_view>(get(schema, bytes, "items[0].s")->value),
            "a");
  EXPECT_EQ(
      std::get<std::string_view>(get(schema, bytes, "choice.Child.s")->value),
      "b");
  EXPECT_EQ(std::get<Sequence>(get(schema, bytes, "items")->value).size, 1U);
  EXPECT_FALSE(get(schema, bytes, "typo"));
}

TEST(Inspection, DocumentViewBindsVerifiedSourceAndSchema) {
  constexpr auto definition =
      "table Root { n:int=7; name:string; } root_type Root;";
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(definition));
  ASSERT_TRUE(parser.Parse(R"({name:"sample"})"));
  ByteBuffer bytes(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto view = DocumentView::fromBytes(schema, bytes);
  ASSERT_TRUE(view);
  EXPECT_EQ(&view->schema(), &schema);
  EXPECT_EQ(view->bytes().data(), bytes.data());

  const auto name = resolvePath(schema, "name");
  ASSERT_TRUE(name);
  const auto direct = get(*name, bytes);
  ASSERT_TRUE(direct);
  const auto text = std::get<std::string_view>(direct->value);
  EXPECT_EQ(text, "sample");
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(std::get<std::string_view>(view->get(*name).value().value).data(),
              text.data());
    EXPECT_EQ(view->exists(*name).value(), exists(*name, bytes).value());
    EXPECT_EQ(view->exists("n").value(), exists(schema, bytes, "n").value());
    const auto n = view->get("n");
    ASSERT_TRUE(n);
    EXPECT_FALSE(n->stored);
    EXPECT_EQ(std::get<int64_t>(n->value), 7);
  }
  EXPECT_EQ(view->get("missing").error().path, "missing");
  EXPECT_EQ(view->exists("missing").error().code, ErrorCode::InvalidPath);

  flatbuffers::Parser other;
  ASSERT_TRUE(other.Parse(definition));
  other.Serialize();
  auto foreign = resolvePath(
      *reflection::GetSchema(other.builder_.GetBufferPointer()), "name");
  ASSERT_TRUE(foreign);
  EXPECT_EQ(view->get(*foreign).error().code, ErrorCode::SchemaMismatch);
  EXPECT_EQ(view->exists(*foreign).error().code, ErrorCode::SchemaMismatch);

  EXPECT_EQ(DocumentView::fromBytes(schema, {}).error().code,
            ErrorCode::InvalidSource);
  EXPECT_EQ(
      DocumentView::fromBytes(schema, std::span(bytes).first(4)).error().code,
      ErrorCode::InvalidSource);
  ByteBuffer shifted(1);
  shifted.insert(shifted.end(), bytes.begin(), bytes.end());
  EXPECT_EQ(DocumentView::fromBytes(schema, std::span(shifted).subspan(1))
                .error()
                .code,
            ErrorCode::InvalidSource);
  flatbuffers::Parser rootless;
  ASSERT_TRUE(rootless.Parse("table Root { n:int; }"));
  rootless.Serialize();
  EXPECT_EQ(
      DocumentView::fromBytes(
          *reflection::GetSchema(rootless.builder_.GetBufferPointer()), bytes)
          .error()
          .code,
      ErrorCode::InvalidSchema);
}

TEST(Inspection, ReusesVerifiedOutputAcrossIndependentBuilders) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      R"(table Root { n:int; text:string; } root_type Root; file_identifier "ROOT";)"));
  ASSERT_TRUE(parser.Parse(R"({n:1,text:"keep"})"));
  ByteBuffer bytes(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto current = DocumentView::fromBytes(schema, bytes);
  ASSERT_TRUE(current);
  flatbuffers::FlatBufferBuilder builders[2];
  for (int i = 0; i < 6; ++i) {
    auto request = put(schema, "n", i + 2);
    ASSERT_TRUE(request);
    auto expected = edit(schema, current->bytes(), request->view());
    ASSERT_TRUE(expected);
    EXPECT_EQ(edit(*current, request->view()).value(), *expected);
    EXPECT_EQ(edit(*current, "put n " + std::to_string(i + 2)).value(),
              *expected);
    auto& scratch = builders[i % 2];
    auto next = editInto(scratch, *current, request->view());
    ASSERT_TRUE(next);
    EXPECT_EQ(next->bytes().data(), scratch.GetBufferPointer());
    EXPECT_TRUE(std::ranges::equal(next->bytes(), *expected));
    EXPECT_EQ(std::get<int64_t>(next->get("n").value().value), i + 2);
    EXPECT_EQ(std::get<std::string_view>(next->get("text").value().value),
              "keep");
    auto fromView = copyBuffer(*next, {.useStringPooling = true});
    auto fromBytes = copyBuffer(schema, *expected, {.useStringPooling = true});
    ASSERT_TRUE(fromView && fromBytes);
    EXPECT_EQ(*fromView, *fromBytes);
    EXPECT_TRUE(tryCopyTable(scratch, *next).IsNull());
    EXPECT_EQ(editInto(scratch, *next, request->view()).error().code,
              ErrorCode::InvalidArgument);
    // Drop the old borrow before its builder becomes scratch again.
    current = next;
  }
  EditOptions limited;
  limited.limits.maxOutputBytes = 1;
  auto request = put(schema, "n", 12);
  ASSERT_TRUE(request);
  EXPECT_EQ(
      editInto(builders[0], *current, request->view(), limited).error().code,
      ErrorCode::ResourceLimit);
  EXPECT_EQ(std::get<int64_t>(current->get("n").value().value), 7);
  ByteBuffer replacement(current->bytes().begin(), current->bytes().end());
  current = DocumentView::fromBytes(schema, replacement);
  builders[1].Clear();
  bytes.swap(replacement);
  current = DocumentView::fromBytes(schema, bytes);
  ASSERT_TRUE(current);
  EXPECT_EQ(std::get<int64_t>(current->get("n").value().value), 7);
  EXPECT_EQ(edit(*current, "delete missing").error().code,
            ErrorCode::InvalidPath);
}

TEST(Inspection, ReadsStringAndStructSelectorsWithoutEnablingWrites) {
  flatbuffers::IDLOptions options;
  options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser(options);
  ASSERT_TRUE(parser.Parse(R"(
    struct Point { coords:[int:2]; }
    union Choice { P:Point, Text:string }
    table Root { u:Choice; us:[Choice]; }
    root_type Root;
  )")) << parser.error_;
  ASSERT_TRUE(parser.Parse(R"({u_type:"Text",u:"hello",
    us_type:["P","Text"],us:[{coords:[3,7]},"world"]})"))
      << parser.error_;
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto doc = DocumentView::fromBytes(schema, input);
  ASSERT_TRUE(doc);
  auto text = resolvePath(schema, "u.Text");
  ASSERT_TRUE(text && text->selectedMember());
  EXPECT_EQ(text->selectedMember()->name()->str(), "Text");
  EXPECT_EQ(text->object(), nullptr);
  auto greeting = doc->get(*text);
  ASSERT_TRUE(greeting && greeting->stored);
  EXPECT_EQ(std::get<std::string_view>(greeting->value), "hello");
  auto items = resolvePath(schema, "us");
  ASSERT_TRUE(items);
  auto point = items->append("[0].P");
  ASSERT_TRUE(point && point->selectedMember());
  auto coordinate = point->append("coords[1]");
  ASSERT_TRUE(coordinate && coordinate->insideStruct());
  auto read = doc->get(*coordinate);
  ASSERT_TRUE(read && read->stored);
  EXPECT_EQ(std::get<int64_t>(read->value), 7);
  auto mismatch = doc->get("us[1].P");
  ASSERT_TRUE(mismatch && !mismatch->stored && mismatch->activeMember);
  EXPECT_EQ(mismatch->activeMember->name()->str(), "Text");
  EXPECT_FALSE(point->append("coords[2]"));
  EXPECT_FALSE(text->append("x"));
  EXPECT_FALSE(put(*coordinate, 1));
  EXPECT_FALSE(remove(*text));
  EXPECT_FALSE(parse(schema, "put us[0].P.coords[1] 9"));
  EXPECT_FALSE(parse(schema, "delete u.Text"));
}

TEST(Inspection, DistinguishesSelectedAndActiveUnionAliases) {
  flatbuffers::IDLOptions options;
  options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser(options);
  ASSERT_TRUE(parser.Parse(R"(
    table Leaf { n:int; }
    union Choice { First:Leaf = 2, Second:Leaf = 7, Text:string = 9 }
    table Root { u:Choice; us:[Choice]; child:Root; }
    root_type Root;
  )")) << parser.error_;
  ASSERT_TRUE(parser.Parse(R"({u_type:"Second",u:{n:5},
    us_type:["First","Text"],us:[{n:3},"hello"]})"))
      << parser.error_;
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto first = resolvePath(schema, "u.First");
  const auto second = resolvePath(schema, "u.Second");
  ASSERT_TRUE(first && second);
  EXPECT_EQ(first->type(), reflection::Union);
  EXPECT_EQ(&first->field(), &second->field());
  EXPECT_EQ(first->object(), second->object());
  ASSERT_NE(first->selectedMember(), nullptr);
  ASSERT_NE(second->selectedMember(), nullptr);
  EXPECT_EQ(first->selectedMember()->value(), 2);
  EXPECT_EQ(second->selectedMember()->value(), 7);
  EXPECT_EQ(second->selectedMember()->name()->str(), "Second");
  auto read = get(schema, input, "u");
  ASSERT_TRUE(read && read->stored);
  EXPECT_EQ(read->activeMember, second->selectedMember());
  auto mismatch = get(*first, input);
  ASSERT_TRUE(mismatch);
  EXPECT_FALSE(mismatch->stored);
  EXPECT_EQ(mismatch->activeMember, second->selectedMember());
  auto nested = get(schema, input, "u.First.n");
  ASSERT_TRUE(nested);
  EXPECT_FALSE(nested->stored);
  EXPECT_EQ(nested->activeMember, nullptr);
  const auto element = resolvePath(schema, "us[0].First");
  ASSERT_TRUE(element);
  EXPECT_EQ(element->selectedMember(), first->selectedMember());
  auto selected = get(*element, input);
  ASSERT_TRUE(selected && selected->stored);
  EXPECT_EQ(selected->activeMember, first->selectedMember());
  auto text = get(schema, input, "us[1]");
  ASSERT_TRUE(text && text->activeMember);
  EXPECT_EQ(text->activeMember->value(), 9);
  EXPECT_EQ(std::get<std::string_view>(text->value), "hello");
  for (auto name : {"child.u", "us[3]", "u.Second.n", "us"}) {
    auto result = get(schema, input, name);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->activeMember, nullptr);
  }
  auto cleared = edit(schema, input, "delete u");
  ASSERT_TRUE(cleared);
  auto none = get(schema, *cleared, "u");
  ASSERT_TRUE(none && none->activeMember);
  EXPECT_FALSE(none->stored);
  EXPECT_EQ(none->activeMember->value(), 0);
}

namespace {
// Read every field and element below `object` through results, and check
// each against a read of its full path from the root.
void expectSameReads(const DocumentView& doc, const Object& object,
                     const std::string& prefix, int& reads) {
  const auto same = [&](const ReadResult& actual, const std::string& path) {
    SCOPED_TRACE(path);
    ++reads;
    const auto expected = doc.get(path);
    ASSERT_TRUE(expected) << toString(expected.error());
    EXPECT_EQ(actual.stored, expected->stored);
    EXPECT_EQ(actual.activeMember, expected->activeMember);
    ASSERT_EQ(actual.value.index(), expected->value.index());
    std::visit(
        [&]<class T>(const T& value) {
          const auto& other = std::get<T>(expected->value);
          if constexpr (std::same_as<T, Object>)
            EXPECT_EQ(value.definition, other.definition);
          else if constexpr (std::same_as<T, Sequence>)
            EXPECT_EQ(value.size, other.size);
          else if constexpr (std::same_as<T, std::string_view>)
            EXPECT_EQ(value.data(), other.data());
          else
            EXPECT_EQ(value, other);
        },
        actual.value);
  };
  const auto& fields = *object.definition->fields();
  EXPECT_FALSE(object.getField(fields.size()).stored);
  for (uint32_t i = 0; i < fields.size(); ++i) {
    const auto* field = fields.Get(i);
    if (field->type()->base_type() == reflection::UType
        || field->type()->element() == reflection::UType)
      continue;
    const auto path = prefix + field->name()->str();
    const auto read = object.getField(i);
    const auto* value = &read;
    same(*value, path);
    const auto named = object.get(field->name()->string_view());
    ASSERT_TRUE(named);
    same(*named, path);
    const auto selector = [](const ReadResult& result) {
      return result.activeMember ? "." + result.activeMember->name()->str()
                                 : std::string();
    };
    if (const auto* child = std::get_if<Object>(&value->value))
      expectSameReads(doc, *child, path + selector(*value) + ".", reads);
    if (const auto* items = std::get_if<Sequence>(&value->value)) {
      for (uint64_t i = 0; i < items->size; ++i) {
        const auto item = items->get(i);
        const auto itemPath = path + "[" + std::to_string(i) + "]";
        same(item, itemPath);
        if (const auto* child = std::get_if<Object>(&item.value))
          expectSameReads(doc, *child, itemPath + selector(item) + ".", reads);
      }
      EXPECT_FALSE(items->get(items->size).stored);
      EXPECT_FALSE(items->get(UINT64_MAX).stored);
    }
  }
}
}  // namespace

TEST(Contents, ReadsThroughResultsMatchFullPaths) {
  flatbuffers::IDLOptions options;
  options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser parser(options);
  ASSERT_TRUE(parser.Parse(R"(
    struct Point { x:short; y:int; }
    struct Shape { points:[Point:2]; id:ubyte; }
    table Leaf { n:int = 3; text:string; }
    union Choice { Leaf, Shape, Text:string }
    table Root {
      shape:Shape; shapes:[Shape]; leaf:Leaf; leaves:[Leaf]; empty:[Leaf];
      absent:[Leaf]; u:Choice; v:Choice; us:[Choice]; none:Choice;
      maybe:int = null; ratio:float = 0.5; flags:[bool]; names:[string];
      wide:[ulong] (vector64); far:string (offset64); child:Root;
    }
    root_type Root;
  )")) << parser.error_;
  ASSERT_TRUE(parser.Parse(R"({
    shape:{points:[{x:1,y:2},{x:3,y:4}],id:5},
    shapes:[{points:[{x:6,y:7},{x:8,y:9}],id:10}],
    leaf:{}, leaves:[{n:1},{text:"a"}], empty:[],
    u_type:"Shape", u:{points:[{x:1,y:1},{x:2,y:2}],id:3},
    v_type:"Text", v:"hi",
    us_type:["Leaf","Shape","Text"],
    us:[{n:9},{points:[{x:1,y:1},{x:2,y:2}],id:4},"last"],
    flags:[true,false], names:["x",""], wide:[1,18446744073709551615],
    far:"away", child:{leaf:{text:"deep"}, leaves:[]}
  })"))
      << parser.error_;
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto doc = DocumentView::fromBytes(schema, input);
  ASSERT_TRUE(doc);
  EXPECT_EQ(doc->root().definition, schema.root_table());
  EXPECT_EQ(&doc->root().schema(), &schema);
  int reads = 0;
  expectSameReads(*doc, doc->root(), "", reads);
  EXPECT_GT(reads, 100);

  // Paths can start at any object, including one inside a union.
  const auto shape = doc->get("u");
  ASSERT_TRUE(shape);
  const auto y = std::get<Object>(shape->value).get("points[1].y");
  ASSERT_TRUE(y);
  EXPECT_EQ(std::get<int64_t>(y->value), 2);
  const auto root = doc->root();
  EXPECT_EQ(root.get("us[0].Shape")->activeMember->name()->str(), "Leaf");
  EXPECT_EQ(root.get("child.leaf.missing").error().path, "child.leaf.missing");
  EXPECT_EQ(root.get("leaf text").error().code, ErrorCode::InvalidPath);
  EXPECT_EQ(root.get("").error().code, ErrorCode::InvalidPath);

  // An empty object or vector is stored. A missing one is not.
  EXPECT_TRUE(std::holds_alternative<Object>(root.get("leaf")->value));
  EXPECT_EQ(std::get<Sequence>(root.get("empty")->value).size, 0U);
  EXPECT_TRUE(
      std::holds_alternative<std::monostate>(root.get("absent")->value));

  // Paths cannot name a discriminator, but visiting every field reaches it.
  const auto& fields = *schema.root_table()->fields();
  for (uint32_t i = 0; i < fields.size(); ++i) {
    const auto name = fields.Get(i)->name()->string_view();
    const auto value = root.getField(i);
    if (name == "u_type") {
      EXPECT_TRUE(value.stored);
      EXPECT_EQ(std::get<uint64_t>(value.value), 2U);
    } else if (name == "us_type") {
      const auto& tags = std::get<Sequence>(value.value);
      ASSERT_EQ(tags.size, 3U);
      for (uint64_t tag = 0; tag < tags.size; ++tag)
        EXPECT_EQ(std::get<uint64_t>(tags.get(tag).value), tag + 1);
    }
  }
  const auto leaves = std::get<Sequence>(root.get("empty")->value);
  EXPECT_EQ(leaves.type().element(), reflection::Obj);
  EXPECT_EQ(schema.objects()->Get(leaves.type().index())->name()->str(),
            "Leaf");
}

TEST(Contents, RefusesAUnionVectorStoredWithoutDiscriminators) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("table A {} union U { A } table Root { us:[U]; } "
                   "root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder builder;
  const auto items =
      builder.CreateVector(std::vector<flatbuffers::Offset<void>>{});
  const auto start = builder.StartTable();
  builder.AddOffset(schema.root_table()->fields()->LookupByKey("us")->offset(),
                    items);
  builder.Finish(
      flatbuffers::Offset<flatbuffers::Table>(builder.EndTable(start)));
  const auto doc = DocumentView::fromBytes(
      schema, {builder.GetBufferPointer(), builder.GetSize()});
  ASSERT_FALSE(doc);
  EXPECT_EQ(doc.error().code, ErrorCode::InvalidSource);
}

TEST(Contents, CopiesATableIntoItsOwnBuffer) {
  constexpr auto kTypes =
      "struct P { x:int; } table Leaf { n:int = 3; text:string; "
      "wide:[ulong]; } table Root { leaf:Leaf; p:P; leaves:[Leaf]; "
      "child:Root; } ";
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(
      (std::string(kTypes) + "root_type Root; file_identifier \"ROOT\";")
          .c_str()));
  ASSERT_TRUE(
      parser.Parse(R"({leaf:{text:"hi",wide:[1,2]},p:{x:1},child:{p:{x:2}}})"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  // The same types with Leaf as the root, to verify and read the copy.
  flatbuffers::Parser leafParser;
  ASSERT_TRUE(
      leafParser.Parse((std::string(kTypes) + "root_type Leaf;").c_str()));
  leafParser.Serialize();
  const auto& leafSchema =
      *reflection::GetSchema(leafParser.builder_.GetBufferPointer());

  const auto doc = DocumentView::fromBytes(schema, input);
  ASSERT_TRUE(doc);
  const auto leaf = std::get<Object>(doc->get("leaf")->value);
  const auto copy = copyBuffer(leaf);
  ASSERT_TRUE(copy) << toString(copy.error());
  const auto view = DocumentView::fromBytes(leafSchema, *copy);
  ASSERT_TRUE(view);
  EXPECT_FALSE(view->get("n")->stored);
  EXPECT_EQ(std::get<std::string_view>(view->get("text")->value), "hi");
  EXPECT_EQ(std::get<uint64_t>(view->get("wide[1]")->value), 2U);
  EXPECT_FALSE(flatbuffers::BufferHasIdentifier(copy->data(), "ROOT"));

  // The copy is a payload for the same type elsewhere.
  const auto request = insert(schema, "leaves[0]", Value::table(*copy));
  ASSERT_TRUE(request) << toString(request.error());
  const auto edited = edit(*doc, request->view());
  ASSERT_TRUE(edited) << toString(edited.error());
  EXPECT_EQ(
      std::get<std::string_view>(get(schema, *edited, "leaves[0].text")->value),
      "hi");

  const auto child = copyBuffer(std::get<Object>(doc->get("child")->value));
  ASSERT_TRUE(child);
  EXPECT_TRUE(flatbuffers::BufferHasIdentifier(child->data(), "ROOT"));
  EXPECT_EQ(std::get<int64_t>(get(schema, *child, "p.x")->value), 2);
  EXPECT_EQ(copyBuffer(doc->root()).value(), copyBuffer(*doc).value());

  const auto point = std::get<Object>(doc->get("p")->value);
  EXPECT_EQ(copyBuffer(point).error().code, ErrorCode::InvalidArgument);
  CopyOptions limited;
  limited.limits.maxOutputBytes = 16;
  EXPECT_EQ(copyBuffer(leaf, limited).error().code, ErrorCode::ResourceLimit);
}

TEST(ApplicationDiagnostics, PreservesFailurePrecedenceAndNestedLocations) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    table Child { name:string (required); nums:[int]; }
    union Choice { Child }
    table Root { x:int; y:int; child:Child; choice:Choice; }
    root_type Root;
  )"));
  ASSERT_TRUE(parser.Parse("{}"));
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto check = [&](std::string_view text, ErrorCode code,
                         std::vector<size_t> indices, std::string_view path,
                         EditOptions options = {}) {
    SCOPED_TRACE(text);
    auto request = parse(schema, text);
    ASSERT_TRUE(request);
    auto replay = RequestView::fromBytes(request->bytes());
    ASSERT_TRUE(replay);
    flatbuffers::FlatBufferBuilder builder;
    auto result = editInto(builder, schema, input, *replay, options);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, code);
    EXPECT_EQ(result.error().path, path);
    EXPECT_EQ(result.error().operations, indices);
    EXPECT_EQ(builder.GetSize(), 0U);
    auto direct = edit(schema, input, text, options);
    ASSERT_FALSE(direct);
    EXPECT_EQ(direct.error().code, code);
    EXPECT_EQ(direct.error().path, path);
    EXPECT_EQ(direct.error().operations, indices);
  };
  check("patch {put x 1; patch child {delete nums[2]}; delete y}",
        ErrorCode::NotStored, {1, 0}, "nums[2]");
  check("patch {delete x; patch child {put nums[1] 7}}", ErrorCode::Refused,
        {1, 0}, "nums[1]");
  check("delete choice.Child.nums[3]", ErrorCode::NotStored, {},
        "choice.Child.nums[3]");
  EditOptions options;
  options.limits.maxVectorBytes = 4;
  check("patch {put x 1; patch child {put name \"ok\"; put nums[2] 5}}",
        ErrorCode::ResourceLimit, {1, 1}, "nums[2]", options);

  // The envelope verifies, but the second batched scalar has a malformed
  // FlexBuffers payload. Verify that the fast path locates that write.
  auto request = parse(schema, "patch {put x 1;put y 2}");
  ASSERT_TRUE(request);
  auto bytes = std::move(*request).release();
  const auto* patch = wire::GetRequest(bytes.data())->operation_as_Patch();
  const auto* payload =
      static_cast<const wire::Put*>(patch->updates()->Get(1))->payload();
  bytes[static_cast<size_t>(payload->data() - bytes.data()) + payload->size()
        - 1] = 0;
  auto replay = RequestView::fromBytes(bytes);
  ASSERT_TRUE(replay);
  auto result = edit(schema, input, *replay);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code, ErrorCode::InvalidValue);
  EXPECT_FALSE(result.error().position);
  EXPECT_EQ(
      toString(result.error()),
      "InvalidValue: malformed FlexBuffers put payload (y) in operation[1]");
  EXPECT_EQ(result.error().path, "y");
  EXPECT_EQ(result.error().operations, std::vector<size_t>{1});
  static_assert(toString(ErrorCode::NotStored) == "NotStored");
  static_assert(toString(ApplyOutcome::Refused) == "Refused");
}

namespace {
// Root holds `a` and two structs of `count` ints. It takes 8 * count + 8
// bytes inline, so 8190 is the largest count that fits both.
struct WideTable {
  flatbuffers::Parser parser;
  ByteBuffer input;
  std::string big;

  explicit WideTable(int count) {
    const auto text = "struct Big { v:[int:" + std::to_string(count)
                      + "]; } table Root { a:int; b:Big; c:Big; d:Root; "
                        "ds:[Root]; } root_type Root;";
    EXPECT_TRUE(parser.Parse(text.c_str()));
    parser.Serialize();
    const std::vector<uint8_t> zeros(size_t(count) * 4);
    flatbuffers::FlatBufferBuilder b;
    const auto start = b.StartTable();
    b.AddElement<int32_t>(4, 42);
    b.PushBytes(zeros.data(), zeros.size());
    b.TrackField(6, b.GetSize());
    b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
    input.assign(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
    big = "{v:[456";
    for (int i = 1; i < count; ++i) big += ",456";
    big += "]}";
  }
  const reflection::Schema& schema() const {
    return *reflection::GetSchema(parser.builder_.GetBufferPointer());
  }
  int64_t read(std::span<const uint8_t> bytes, const char* path) const {
    return std::get<int64_t>(
        get(*resolvePath(schema(), path), bytes).value().value);
  }
};
constexpr std::string_view kWide = "table Root exceeds 64 KiB of inline fields";
}  // namespace

TEST(TableSize, RefusesFieldsPastTheVtableRange) {
  for (int count : {8190, 8191, 8192}) {
    SCOPED_TRACE(count);
    const WideTable wide(count);
    for (const auto& limits : {Limits{}, Limits::external()}) {
      auto result = edit(wide.schema(), wide.input, "put c " + wide.big,
                         {.limits = limits});
      if (count == 8190) {
        ASSERT_TRUE(result) << toString(result.error());
        EXPECT_EQ(wide.read(*result, "a"), 42);
        EXPECT_EQ(wide.read(*result, "b.v[0]"), 0);
        EXPECT_EQ(wide.read(*result, "c.v[8189]"), 456);
        EXPECT_TRUE(copyBuffer(wide.schema(), *result));
        continue;
      }
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
      EXPECT_EQ(result.error().message, kWide);
      EXPECT_EQ(result.error().path, "c");
    }
  }
}

TEST(TableSize, PatchesNameTheOperationThatOverflows) {
  const WideTable wide(8192);
  for (const auto& [text, operation] :
       {std::pair{"patch {put a 7; put c " + wide.big + "; delete b}", 1},
        std::pair{"patch {put a 7; put a 8; put c " + wide.big + "}", 2}}) {
    auto result = edit(wide.schema(), wide.input, text);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(result.error().operations,
              std::vector<size_t>{static_cast<size_t>(operation)});
    EXPECT_EQ(result.error().path, "c");
  }
  // Each step has to fit, so make room first.
  auto swapped = edit(wide.schema(), wide.input,
                      "patch {delete b; put c " + wide.big + "}");
  ASSERT_TRUE(swapped) << toString(swapped.error());
  EXPECT_EQ(wide.read(*swapped, "a"), 42);
  EXPECT_EQ(wide.read(*swapped, "c.v[0]"), 456);
}

TEST(TableSize, RefusesOversizedTableJson) {
  const WideTable wide(8192);
  const auto table = "{a:42,b:" + wide.big + ",c:" + wide.big + "}";
  for (const auto& text :
       {"put d " + table, "put ds [{a:1}," + table + "]",
        "put d {d:" + table + "}", "patch {put a 1; put d " + table + "}"}) {
    auto request = parse(wide.schema(), text);
    ASSERT_FALSE(request);
    EXPECT_EQ(request.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(request.error().message, kWide);
  }
  EXPECT_TRUE(parse(wide.schema(), "put d {a:42,b:" + wide.big + "}"));
  // A later, unrelated failure keeps its own diagnostic.
  auto other = parse(wide.schema(), "put d {a:\"x\"}");
  ASSERT_FALSE(other);
  EXPECT_EQ(other.error().code, ErrorCode::InvalidValue);
}

TEST(TableSize, FailuresLeaveBuildersUsable) {
  const WideTable wide(8192);
  auto request = parse(wide.schema(), "put c " + wide.big);
  ASSERT_TRUE(request);
  flatbuffers::FlatBufferBuilder builder;
  builder.CreateString("existing");
  const auto size = builder.GetSize();
  const auto* source =
      flatbuffers::GetRoot<flatbuffers::Table>(wide.input.data());
  const auto applied =
      tryApplyRequest(builder, wide.schema(), *source, request->view());
  EXPECT_EQ(applied.outcome, ApplyOutcome::Refused);
  EXPECT_TRUE(applied.root.IsNull());
  EXPECT_EQ(builder.GetSize(), size);
  builder.CreateString("more");

  flatbuffers::FlatBufferBuilder destination;
  EXPECT_FALSE(
      editInto(destination, wide.schema(), wide.input, request->view()));
  destination.CreateString("reused");
  EXPECT_GT(destination.GetSize(), 0u);
}

TEST(TableSize, RefusesCopiesWhosePaddingOutgrowsTheTable) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(
      parser.Parse("struct Big { v:[long:4094]; } table Root { a:ubyte; b:Big; "
                   "c:ubyte; d:Big; e:ubyte; f:long; g:ubyte; h:long; } "
                   "root_type Root;"));
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  // Grouped by alignment the table takes 65528 bytes. A copy writes fields
  // by name, which pads every other one.
  const std::vector<uint8_t> big(4094 * 8);
  flatbuffers::FlatBufferBuilder b;
  const auto start = b.StartTable();
  for (flatbuffers::voffset_t field : {6, 10}) {
    b.PushBytes(big.data(), big.size());
    b.TrackField(field, b.GetSize());
  }
  for (flatbuffers::voffset_t field : {14, 18}) b.AddElement<int64_t>(field, 1);
  for (flatbuffers::voffset_t field : {4, 8, 12, 16})
    b.AddElement<uint8_t>(field, 1);
  b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
  const ByteBuffer input(b.GetBufferPointer(),
                         b.GetBufferPointer() + b.GetSize());
  ASSERT_TRUE(verifyBuffer(schema, input));

  auto copy = copyBuffer(schema, input);
  ASSERT_FALSE(copy);
  EXPECT_EQ(copy.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(copy.error().message, kWide);
  flatbuffers::FlatBufferBuilder builder;
  EXPECT_TRUE(tryCopyTable(builder, schema, input).IsNull());
  EXPECT_EQ(builder.GetSize(), 0u);
}

namespace {
struct ParsedSchema {
  flatbuffers::Parser parser;
  explicit ParsedSchema(const std::string& text) {
    EXPECT_TRUE(parser.Parse(text.c_str())) << parser.error_;
    // Keep attributes such as original_order in the binary schema.
    parser.opts.binary_schema_builtins = true;
    parser.Serialize();
  }
  const reflection::Schema& schema() const {
    return *reflection::GetSchema(parser.builder_.GetBufferPointer());
  }
};

ByteBuffer emptyRoot() {
  flatbuffers::FlatBufferBuilder b;
  b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(b.StartTable())));
  return {b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize()};
}
}  // namespace

TEST(TableSize, JsonAcceptsScalarTablesUpToTheLimit) {
  // 8188 longs take 65508 bytes with the vtable offset, near the most fields
  // that a 16-bit vtable size allows.
  for (int count : {4400, 8188, 8191}) {
    SCOPED_TRACE(count);
    std::string fields, values;
    for (int i = 0; i < count; ++i) {
      const auto name = "f" + std::to_string(i);
      fields += name + ":long;";
      values += (i ? "," : "") + name + ":1";
    }
    const ParsedSchema parsed("table C { " + fields
                              + " } table Root { c:C; } root_type Root;");
    auto request = parse(parsed.schema(), "put c {" + values + "}");
    if (count == 8191) {
      ASSERT_FALSE(request);
      EXPECT_EQ(request.error().code, ErrorCode::ResourceLimit);
      EXPECT_EQ(request.error().message,
                "table C exceeds 64 KiB of inline fields");
      continue;
    }
    ASSERT_TRUE(request) << toString(request.error());
    EXPECT_TRUE(describe(parsed.schema(), request->view()));
    const auto source = emptyRoot();
    auto result = edit(parsed.schema(), source, request->view());
    ASSERT_TRUE(result) << toString(result.error());
    const auto last = "c.f" + std::to_string(count - 1);
    auto value = get(*resolvePath(parsed.schema(), last), *result);
    ASSERT_TRUE(value);
    EXPECT_EQ(std::get<int64_t>(value->value), 1);
  }
}

TEST(TableSize, JsonBoundsMixedAndOriginalOrder) {
  for (std::string attribute : {"", " (original_order)"}) {
    for (int count : {4080, 4092, 4093, 4094, 4095, 4096}) {
      SCOPED_TRACE(attribute + std::to_string(count));
      const ParsedSchema parsed(
          "struct Big { v:[long:" + std::to_string(count)
          + "]; } struct Odd { a:ubyte; b:ubyte; c:ubyte; } table W" + attribute
          + " { a:ubyte; b:Big; c:Odd; d:Big; e:short; f:string; g:long; } "
            "table Root { w:W; } root_type Root;");
      std::string big = "{v:[1";
      for (int i = 1; i < count; ++i) big += ",1";
      big += "]}";
      auto request =
          parse(parsed.schema(), "put w {a:42,b:" + big + ",c:{a:1,b:2,c:3},d:"
                                     + big + ",e:43,f:\"x\",g:44}");
      const auto* attributes =
          parsed.schema().objects()->LookupByKey("W")->attributes();
      EXPECT_EQ(attributes && attributes->LookupByKey("original_order"),
                !attribute.empty());
      // Both bounds leave a few dozen bytes for padding.
      EXPECT_EQ(request.has_value(), count <= 4092);
      if (!request) {
        EXPECT_EQ(request.error().code, ErrorCode::ResourceLimit);
        continue;
      }
      const auto source = emptyRoot();
      auto result = edit(parsed.schema(), source, request->view());
      ASSERT_TRUE(result) << toString(result.error());
      for (auto [path, expected] :
           {std::pair{"w.a", 42}, {"w.e", 43}, {"w.g", 44}}) {
        auto value = get(*resolvePath(parsed.schema(), path), *result);
        ASSERT_TRUE(value);
        const auto* stored = std::get_if<int64_t>(&value->value);
        EXPECT_EQ(stored
                      ? *stored
                      : static_cast<int64_t>(std::get<uint64_t>(value->value)),
                  expected);
      }
    }
  }
}

TEST(TableSize, UnusedWideTablesKeepPatchShortcuts) {
  const ParsedSchema parsed(
      "struct Big { v:[int:8192]; } table Unused { a:Big; b:Big; } "
      "table Root { xs:[int]; u:Unused; } root_type Root;");
  std::string text = "put xs [1";
  for (int i = 1; i < 20000; ++i) text += ",1";
  const auto empty = emptyRoot();
  auto source = edit(parsed.schema(), empty, text + "]");
  ASSERT_TRUE(source);
  // One 80 KB document fits this budget, but not one per delete as well.
  EditOptions options;
  options.limits.maxBuilderBytes = 260 * 1024;
  auto result =
      edit(parsed.schema(), *source,
           "patch {delete xs[5]; delete xs[5]; delete xs[5]}", options);
  EXPECT_TRUE(result) << toString(result.error());
}

TEST(TableSize, LowLevelCallsLeaveAnyBuilderUnchanged) {
  // Sweep the table across the limit from every starting alignment. The
  // unused fields let the schema overflow, so every size gets a trial build.
  size_t fitted = 0, refused = 0, onlyChecked = 0;
  for (int count = 32696; count <= 32760; count += 8) {
    const ParsedSchema parsed(
        "struct A { v:[ubyte:32760]; } struct B (force_align: 16) { v:[ubyte:"
        + std::to_string(count)
        + "]; } table Root { a:ubyte; b:B; c:A; d:long; e:long; "
"f:long; } root_type Root;");
    const auto& schema = parsed.schema();
    const auto empty = emptyRoot();
    auto source =
        edit(schema, empty, "patch {put a 42; put d 7; put b {v:[1]}}");
    ASSERT_TRUE(source) << toString(source.error());
    auto request = parse(schema, "put c {v:[9]}");
    ASSERT_TRUE(request);
    const auto checked = edit(schema, *source, request->view());
    for (size_t prefix = 0; prefix < 32; ++prefix) {
      flatbuffers::FlatBufferBuilder builder;
      const std::vector<uint8_t> bytes(prefix, 1);
      if (prefix) builder.PushBytes(bytes.data(), bytes.size());
      const auto size = builder.GetSize();
      const auto applied = tryApplyRequest(
          builder, schema,
          *flatbuffers::GetRoot<flatbuffers::Table>(source->data()),
          request->view());
      if (applied.outcome == ApplyOutcome::Applied) {
        ++fitted;
        EXPECT_TRUE(checked);
        finishBuffer(builder, schema, applied.root);
        const ByteBuffer built(builder.GetBufferPointer(),
                               builder.GetBufferPointer() + builder.GetSize());
        auto value = get(*resolvePath(schema, "a"), built);
        ASSERT_TRUE(value) << toString(value.error());
        EXPECT_EQ(std::get<uint64_t>(value->value), 42u);
      } else {
        ++refused;
        onlyChecked += checked.has_value();
        EXPECT_EQ(applied.outcome, ApplyOutcome::Refused);
        EXPECT_EQ(builder.GetSize(), size);
        builder.CreateString("usable");
      }
    }
  }
  // Some tables fit the checked edit but not the low-level margin.
  EXPECT_GT(fitted, 0u);
  EXPECT_GT(refused, onlyChecked);
  EXPECT_GT(onlyChecked, 0u);
}

TEST(TableSize, FinalCopyFailuresNameTheLastOperation) {
  // An edit writes the union tag beside its value. A copy writes it by name,
  // after `u_a`, which adds padding.
  const ParsedSchema parsed(
      "struct B1 { v:[long:4094]; } struct B2 { v:[long:4095]; } "
      "table Z { q:int; } union U { Z } "
      "table Root { a:B1; b:B2; u:U; u_a:long; } root_type Root;");
  const auto& schema = parsed.schema();
  const std::vector<uint8_t> bytes(4095 * 8);
  const auto offset = [&](const char* name) {
    return schema.root_table()->fields()->LookupByKey(name)->offset();
  };
  flatbuffers::FlatBufferBuilder b;
  const flatbuffers::Offset<flatbuffers::Table> member(
      b.EndTable(b.StartTable()));
  const auto start = b.StartTable();
  for (auto [name, size] : {std::pair{"a", 4094}, {"b", 4095}}) {
    b.Align(8);
    b.PushBytes(bytes.data(), size_t(size) * 8);
    b.TrackField(offset(name), b.GetSize());
  }
  b.AddElement<int64_t>(offset("u_a"), 1);
  b.AddOffset(offset("u"), member);
  b.AddElement<uint8_t>(offset("u_type"), 1);
  b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
  const ByteBuffer input(b.GetBufferPointer(),
                         b.GetBufferPointer() + b.GetSize());
  ASSERT_TRUE(verifyBuffer(schema, input));
  EXPECT_TRUE(edit(schema, input, "put u_a 5"));
  auto patched = edit(schema, input, "patch {put u_a 4; put u_a 5}");
  ASSERT_FALSE(patched);
  EXPECT_EQ(patched.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(patched.error().message, kWide);
  EXPECT_FALSE(patched.error().operations.empty());
  EXPECT_EQ(patched.error().path, "u_a");
  // Locating the failure must not run out of storage the first attempt used.
  size_t tableErrors = 0;
  for (size_t cap = 160'000; cap <= 260'000; cap += 5'000) {
    EditOptions options;
    options.limits.maxBuilderBytes = cap;
    const auto view = DocumentView::fromBytes(schema, input);
    const auto request = parse(schema, "patch {put u_a 4; put u_a 5}");
    ASSERT_TRUE(view && request);
    const auto ordered = fbrequest::detail::editWithMode(
        *view, request->view(), options,
        fbrequest::detail::PatchMode::Sequential);
    const auto capped = edit(*view, request->view(), options);
    ASSERT_FALSE(ordered);
    ASSERT_FALSE(capped);
    if (ordered.error().message == kWide) {
      ++tableErrors;
      EXPECT_EQ(capped.error().message, kWide) << cap;
    }
  }
  EXPECT_GT(tableErrors, 0u);
}

TEST(TableSize, RefusesWideTablesInsideUnions) {
  const ParsedSchema parsed(
      "struct Big { v:[int:8192]; } table W { a:int; b:Big; c:Big; } "
      "union U { W } table Root { n:int; u:U; us:[U]; } root_type Root;");
  const auto& schema = parsed.schema();
  const auto empty = emptyRoot();
  for (const std::string member : {"u.W", "us[0].W"}) {
    SCOPED_TRACE(member);
    auto source =
        edit(schema, empty,
             "patch {put " + member + ".a 42; put " + member + ".b.v[0] 1}");
    ASSERT_TRUE(source) << toString(source.error());
    const auto text = "put " + member + ".c.v[0] 2";
    auto result = edit(schema, *source, text);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
    EXPECT_EQ(result.error().message,
              "table W exceeds 64 KiB of inline fields");
    EXPECT_EQ(result.error().path, member + ".c.v[0]");
    auto swapped =
        edit(schema, *source, "patch {delete " + member + ".b; " + text + "}");
    ASSERT_TRUE(swapped) << toString(swapped.error());
    auto value = get(*resolvePath(schema, member + ".a"), *swapped);
    ASSERT_TRUE(value);
    EXPECT_EQ(std::get<int64_t>(value->value), 42);
  }
}

// FlatBuffers' JSON parser misreads a vector64 of structs and misplaces
// elements after a 64-bit length. Table values are parsed around both.
TEST(TableValues, WriteVectorsWithWideLengths) {
  const std::string enums[] = {
      // Too few enums to cover the index of Pair, and more than enough.
      "enum Color:byte { Red, Green = 4 }",
      "enum A:byte { A } enum B:byte { B } enum C:byte { C } enum D:byte { D }"
      " enum E:byte { E } enum F:byte { F }"
      " enum Color:byte { Red, Green = 4 }"};
  for (const auto& declared : enums) {
    SCOPED_TRACE(declared);
    flatbuffers::IDLOptions options;
    options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
    flatbuffers::Parser parser(options);
    ASSERT_TRUE(parser.Parse((declared + R"(
      struct Byte { a:ubyte; }
      struct Pair { x:short; y:int; }
      struct Three { color:Color; a:ubyte; b:ubyte; }
      struct Block (force_align:16) { v:int; }
      table Leaf { n:int = 3; color:Color = Green; }
      union Choice { Leaf, Pair }
      table Item {
        bytes:[ubyte] (vector64); shorts:[ushort] (vector64);
        longs:[ulong] (vector64); flags:[bool] (vector64);
        floats:[float] (vector64); lined:[ubyte] (vector64, force_align:16);
        single:[Byte] (vector64); pairs:[Pair] (vector64);
        threes:[Three] (vector64); blocks:[Block] (vector64);
        text:string; leaf:Leaf; color:Color = Green; u:Choice;
      }
      table Root { item:Item; items:[Item]; leaf:Leaf; color:Color; }
      root_type Root;
    )")
                                 .c_str()))
        << parser.error_;
    parser.Serialize();
    const auto& schema =
        *reflection::GetSchema(parser.builder_.GetBufferPointer());
    ByteBuffer empty;
    {
      flatbuffers::FlatBufferBuilder builder;
      const auto start = builder.StartTable();
      builder.Finish(
          flatbuffers::Offset<flatbuffers::Table>(builder.EndTable(start)));
      empty.assign(builder.GetBufferPointer(),
                   builder.GetBufferPointer() + builder.GetSize());
    }
    const auto joined = [](std::initializer_list<std::string_view> parts) {
      std::string out;
      for (const auto part : parts) out += part;
      return out;
    };
    // A list of elements, numbered from 1 in place of each '#'.
    const auto list = [](int size, std::string_view element) {
      std::string out = "[";
      for (int n = 1; n <= size; ++n) {
        if (n > 1) out += ',';
        for (const char c : element) {
          if (c == '#')
            out += std::to_string(n);
          else
            out += c;
        }
      }
      return out + "]";
    };
    // Write a value, read it back, and format it.
    const auto expectKept = [&](const std::string& path,
                                const std::string& value) {
      const auto line = joined({"put ", path, " ", value});
      SCOPED_TRACE(line);
      const auto request = parse(schema, line);
      ASSERT_TRUE(request) << toString(request.error());
      const auto edited = edit(schema, empty, request->view());
      ASSERT_TRUE(edited) << toString(edited.error());
      EXPECT_TRUE(verifyBuffer(schema, *edited));
      const auto result = get(*resolvePath(schema, path), *edited);
      ASSERT_TRUE(result);
      cli::ReadJson json(1 << 20);
      ASSERT_TRUE(json.append(*result, resolvePath(schema, path)->type()));
      EXPECT_EQ(json.text(), value);
      const auto text = describe(schema, request->view());
      ASSERT_TRUE(text) << toString(text.error());
      const auto again = parse(schema, text->format());
      ASSERT_TRUE(again) << toString(again.error()) << text->format();
      const auto replayed = edit(schema, empty, again->view());
      ASSERT_TRUE(replayed) << toString(replayed.error());
      const auto rest = diff(schema, *edited, *replayed);
      ASSERT_TRUE(rest) << toString(rest.error());
      EXPECT_EQ(describe(schema, rest->view())->format(), "patch {}");
    };

    expectKept("leaf", R"({"n":1,"color":4})");
    expectKept("item", R"({"text":"a","leaf":{"n":2,"color":0},"color":0,)"
                       R"("u_type":"Pair","u":{"x":1,"y":2}})");
    for (int size = 0; size <= 17; ++size)
      for (const auto* field : {"bytes", "shorts", "longs", "lined"})
        expectKept("item", joined({"{\"", field, "\":", list(size, "#"),
                                   ",\"text\":\"b\"}"}));
    expectKept("item", R"({"flags":[true,false,true]})");
    expectKept("item", R"({"floats":[0.5,-1.5,2.5]})");
    for (int size = 0; size <= 9; ++size) {
      const auto pairs = list(size, R"({"x":#,"y":-#})");
      const auto threes = list(size, R"({"color":4,"a":#,"b":9})");
      expectKept("item",
                 joined({"{\"single\":", list(size, R"({"a":#})"), "}"}));
      expectKept("item", joined({"{\"pairs\":", pairs, "}"}));
      expectKept("item",
                 joined({"{\"blocks\":", list(size, R"({"v":#})"), "}"}));
      expectKept("items", joined({R"([{"text":"c"},{"bytes":[1],"pairs":)",
                                  pairs, ",\"threes\":", threes, "}]"}));
    }
    // Names still resolve to the right enum.
    EXPECT_TRUE(
        parse(schema, "put item {color:Red,threes:[{color:Green,a:1,b:2}]}"));
    EXPECT_FALSE(parse(schema, "put item {color:Blue}"));
    EXPECT_FALSE(parse(schema, "put item {pairs:[{z:1}]}"));
    EXPECT_FALSE(parse(schema, "put item {pairs:[1]}"));
  }
}

// Table values resolve type references in a schema with a vector64 of structs.
// These references pass the checks in SchemaBuffer.
TEST(TableValues, CheckTypeReferences) {
  flatbuffers::Parser parser;
  ASSERT_TRUE(parser.Parse(R"(
    enum A0:byte { A } enum Color:byte { Red, Green = 4 }
    struct First { a:int; } struct Pair { x:short; y:int; }
    struct Zed { x:short; }
    table Leaf { n:int = 3; }
    table Root {
      leaf:Leaf; ratio:float; color:Color; zeds:[Zed] (vector64); child:Root;
    }
    root_type Root;
  )")) << parser.error_;
  const auto serialized = [&] {
    parser.Serialize();
    return ByteBuffer(
        parser.builder_.GetBufferPointer(),
        parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  };
  const auto accepts = [](const ByteBuffer& bytes, const char* text) {
    const auto schema = SchemaBuffer::fromBytes(bytes);
    EXPECT_TRUE(schema) << toString(schema.error());
    return schema && parse(schema->schema(), text).has_value();
  };
  constexpr auto kLeaf = "put leaf {n:1}";
  constexpr auto kColor = "put child {color:Green}";
  const auto original = serialized();
  EXPECT_TRUE(accepts(original, kLeaf));
  EXPECT_TRUE(accepts(original, kColor));

  // A name that a placeholder could have.
  auto bytes = original;
  const auto* name =
      reflection::GetSchema(bytes.data())->enums()->Get(0)->name();
  ASSERT_EQ(name->string_view(), "A0");
  *const_cast<char*>(name->c_str()) = '#';
  EXPECT_FALSE(accepts(bytes, kLeaf));

  // An element type means nothing on a scalar. Its index is still an enum's.
  auto& fields = parser.structs_.Lookup("Root")->fields;
  auto& color = fields.Lookup("color")->value.type;
  color.element = flatbuffers::BASE_TYPE_STRUCT;
  EXPECT_TRUE(accepts(serialized(), kColor));
  color.element = flatbuffers::BASE_TYPE_NONE;

  // An index past the enums, but within the placeholders that Zed's needs.
  fields.Lookup("ratio")->value.type.enum_def = parser.enums_.vec[0];
  bytes = serialized();
  const auto* type = reflection::GetSchema(bytes.data())
                         ->root_table()
                         ->fields()
                         ->LookupByKey("ratio")
                         ->type();
  ASSERT_TRUE(
      reinterpret_cast<flatbuffers::Table*>(const_cast<reflection::Type*>(type))
          ->SetField<int32_t>(reflection::Type::VT_INDEX, 3, -1));
  EXPECT_FALSE(accepts(bytes, kLeaf));
}
