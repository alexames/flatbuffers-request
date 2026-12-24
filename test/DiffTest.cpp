#include <algorithm>
#include <bit>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../tools/ReadJson.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"

namespace fbrequest {
namespace {
constexpr auto kSchema = R"(
  enum Color:ubyte { Red, Green = 4 }
  struct Point { x:short; y:int; }
  struct Shape { at:Point; ids:[ubyte:3]; }
  struct Polygon { points:[Point:2]; id:int; }
  table Leaf { n:int = 3; text:string; }
  table Keyed { id:int (key); value:string; }
  table Strict { name:string (required); note:string; }
  table Named { name:string (key); n:int; }
  struct Tag { hash:[ubyte:2] (key); n:int; }
  union Choice { Leaf, Shape, Text:string, Other:Leaf }
  table Root {
    n:int = 7; maybe:int = null; ok:bool; big:ulong; f:float; d:double;
    color:Color; name:string; shape:Shape; polygon:Polygon;
    leaf:Leaf; strict:Strict; u:Choice; us:[Choice];
    numbers:[int]; reals:[float]; flags:[bool]; names:[string];
    shapes:[Shape]; polygons:[Polygon]; leaves:[Leaf]; keyed:[Keyed];
    wide:[ulong] (vector64); far:string (offset64); child:Root;
    named:[Named]; tags:[Tag]; children:[Root];
  }
  root_type Root;
  file_identifier "DIFF";
)";

class DiffTest : public ::testing::Test {
 protected:
  void SetUp() override {
    parser_ = parser();
    parser_->Serialize();
    schemaBytes_.assign(
        parser_->builder_.GetBufferPointer(),
        parser_->builder_.GetBufferPointer() + parser_->builder_.GetSize());
    schema_ = reflection::GetSchema(schemaBytes_.data());
    parser_ = parser();
  }

  static std::unique_ptr<flatbuffers::Parser> parser() {
    flatbuffers::IDLOptions options;
    options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
    options.force_defaults = true;
    auto result = std::make_unique<flatbuffers::Parser>(options);
    EXPECT_TRUE(result->Parse(kSchema)) << result->error_;
    return result;
  }

  // Keep keyed vectors in the order written, which JSON parsing would sort.
  ByteBuffer unsortedDocument(const std::string& json) {
    for (auto* object : parser_->structs_.vec) object->has_key = false;
    auto bytes = document(json);
    parser_ = parser();
    return bytes;
  }

  ByteBuffer document(const std::string& json) {
    EXPECT_TRUE(parser_->Parse(json.c_str())) << parser_->error_ << json;
    return {parser_->builder_.GetBufferPointer(),
            parser_->builder_.GetBufferPointer() + parser_->builder_.GetSize()};
  }

  // Contents as text. Stored defaults and presence are both visible.
  std::string contents(const ByteBuffer& bytes) const {
    const auto doc = DocumentView::fromBytes(*schema_, bytes);
    EXPECT_TRUE(doc);
    cli::ReadJson json(1 << 26);
    EXPECT_TRUE(json.append({true, doc->root(), nullptr}, reflection::Obj));
    return json.text();
  }

  // Diff, replay from serialized bytes, and return the formatted request.
  std::string roundTrip(const std::string& a, const std::string& b) {
    SCOPED_TRACE(a + " -> " + b);
    return roundTrip(document(a), document(b));
  }

  std::string roundTrip(const ByteBuffer& before, const ByteBuffer& after) {
    const auto delta = diff(*schema_, before, after);
    EXPECT_TRUE(delta) << toString(delta.error());
    if (!delta) return {};
    const ByteBuffer saved(delta->bytes().begin(), delta->bytes().end());
    const auto loaded = RequestView::fromBytes(saved);
    EXPECT_TRUE(loaded);
    const auto edited = edit(*schema_, before, *loaded);
    EXPECT_TRUE(edited) << toString(edited.error());
    if (!edited) return {};
    EXPECT_EQ(contents(*edited), contents(after));
    const auto text = describe(*schema_, *loaded);
    return text ? text->format() : "no text";
  }

