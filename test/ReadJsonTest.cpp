#include <expected>
#include <memory>
#include <string>
#include <string_view>

#include "../tools/ReadJson.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"
#include "gtest/gtest.h"

namespace fbrequest::cli {
namespace {
class ReadJsonTest : public ::testing::Test {
 protected:
  void SetUp() override {
    flatbuffers::IDLOptions options;
    options.lang_to_generate = flatbuffers::IDLOptions::kCpp;
    parser_ = std::make_unique<flatbuffers::Parser>(options);
    ASSERT_TRUE(parser_->Parse(R"(
      enum Color:ubyte { Red, Green = 4 }
      struct Point { y:int; x:[short:2]; }
      table Leaf { zed:int = 3; name:string; }
      union Choice { Leaf, Point, Text:string }
      table Root {
        zed:int = 7; color:Color; f:float; d:double; ok:bool; name:string;
        point:Point; points:[Point]; leaf:Leaf; leaves:[Leaf];
        u:Choice; us:[Choice]; reals:[float]; root:Root;
      }
      root_type Root;
    )")) << parser_->error_;
  }

  std::expected<std::string, Error> json(const char* document,
                                         std::string_view path,
                                         size_t limit = 1 << 20) {
    EXPECT_TRUE(parser_->Parse(document)) << parser_->error_;
    const ByteBuffer input(
        parser_->builder_.GetBufferPointer(),
        parser_->builder_.GetBufferPointer() + parser_->builder_.GetSize());
    parser_->Serialize();
    const auto& schema =
        *reflection::GetSchema(parser_->builder_.GetBufferPointer());
    const auto resolved = resolvePath(schema, path);
    if (!resolved) return std::unexpected(resolved.error());
    const auto result = get(*resolved, input);
    if (!result) return std::unexpected(result.error());
    ReadJson out(limit);
    if (auto status = out.append(*result, resolved->type()); !status)
      return std::unexpected(status.error());
    ReadJson line(1 << 20);
    EXPECT_TRUE(line.appendResult(*result, resolved->type()));
    line_ = line.text();
    return out.text();
  }

  std::unique_ptr<flatbuffers::Parser> parser_;
  // The complete result of the last successful call to json.
  std::string line_;
};

// Raw strings with escaped quotes stay outside macros, where MSVC misreads
// them.
TEST_F(ReadJsonTest, WritesStoredFieldsInDeclarationOrder) {
  const auto written =
      json(R"({root:{name:"a\"b",ok:true,color:"Green",f:0.1}})", "root");
  const std::string expected = R"({"color":4,"f":0.1,"ok":true,"name":"a\"b"})";
  EXPECT_EQ(written, expected);
  EXPECT_EQ(json("{leaf:{}}", "leaf"), "{}");
  EXPECT_EQ(json("{leaves:[{},{zed:1}]}", "leaves"), R"([{},{"zed":1}])");
  EXPECT_EQ(json("{leaves:[]}", "leaves"), "[]");
  EXPECT_EQ(json("{}", "leaves"), "null");
}

TEST_F(ReadJsonTest, WritesStructsAndArrays) {
  constexpr auto kPoint = R"({"y":1,"x":[2,3]})";
  EXPECT_EQ(json("{point:{y:1,x:[2,3]}}", "point"), kPoint);
  EXPECT_EQ(json("{point:{y:1,x:[2,3]}}", "point.x"), "[2,3]");
  EXPECT_EQ(json("{points:[{y:1,x:[2,3]}]}", "points"),
            "[" + std::string(kPoint) + "]");
}

TEST_F(ReadJsonTest, NamesNestedUnionMembers) {
  EXPECT_EQ(json(R"({u_type:"Text",u:"hi"})", "u"), R"("hi")");
  EXPECT_EQ(json(R"({root:{u_type:"Leaf",u:{zed:1},
                     us_type:["Text","Point"],us:["a",{y:1,x:[2,3]}]}})",
                 "root"),
            R"({"u_type":"Leaf","u":{"zed":1},)"
            R"("us_type":["Text","Point"],"us":["a",{"y":1,"x":[2,3]}]})");
}

TEST_F(ReadJsonTest, NamesTheMembersOfADirectlyReadUnionVector) {
  const auto write = [&](const char* document, const char* path) {
    ASSERT_TRUE(json(document, path));
  };
  write(R"({us_type:["Text","Leaf"],us:["a",{zed:1}]})", "us");
  EXPECT_EQ(line_, R"({"stored":true,"value":["a",{"zed":1}],)"
                   R"("activeMembers":["Text","Leaf"]})");
  write(R"({u_type:"Text",u:"a"})", "u");
  EXPECT_EQ(line_, R"({"stored":true,"value":"a","activeMember":"Text"})");
  write("{}", "zed");
  EXPECT_EQ(line_, R"({"stored":false,"value":7})");
  write("{}", "us");
  EXPECT_EQ(line_, R"({"stored":false,"value":null})");
}

TEST_F(ReadJsonTest, WritesFloatsAtTheirDeclaredPrecision) {
  EXPECT_EQ(json("{reals:[0.1,inf,-inf,nan,-0.0]}", "reals"),
            R"([0.1,"inf","-inf","nan",-0])");
  EXPECT_EQ(json("{d:0.10000000000000002}", "d"), "0.10000000000000002");
}

TEST_F(ReadJsonTest, StopsAtTheByteLimit) {
  constexpr auto kDocument = R"({leaf:{name:"abc"}})";
  const std::string expected = R"({"name":"abc"})";
  EXPECT_EQ(json(kDocument, "leaf", expected.size()), expected);
  for (size_t limit = 0; limit < expected.size(); ++limit) {
    const auto result = json(kDocument, "leaf", limit);
    ASSERT_FALSE(result) << limit;
    EXPECT_EQ(result.error().code, ErrorCode::ResourceLimit);
  }
}

TEST_F(ReadJsonTest, RefusesInvalidText) {
  ASSERT_TRUE(json("{}", "zed"));
  const auto& schema =
      *reflection::GetSchema(parser_->builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder empty;
  empty.Finish(flatbuffers::Offset<flatbuffers::Table>(
      empty.EndTable(empty.StartTable())));
  const auto bytes = edit(schema, {empty.GetBufferPointer(), empty.GetSize()},
                          R"(put root.name "\xFF")");
  ASSERT_TRUE(bytes) << toString(bytes.error());
  ReadJson out(100);
  const auto status = out.append(*get(schema, *bytes, "root"), reflection::Obj);
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error().code, ErrorCode::InvalidValue);
}
}  // namespace
}  // namespace fbrequest::cli
