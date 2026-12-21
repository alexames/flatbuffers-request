#include <array>
#include <cstdint>
#include <string>
#include <variant>

#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

namespace {
// This application only needs integer members and compile-time field names.
struct Point {
  int32_t x;
  std::array<int32_t, 2> coordinates;
};
std::string complete(const Point& p) {
  return "{x:" + std::to_string(p.x) + ",position:{coords:["
         + std::to_string(p.coordinates[0]) + ","
         + std::to_string(p.coordinates[1]) + "]}}";
}
}  // namespace

int main() {
  using namespace fbrequest;
  flatbuffers::Parser parser;
  if (!parser.Parse(R"(
    struct Position { coords:[int:2]; }
    struct Point { x:int; position:Position; }
    table Drawing { points:[Point]; }
    root_type Drawing;
  )") || !parser.Parse("{}"))
    return 1;
  const ByteBuffer input(
      parser.builder_.GetBufferPointer(),
      parser.builder_.GetBufferPointer() + parser.builder_.GetSize());
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto replace = parse(schema, "put points [" + complete({1, {2, 3}}) + "]");
  auto add = parse(schema, "insert points[0] " + complete({4, {5, 6}}));
  if (!replace || !add) return 2;
  auto combined = PatchBuilder(schema)
                      .append(replace->view())
                      .put("points[0].position.coords[0]", 7)
                      .append(add->view())
                      .finish();
  if (!combined) return 3;
  auto result = edit(schema, input, combined->view());
  auto expected = edit(schema, input, R"(patch {
    put points [{x:1,position:{coords:[2,3]}}];
    put points[0] {position:{coords:[7]}};
    insert points[0] {x:4,position:{coords:[5,6]}}
  })");
  if (!expected || !result || *expected != *result) return 4;
  auto description = describe(schema, combined->view());
  if (!description) return 5;
  auto replay = edit(schema, input, description->format());
  if (!replay || *result != *replay) return 6;
  auto preserved = get(schema, *result, "points[1].position.coords[1]");
  if (!preserved || std::get<int64_t>(preserved->value) != 3) return 7;
  for (auto invalid :
       {"insert points[0] {x:1}", "put points [{x:1,position:{coords:[2]}}]",
        "put points[0] {other:1}", "put points[0] {x:1,x:2}"})
    if (parse(schema, invalid)) return 8;
  return 0;
}