  std::unique_ptr<flatbuffers::Parser> parser_;
  std::vector<uint8_t> schemaBytes_;
  const reflection::Schema* schema_ = nullptr;
};

TEST_F(DiffTest, EqualDocumentsGiveAnEmptyPatch) {
  const std::string text =
      R"({n:1,name:"a",leaf:{},u_type:"Text",u:"x",leaves:[{n:1}]})";
  EXPECT_EQ(roundTrip("{}", "{}"), "patch {}");
  EXPECT_EQ(roundTrip(text, text), "patch {}");
}

TEST_F(DiffTest, RecordsOnlyWhatChanged) {
  EXPECT_EQ(roundTrip("{n:1,ok:true,name:\"a\"}", "{n:2,ok:true}"),
            "patch {put n 2; delete name}");
  EXPECT_EQ(roundTrip("{}", "{n:7}"), "patch {put n 7}");
  EXPECT_EQ(roundTrip("{maybe:0}", "{}"), "patch {delete maybe}");
  EXPECT_EQ(roundTrip("{child:{child:{n:1,ok:true}}}",
                      "{child:{child:{n:2,ok:true}}}"),
            "patch {put child.child.n 2}");
  EXPECT_EQ(roundTrip("{}", "{leaf:{}}"), "patch {put leaf {}}");
  EXPECT_EQ(roundTrip("{leaf:{n:1}}", "{leaf:{}}"), "patch {delete leaf.n}");
  EXPECT_EQ(roundTrip("{numbers:[1]}", "{numbers:[]}"),
            "patch {put numbers []}");
  EXPECT_EQ(roundTrip("{numbers:[1]}", "{}"), "patch {delete numbers}");
  EXPECT_EQ(roundTrip("{big:1}", "{big:18446744073709551615}"),
            "patch {put big 18446744073709551615}");
  EXPECT_EQ(roundTrip("{far:\"a\"}", "{far:\"b\"}"), "patch {put far \"b\"}");
}

TEST_F(DiffTest, WritesOnlyChangedStructMembers) {
  EXPECT_EQ(roundTrip("{shape:{at:{x:1,y:2},ids:[1,2,3]}}",
                      "{shape:{at:{x:1,y:5},ids:[1,2,3]}}"),
            "patch {put shape {\"at\":{\"y\":5}}}");
  roundTrip("{}", "{shape:{at:{x:0,y:0},ids:[0,0,0]}}");
  roundTrip("{shape:{at:{x:1,y:2},ids:[1,2,3]}}",
            "{shape:{at:{x:1,y:2},ids:[1,9,3]}}");
}

TEST_F(DiffTest, DistinguishesFloatsByBits) {
  EXPECT_EQ(roundTrip("{f:0.0}", "{f:-0.0}"), "patch {put f -0.0}");
  roundTrip("{d:nan,f:nan}", "{d:-nan,f:inf}");
  EXPECT_EQ(roundTrip("{d:nan}", "{d:nan}"), "patch {}");
  // A payload that text cannot spell.
  const auto before = document("{d:1.0}");
  constexpr auto kPayload = uint64_t{0x7ff8000000001234};
  const auto request = put(*schema_, "d", std::bit_cast<double>(kPayload));
  ASSERT_TRUE(request);
  const auto after = edit(*schema_, before, request->view());
  ASSERT_TRUE(after);
  const auto delta = diff(*schema_, before, *after);
  ASSERT_TRUE(delta);
  const auto edited = edit(*schema_, before, delta->view());
  ASSERT_TRUE(edited);
  EXPECT_EQ(std::bit_cast<uint64_t>(
                std::get<double>(get(*schema_, *edited, "d")->value)),
            kPayload);
}

TEST_F(DiffTest, SwitchesAndEditsUnionMembers) {
  EXPECT_EQ(roundTrip("{u_type:\"Leaf\",u:{n:1}}", "{u_type:\"Leaf\",u:{n:2}}"),
            "patch {put u.Leaf.n 2}");
  EXPECT_EQ(
      roundTrip("{u_type:\"Leaf\",u:{n:1}}", "{u_type:\"Other\",u:{n:1}}"),
      "patch {put u.Other {\"n\":1}}");
  EXPECT_EQ(roundTrip("{u_type:\"Text\",u:\"a\"}", "{}"), "patch {delete u}");
  EXPECT_EQ(roundTrip("{u_type:\"Text\",u:\"a\"}", "{u_type:\"Leaf\",u:{}}"),
            "patch {put u.Leaf {}}");
}

TEST_F(DiffTest, ReplacesTheNearestTableWhenNoFieldEditExists) {
  // Requests cannot write a string or struct member of a union, an array of
  // structs or a vector64. The enclosing table can still be replaced.
  EXPECT_EQ(roundTrip("{n:1,child:{n:1,u_type:\"Text\",u:\"a\"}}",
                      "{n:2,child:{n:1,u_type:\"Text\",u:\"b\"}}"),
            "patch {put n 2; put child "
            "{\"u_type\":\"Text\",\"n\":1,\"u\":\"b\"}}");
  const char* changes[][2] = {
      {"{u_type:\"Text\",u:\"a\"}", "{u_type:\"Text\",u:\"b\"}"},
      {"{}", "{u_type:\"Shape\",u:{at:{x:1,y:2},ids:[1,2,3]}}"},
      {"{polygon:{points:[{x:1,y:1},{x:2,y:2}],id:1}}",
       "{polygon:{points:[{x:1,y:1},{x:2,y:3}],id:1}}"},
      {"{wide:[1,2]}", "{wide:[1,3]}"},
      {"{}", "{polygons:[{points:[{x:1,y:1},{x:2,y:2}],id:1}]}"},
      {"{us_type:[\"Leaf\"],us:[{n:1}]}", "{us_type:[\"Text\"],us:[\"a\"]}"}};
  for (const auto& [a, b] : changes) {
    // At the root, the request replaces the whole document.
    roundTrip(a, b);
    const auto nested = roundTrip("{n:1,child:" + std::string(a) + "}",
                                  "{n:1,child:" + std::string(b) + "}");
    EXPECT_TRUE(nested.starts_with("patch {put child {")) << nested;
  }
  // A member that did not change does not force a replacement.
  EXPECT_EQ(roundTrip("{polygon:{points:[{x:1,y:1},{x:2,y:2}],id:1}}",
                      "{polygon:{points:[{x:1,y:1},{x:2,y:2}],id:2}}"),
            "patch {put polygon {\"id\":2}}");
}

TEST_F(DiffTest, EditsVectorsByElement) {
  const auto change = [&](const std::string& from, const std::string& to) {
    // Extra elements make a replacement larger than any of these edits.
    std::string rest;
    for (int i = 0; i < 100; ++i) rest += "," + std::to_string(100000 + i);
    return roundTrip("{numbers:[" + from + rest + "]}",
                     "{numbers:[" + to + rest + "]}");
  };
  EXPECT_EQ(change("1,2,3", "1,9,3"), "patch {put numbers[1] 9}");
  EXPECT_EQ(change("1,2,3", "1,3"), "patch {delete numbers[1]}");
  EXPECT_EQ(change("1,3", "1,2,3"), "patch {insert numbers[1] 2}");
  // Later indices count the earlier insertion and deletion. A move is a
  // deletion and an insertion.
  EXPECT_EQ(change("1,2,3,4,5", "9,1,3,4,6"),
            "patch {insert numbers[0] 9; delete numbers[2]; "
            "put numbers[4] 6}");
  EXPECT_EQ(change("1,2,3,4", "2,3,4,1"),
            "patch {delete numbers[0]; insert numbers[3] 1}");
  // Appending does not need insert, which older readers lack.
  const std::string many(200, 'x');
  EXPECT_EQ(roundTrip("{names:[\"" + many + "\"]}",
                      "{names:[\"" + many + "\",\"a\",\"b\"]}"),
            "patch {put names[1] \"a\"; put names[2] \"b\"}");
  // The smaller form wins.
  EXPECT_EQ(roundTrip("{numbers:[1,2]}", "{numbers:[3,4]}"),
            "patch {put numbers [3,4]}");
  EXPECT_EQ(roundTrip("{numbers:[1,2]}", "{numbers:[]}"),
            "patch {put numbers []}");
}

TEST_F(DiffTest, EditsInsideElements) {
  const std::string text(200, 'x');
  const auto leaves = [&](const std::string& n) {
    return "{leaves:[{n:1,text:\"" + text + "\"},{n:" + n + ",text:\"" + text
           + "\"}]}";
  };
  EXPECT_EQ(roundTrip(leaves("4"), leaves("5")), "patch {put leaves[1].n 5}");
  const auto shapes = [](const std::string& y) {
    std::string out = "{shapes:[";
    for (int i = 0; i < 9; ++i)
      out += "{at:{x:" + std::to_string(i) + ",y:2},ids:[1,2,3]},";
    return out + "{at:{x:9,y:" + y + "},ids:[1,2,3]}]}";
  };
  EXPECT_EQ(roundTrip(shapes("4"), shapes("5")),
            "patch {put shapes[9] {\"at\":{\"y\":5}}}");
}

TEST_F(DiffTest, MatchesKeyedElementsByKey) {
  const std::string text(100, 'x');
  const auto row = [&](int id, const std::string& value) {
    return "{id:" + std::to_string(id) + ",value:\"" + value + "\"},";
  };
  const auto table = [](const std::string& rows) {
    return "{keyed:[" + rows + "]}";
  };
  // Every value changes too, so only keys identify the elements.
  EXPECT_EQ(
      roundTrip(table(row(1, text) + row(2, "a") + row(4, "b") + row(5, text)),
                table(row(1, text) + row(3, "") + row(4, "c") + row(5, text))),
      "patch {delete keyed[1]; insert keyed[1] "
      "{\"id\":3,\"value\":\"\"}; put keyed[2].value \"c\"}");
  // Equal keys pair in order. Parsing could reorder them.
  EXPECT_EQ(roundTrip(unsortedDocument(
                          table(row(1, text) + row(1, "a") + row(1, "b"))),
                      unsortedDocument(table(row(1, text) + row(1, "c")))),
            "patch {put keyed[1].value \"c\"; delete keyed[2]}");
  // An omitted key reads as its default.
  roundTrip(table("{value:\"" + text + "\"}," + row(2, text)),
            table("{value:\"" + text + "\"}," + row(1, "a") + row(2, text)));
}

TEST_F(DiffTest, EditsUnionVectors) {
  EXPECT_EQ(roundTrip("{us_type:[\"Leaf\",\"Text\",\"Leaf\"],"
                      "us:[{n:1},\"a\",{n:2}]}",
                      "{us_type:[\"Leaf\",\"Text\",\"Other\"],"
                      "us:[{n:5},\"a\",{n:2}]}"),
            "patch {put us[0].Leaf.n 5; put us[2].Other {\"n\":2}}");
  EXPECT_EQ(roundTrip("{us_type:[\"Text\",\"Leaf\"],us:[\"a\",{n:1}]}",
                      "{us_type:[\"Other\",\"Leaf\"],us:[{n:4},{n:1}]}"),
            "patch {put us[0].Other {\"n\":4}}");
  EXPECT_EQ(roundTrip("{us_type:[\"Leaf\",\"Text\"],us:[{n:1},\"a\"]}",
                      "{us_type:[\"Text\"],us:[\"a\"]}"),
            "patch {delete us[0]}");
  EXPECT_EQ(roundTrip("{}", "{us_type:[\"Leaf\"],us:[{n:1}]}"),
            "patch {put us[0].Leaf {\"n\":1}}");
  roundTrip("{us_type:[\"Text\"],us:[\"a\"]}", "{us_type:[],us:[]}");
  roundTrip("{}", "{us_type:[],us:[]}");
}

TEST_F(DiffTest, AlignsAroundSeveralChanges) {
  const auto names = [](bool changed) {
    std::string out = changed ? "{names:[\"new\"," : "{names:[";
    for (int i = 0; i < 500; ++i)
      out += "\"" + std::string(changed && i % 25 == 10 ? "other " : "name ")
             + std::to_string(i) + "\",";
    return out + "]}";
  };
  // One insertion and twenty changes.
  const auto text = roundTrip(names(false), names(true));
  EXPECT_TRUE(
      text.starts_with("patch {insert names[0] \"new\"; "
                       "put names[11] \"other 10\"; "));
  EXPECT_EQ(std::ranges::count(text, ';'), 20);
}

TEST_F(DiffTest, MatchesKeysItCannotOrderByContent) {
  const auto tags = [&](int first) {
    std::string out = "{tags:[";
    for (int i = first; i < 60; ++i)
      out +=
          "{hash:[1," + std::to_string(i) + "],n:" + std::to_string(i) + "},";
    // The parser does not sort these keys by content.
    return unsortedDocument(out + "]}");
  };
  EXPECT_EQ(roundTrip(tags(0), tags(1)), "patch {delete tags[0]}");
  EXPECT_EQ(roundTrip(tags(1), tags(0)),
            "patch {insert tags[0] {\"hash\":[1,0],\"n\":0}}");
}

TEST_F(DiffTest, ReadsKeysThatAreMissing) {
  // A schema can be edited to leave a string key optional.
  auto bytes = schemaBytes_;
  const auto& schema = *reflection::GetSchema(bytes.data());
  const auto* key =
      schema.objects()->LookupByKey("Named")->fields()->LookupByKey("name");
  ASSERT_TRUE(const_cast<flatbuffers::Table*>(
                  reinterpret_cast<const flatbuffers::Table*>(key))
                  ->SetField<uint8_t>(reflection::Field::VT_REQUIRED, 0, 0));
  for (auto* object : parser_->structs_.vec) {
    object->has_key = false;
    for (auto* field : object->fields.vec)
      field->presence = flatbuffers::FieldDef::kDefault;
  }
  const auto a = document("{named:[{name:\"a\",n:1},{name:\"b\",n:2}]}");
  const auto b = document("{named:[{name:\"a\",n:1},{n:5}]}");
  const auto delta = diff(schema, a, b);
  ASSERT_FALSE(delta);
  EXPECT_EQ(delta.error().code, ErrorCode::Refused);
  EXPECT_EQ(delta.error().path, "named");
}

TEST_F(DiffTest, ReplacesAVectorWhenShiftsWouldBeRefused) {
  // Unsorted keys are accepted only at the path they already have. Every
  // index keeps the same keys here, but an inserted element would not.
  const auto items = [&](int first) {
    std::string out = "{name:\"" + std::string(9000, 'x') + "\",children:[";
    for (int i = first; i < first + 3; ++i)
      out += "{n:" + std::to_string(i) + ",name:\"" + std::string(90, 'y')
             + "\",keyed:[{id:2},{id:1}]},";
    return unsortedDocument(out + "]}");
  };
  const auto text = roundTrip(items(1), items(0));
  EXPECT_TRUE(text.starts_with("patch {put children [")) << text;
}

TEST_F(DiffTest, EditsMoreElementsWhenNothingSmallerFits) {
  // The vector is too long to replace within the external limits.
  const auto numbers = [&](int changed) {
    std::string out = "{numbers:[";
    for (int i = 0; i < 40000; ++i)
      out += std::to_string(i % 500 == 0 && i / 500 < changed ? 1 : 100000 + i)
             + ",";
    return document(out + "]}");
  };
  const DiffOptions external{.limits = Limits::external()};
  EXPECT_TRUE(diff(*schema_, numbers(0), numbers(60), external));
  const auto failed = diff(*schema_, numbers(0), numbers(70), external);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().code, ErrorCode::ResourceLimit);

  // Only edits can build a union vector.
  std::string types;
  std::string values;
  for (int i = 0; i < 40; ++i) {
    types += "\"Leaf\",";
    values += "{n:1},";
  }
  EXPECT_TRUE(
      roundTrip("{}", "{us_type:[" + types + "],us:[" + values + "]}")
          .starts_with("patch {put us[0].Leaf {\"n\":1}; put us[1].Leaf "));
}

TEST_F(DiffTest, LimitsEditsAcrossVectors) {
  // Tables ten levels deep, each with a vector.
  const auto rows = [](int changed) {
    std::string out;
    for (int level = 0; level < 10; ++level) {
      out += level ? ",child:{ok:true,numbers:[" : "{ok:true,numbers:[";
      for (int i = 0; i < 1000; ++i)
        out += std::to_string(i < changed ? 5000 + i : 1000 + i) + ",";
      out += "]";
    }
    return out + std::string(10, '}');
  };
  const auto text = roundTrip(rows(0), rows(30));
  // Four vectors use 120 operations. The rest are replaced.
  EXPECT_EQ(std::ranges::count(text, ';'), 125);
  EXPECT_TRUE(text.contains("numbers[29] 5029"));
  EXPECT_TRUE(text.contains("numbers [5000,"));
}

TEST_F(DiffTest, CountsOnlyTheElementEditsItKeeps) {
  const auto rows = [](int changed) {
    std::string numbers = "ok:true,numbers:[";
    for (int i = 0; i < 1000; ++i)
      numbers += std::to_string(i < changed ? i : 100000 + i) + ",";
    numbers += "]";
    // The vector64 makes the delta replace the innermost table, so it drops
    // the edits it recorded there.
    auto child = "{" + numbers + ",wide:[" + std::to_string(changed) + "]}";
    for (int i = 0; i < 3; ++i) child = "{" + numbers + ",child:" + child + "}";
    std::string named;
    for (int i = 0; i < 20; ++i)
      named += "{name:\"" + std::string(1, static_cast<char>('a' + i))
               + "\",n:" + std::to_string(i ? 1 : changed + 1) + "},";
    return "{child:" + child + ",named:[" + named + "]}";
  };
  const auto text = roundTrip(rows(0), rows(32));
  EXPECT_TRUE(text.contains("child.child.child {"));
  EXPECT_TRUE(text.ends_with("; put named[0].n 33}"));
}

TEST_F(DiffTest, EditsDeeplyNestedVectors) {
  const auto nested = [](int depth, const std::string& leaf) {
    std::string out = leaf;
    for (int i = 0; i < depth; ++i) out = "{ok:true,children:[" + out + "]}";
    return out;
  };
  std::string path;
  for (int i = 0; i < 20; ++i) path += "children[0].";
  EXPECT_EQ(roundTrip(nested(20, "{n:1,ok:true}"), nested(20, "{n:2,ok:true}")),
            "patch {put " + path + "n 2}");

  // Each level compares the string, which has to fit in the limits.
  const std::string name(3 << 20, 'x');
  const auto delta =
      diff(*schema_, document(nested(3, "{n:1,name:\"" + name + "\"}")),
           document(nested(3, "{n:2,name:\"" + name + "\"}")),
           {.limits = Limits::external()});
  ASSERT_TRUE(delta) << toString(delta.error());
  EXPECT_LT(delta->bytes().size(), 300U);
}

TEST_F(DiffTest, RefusesVectorsPastTheOutputLimit) {
  const auto keyed = [](int first) {
    std::string out = "{keyed:[";
    for (int i = first; i < first + 500; ++i)
      out += "{id:" + std::to_string(i) + "},";
    return out + "]}";
  };
  Limits limits;
  limits.maxOutputBytes = 1000;
  const auto delta = diff(*schema_, document(keyed(1)), document(keyed(2)),
                          {.limits = limits});
  ASSERT_FALSE(delta);
  EXPECT_EQ(delta.error().code, ErrorCode::ResourceLimit);
  EXPECT_EQ(delta.error().path, "keyed");
}

TEST_F(DiffTest, KeepsOtherEditsWhenAShiftIsRefused) {
  // Shifting the children is refused. The numbers are too long to replace.
  const auto text = [](int first) {
    std::string out = "{numbers:[" + std::to_string(first);
    for (int i = 0; i < 40000; ++i) out += "," + std::to_string(100000 + i);
    out += "],children:[";
    for (int i = first; i < first + 3; ++i)
      out += "{n:" + std::to_string(i) + ",name:\"" + std::string(90, 'y')
             + "\",keyed:[{id:2},{id:1}]},";
    return out + "]}";
  };
  const auto before = unsortedDocument(text(1));
  const auto after = unsortedDocument(text(0));
  EXPECT_TRUE(roundTrip(before, after)
                  .starts_with("patch {put numbers[0] 0; put children ["));
  EXPECT_TRUE(diff(*schema_, before, after, {.limits = Limits::external()}));
}

TEST_F(DiffTest, ChargesSharedValuesBeforeCopyingThem) {
  flatbuffers::FlatBufferBuilder builder;
  const auto shared = builder.CreateString(std::string(1 << 20, 'x'));
  const auto names = builder.CreateVector(
      std::vector<flatbuffers::Offset<flatbuffers::String>>(60000, shared));
  const auto root = builder.StartTable();
  builder.AddOffset(
      schema_->root_table()->fields()->LookupByKey("names")->offset(), names);
  builder.Finish(
      flatbuffers::Offset<flatbuffers::Table>(builder.EndTable(root)));
  const ByteBuffer after(builder.GetBufferPointer(),
                         builder.GetBufferPointer() + builder.GetSize());
  // Expanding this would take 60 GB.
  const auto delta =
      diff(*schema_, document("{}"), after, {.limits = Limits::external()});
  ASSERT_FALSE(delta);
  EXPECT_EQ(delta.error().code, ErrorCode::ResourceLimit);
}

TEST_F(DiffTest, ReplacesAVectorWithManyChanges) {
  const auto numbers = [](int changed) {
    std::string out = "{numbers:[";
    for (int i = 0; i < 1000; ++i)
      out += std::to_string((i % 20 == 0 && i / 20 < changed ? 2000 : 1000) + i)
             + ",";
    return out + "]}";
  };
  EXPECT_TRUE(roundTrip(numbers(0), numbers(32))
                  .starts_with("patch {put numbers[0] 2000; "));
  EXPECT_TRUE(roundTrip(numbers(0), numbers(33))
                  .starts_with("patch {put numbers [2000,1001,"));
}

TEST_F(DiffTest, FallsBackToReplacementAtLimits) {
  std::string before;
  std::string after;
  for (int i = 0; i < 400; ++i) {
    before += std::to_string(1000 + i) + ",";
    after += std::to_string((i % 2 ? 1000 : 2000) + i) + ",";
  }
  const auto a = document("{n:1,numbers:[" + before + "]}");
  const auto b = document("{n:2,numbers:[" + after + "]}");
  DiffOptions options;
  options.limits.maxOperations = 3;
  const auto delta = diff(*schema_, a, b, options);
  ASSERT_TRUE(delta);
  EXPECT_TRUE(edit(*schema_, a, delta->view()));
  // Reaching a limit in one vector leaves operations for the next field.
  options.limits.maxOperations = 40;
  const auto full = diff(*schema_, a, b, options);
  ASSERT_TRUE(full);
  EXPECT_TRUE(describe(*schema_, full->view())
                  ->format()
                  .starts_with("patch {put n 2; put numbers [2000,"));
  // A path to an element is longer than one to its vector.
  const auto c = document("{names:[\"" + std::string(200, 'x') + "\",\"a\"]}");
  const auto d = document("{names:[\"" + std::string(200, 'x') + "\",\"b\"]}");
  options = {};
  options.limits.maxPathDepth = 1;
  EXPECT_TRUE(diff(*schema_, c, d, options));
}

TEST_F(DiffTest, KeepsRequiredFieldsAtEveryStep) {
  EXPECT_EQ(roundTrip("{}", "{strict:{name:\"a\"}}"),
            "patch {put strict {\"name\":\"a\"}}");
  EXPECT_EQ(
      roundTrip("{strict:{name:\"a\",note:\"x\"}}", "{strict:{name:\"b\"}}"),
      "patch {put strict {\"name\":\"b\"}}");
  EXPECT_EQ(roundTrip("{child:{ok:true,strict:{name:\"a\"}}}",
                      "{child:{ok:true,strict:{name:\"b\"}}}"),
            "patch {put child.strict.name \"b\"}");
}

TEST_F(DiffTest, NamesKeysThatNoEditCanWrite) {
  const auto sorted = document("{child:{keyed:[{id:1},{id:2}]}}");
  const auto unsorted = unsortedDocument("{child:{keyed:[{id:2},{id:1}]}}");
  const auto delta = diff(*schema_, sorted, unsorted);
  ASSERT_FALSE(delta);
  EXPECT_EQ(delta.error().code, ErrorCode::Refused);
  EXPECT_EQ(delta.error().path, "child.keyed");
  // Order matters only where the vector changes.
  EXPECT_TRUE(diff(*schema_, unsorted, unsorted));
  EXPECT_TRUE(diff(*schema_, unsorted, sorted));
  const auto unrelated =
      unsortedDocument("{n:1,child:{keyed:[{id:2},{id:1}]}}");
  EXPECT_TRUE(diff(*schema_, unsorted, unrelated));
}

TEST_F(DiffTest, RefusesUndeclaredFieldsAtAnyDepth) {
  auto newer = std::string(kSchema);
  constexpr std::string_view kEnd = "text:string; }";
  newer.replace(newer.find(kEnd), kEnd.size(), "text:string; extra:int; }");
  flatbuffers::IDLOptions options;
  options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
  flatbuffers::Parser writer(options);
  ASSERT_TRUE(writer.Parse(newer.c_str())) << writer.error_;
  const auto write = [&](const std::string& json) {
    EXPECT_TRUE(writer.Parse(json.c_str())) << writer.error_;
    const auto& builder = writer.builder_;
    return ByteBuffer(builder.GetBufferPointer(),
                      builder.GetBufferPointer() + builder.GetSize());
  };
  const std::pair<const char*, const char*> cases[] = {
      {"{ok:true,leaf:{n:1,extra:5}}", "leaf"},
      {"{ok:true,leaves:[{n:1},{n:1,extra:5}]}", "leaves[1]"},
      {"{ok:true,child:{u_type:\"Other\",u:{extra:5}}}", "child.u.Other"},
      {"{ok:true,us_type:[\"Leaf\"],us:[{n:1,extra:5}]}", "us[0].Leaf"}};
  for (const auto& [json, path] : cases) {
    const auto extended = write(json);
    auto plain = std::string(json);
    plain.erase(plain.find("extra:5"), 7);
    for (const auto& other : {write(plain), extended, document("{}")})
      for (const auto& [a, b] :
           {std::pair(other, extended), std::pair(extended, other)}) {
        const auto delta = diff(*schema_, a, b);
        ASSERT_FALSE(delta) << json;
        EXPECT_EQ(delta.error().code, ErrorCode::Refused);
        EXPECT_EQ(delta.error().path, path);
      }
  }
}

TEST_F(DiffTest, TreatsAStoredEmptyUnionAsOmitted) {
  flatbuffers::FlatBufferBuilder builder;
  builder.ForceDefaults(true);
  const auto start = builder.StartTable();
  builder.AddElement<uint8_t>(
      schema_->root_table()->fields()->LookupByKey("u_type")->offset(), 0, 0);
  builder.Finish(
      flatbuffers::Offset<flatbuffers::Table>(builder.EndTable(start)));
  const ByteBuffer none(builder.GetBufferPointer(),
                        builder.GetBufferPointer() + builder.GetSize());
  EXPECT_EQ(roundTrip(document("{}"), none), "patch {}");
  EXPECT_EQ(roundTrip(none, document("{n:1}")), "patch {put n 1}");
}

TEST_F(DiffTest, NamesTheVectorAnEditRefuses) {
  const auto rows = [](std::string_view ids) {
    std::string out = "keyed:[";
    for (const char id : ids) out += std::string("{id:") + id + "},";
    return out + "]";
  };
  // Removing elements from an unsorted vector is allowed, so only the child
  // is at fault.
  const auto a =
      unsortedDocument("{" + rows("321") + ",child:{" + rows("1") + "}}");
  const auto b =
      unsortedDocument("{" + rows("31") + ",child:{" + rows("21") + "}}");
  const auto delta = diff(*schema_, a, b);
  ASSERT_FALSE(delta);
  EXPECT_EQ(delta.error().code, ErrorCode::Refused);
  EXPECT_EQ(delta.error().path, "child.keyed");
}

TEST_F(DiffTest, ReplacesTablesThatChangeCompletely) {
  EXPECT_EQ(roundTrip("{child:{ok:true,leaf:{n:1,text:\"a\"}}}",
                      "{child:{ok:true,leaf:{n:2,text:\"b\"}}}"),
            "patch {put child.leaf {\"n\":2,\"text\":\"b\"}}");
  // One operation is already as short as it gets.
  EXPECT_EQ(roundTrip("{leaf:{n:1}}", "{leaf:{n:2}}"), "patch {put leaf.n 2}");
  // The root stays editable field by field, so the patch has a text form.
  EXPECT_EQ(roundTrip("{n:1,ok:true}", "{n:2,ok:false}"),
            "patch {put n 2; put ok false}");
}

TEST_F(DiffTest, ChecksSchemasSourcesAndLimits) {
  const auto a = document("{n:1}");
  const auto b = document("{n:2,ok:true,name:\"0123456789\"}");
  const auto copy = schemaBytes_;
  const auto& other = *reflection::GetSchema(copy.data());
  EXPECT_EQ(diff(*DocumentView::fromBytes(*schema_, a),
                 *DocumentView::fromBytes(other, b))
                .error()
                .code,
            ErrorCode::SchemaMismatch);
  EXPECT_EQ(diff(*schema_, a, {}).error().code, ErrorCode::InvalidSource);
  EXPECT_EQ(diff(*schema_, {}, b).error().code, ErrorCode::InvalidSource);

  ASSERT_TRUE(diff(*schema_, a, b, {.limits = Limits::external()}));
  const auto limited = [&](auto set) {
    DiffOptions options;
    set(options.limits);
    const auto result = diff(*schema_, a, b, options);
    EXPECT_FALSE(result);
    return result ? ErrorCode::InvalidRequest : result.error().code;
  };
  // The root patch and its three children need four operations, and a path
  // needs one step. A replacement of the root needs less.
  for (const auto set : {+[](Limits& l) { l.maxOperations = 4; },
                         +[](Limits& l) { l.maxOperations = 2; },
                         +[](Limits& l) { l.maxPathDepth = 0; }}) {
    DiffOptions options;
    set(options.limits);
    const auto delta = diff(*schema_, a, b, options);
    ASSERT_TRUE(delta) << toString(delta.error());
    const auto edited =
        edit(*schema_, a, delta->view(), {.limits = options.limits});
    ASSERT_TRUE(edited);
    EXPECT_EQ(contents(*edited), contents(b));
  }
  EXPECT_EQ(limited([](Limits& l) { l.maxOperations = 1; }),
            ErrorCode::ResourceLimit);
  EXPECT_EQ(limited([](Limits& l) { l.maxPatchDepth = 0; }),
            ErrorCode::ResourceLimit);
  EXPECT_EQ(limited([](Limits& l) { l.maxRequestBytes = 60; }),
            ErrorCode::ResourceLimit);
  EXPECT_EQ(limited([](Limits& l) { l.maxOutputBytes = 40; }),
            ErrorCode::ResourceLimit);
}

// Generates documents whose nodes are derived from their paths. Two documents
// share a node unless `revision` picks another value for it, so pairs differ
// at any depth while most of their contents match.
class Generator {
 public:
  // `editable` leaves out fields whose changes replace an enclosing table.
  Generator(const reflection::Schema& schema, uint32_t seed, bool revised,
            bool editable = false)
      : schema_(schema), seed_(seed), revised_(revised), editable_(editable) {}

  std::string table(const reflection::Object& type, const std::string& path,
                    int depth) const {
    std::string out = "{";
    for (const auto* field : *type.fields()) {
      const auto kind = field->type()->base_type();
      const auto element = field->type()->element();
      if (kind == reflection::UType || element == reflection::UType) continue;
      const auto name = field->name()->str();
      // Debug builds of the FlatBuffers parser cannot sort array keys.
      if (name == "tags") continue;
      if (editable_
          && (kind == reflection::Union || element == reflection::Union
              || name == "wide" || name.starts_with("polygon")))
        continue;
      auto at = path;
      at.append(".").append(name);
      if (!type.is_struct() && !field->required() && pick(at + "?", 5) > 1)
        continue;
      if (depth <= 0
          && (kind == reflection::Union || element == reflection::Union
              || name.starts_with("child")))
        continue;
      if (kind == reflection::Union) {
        const auto member = pick(at + "#", 4);
        out += name + "_type:\"" + kMembers[member] + "\",";
        out += name + ":" + unionValue(member, at, depth) + ",";
      } else if (element == reflection::Union) {
        std::string types;
        std::string values;
        for (const auto& item : items(at, pick(at + "#", 4))) {
          const auto member = pick(item + "#", 4);
          types += std::string("\"") + kMembers[member] + "\",";
          values += unionValue(member, item, depth) + ",";
        }
        out.append(name).append("_type:[").append(types).append("],");
        out.append(name).append(":[").append(values).append("],");
      } else if (element != reflection::None) {
        std::vector<std::string> paths;
        if (kind == reflection::Array)
          for (uint32_t i = 0; i < field->type()->fixed_length(); ++i)
            paths.push_back(at + "[" + std::to_string(i) + "]");
        else
          // Nested documents multiply, so keep their number small.
          paths = items(at, pick(at + "#", name == "children" ? 3 : 12));
        out += name + ":[";
        for (const auto& item : paths)
          out += value(element, *field->type(), item, depth) + ",";
        out += "],";
      } else {
        out += name + ":" + value(kind, *field->type(), at, depth) + ",";
      }
    }
    if (out.back() == ',') out.pop_back();
    return out + "}";
  }

 private:
  // A path for each element. A revision keeps an element's path when it
  // removes, adds or moves others, so most of its contents stay the same.
  std::vector<std::string> items(const std::string& path, uint32_t size) const {
    std::vector<std::string> result;
    for (uint32_t i = 0; i < size; ++i) {
      const auto item = path + "[" + std::to_string(i) + "]";
      const auto change = revised_ ? pick(item + "!", 12) : 11;
      if (change == 0) continue;
      if (change == 1) result.push_back(item + "+");
      result.push_back(item);
      if (change == 2 && result.size() > 1)
        std::swap(result.back(), result[result.size() - 2]);
    }
    return result;
  }

  static constexpr const char* kMembers[] = {"Leaf", "Shape", "Text", "Other"};

  uint32_t pick(const std::string& path, uint32_t count) const {
    // std::hash can differ between platforms. FNV-1a keeps seeds portable.
    uint32_t hash = 2166136261U;
    for (const char c : path)
      hash = (hash ^ static_cast<uint8_t>(c)) * 16777619U;
    const auto roll = [&](uint32_t salt) {
      std::seed_seq mix{seed_, salt, hash};
      return std::mt19937(mix)();
    };
    return roll(revised_ && roll(2) % 6 == 0 ? 1 : 0) % count;
  }

  std::string unionValue(uint32_t member, const std::string& path,
                         int depth) const {
    if (member == 2) return "\"" + std::to_string(pick(path, 3)) + "\"";
    return table(
        *schema_.objects()->LookupByKey(member == 1 ? "Shape" : "Leaf"), path,
        depth - 1);
  }

  std::string value(reflection::BaseType kind, const reflection::Type& type,
                    const std::string& path, int depth) const {
    switch (kind) {
      case reflection::Obj:
        return table(*schema_.objects()->Get(type.index()), path, depth - 1);
      case reflection::String:
        return "\"" + std::string(pick(path, 4), 's') + "\"";
      case reflection::Bool:
        return pick(path, 2) ? "true" : "false";
      case reflection::Float:
      case reflection::Double: {
        constexpr const char* kValues[] = {"0.0", "-0.0", "0.1", "nan", "-inf"};
        return kValues[pick(path, 5)];
      }
      default:
        return std::to_string(pick(path, 9));
    }
  }

  const reflection::Schema& schema_;
  uint32_t seed_;
  bool revised_;
  bool editable_;
};

TEST_F(DiffTest, RandomPairsRoundTrip) {
  int changed = 0;
  int replacedRoot = 0;
  for (uint32_t seed = 0; seed < 400; ++seed) {
    const auto& root = *schema_->root_table();
    const auto a = Generator(*schema_, seed, false).table(root, "", 3);
    const auto b = Generator(*schema_, seed, true).table(root, "", 3);
    for (const auto& [from, to] : {std::pair(a, b), std::pair(b, a)}) {
      const auto text = roundTrip(from, to);
      ASSERT_FALSE(HasFailure()) << "seed " << seed;
      changed += text != "patch {}";
      replacedRoot += text == "no text";
    }
  }
  // Guard against a generator that stops producing useful pairs.
  EXPECT_GT(changed, 500);
  EXPECT_GT(changed - replacedRoot, 200);
}

// Applying a wrong edit makes diff fall back to replacing the root, so a round
// trip alone would hide it. These documents never need that.
TEST_F(DiffTest, RandomEditsNeverReplaceTheRoot) {
  int nested = 0;
  int inserted = 0;
  int deleted = 0;
  for (uint32_t seed = 0; seed < 300; ++seed) {
    const auto& root = *schema_->root_table();
    const auto a = Generator(*schema_, seed, false, true).table(root, "", 2);
    const auto b = Generator(*schema_, seed, true, true).table(root, "", 2);
    const auto text = roundTrip(a, b);
    ASSERT_FALSE(HasFailure()) << "seed " << seed;
    ASSERT_NE(text, "no text") << "seed " << seed;
    inserted += text.contains("insert ");
    deleted += text.contains("; delete ") && text.contains("];");
    // A step through one element that ends at another.
    for (auto at = text.find("children["); at != std::string::npos;
         at = text.find("children[", at + 1)) {
      const auto path = text.substr(at, text.find(' ', at) - at);
      if (std::ranges::count(path, '[') > 1) {
        ++nested;
        break;
      }
    }
  }
  EXPECT_GT(inserted, 20);
  EXPECT_GT(deleted, 20);
  EXPECT_GT(nested, 5);
}
}  // namespace
}  // namespace fbrequest
