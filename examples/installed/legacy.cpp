// Compatibility smoke test. See main.cpp for the preferred API.
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

int main() {
  if (fbrequest::Value(1).encode().empty()) return 5;
  flatbuffers::Parser parser;
  if (!parser.Parse("table Root { x:int; } root_type Root;")) return 1;
  parser.Serialize();
  const auto* schema =
      reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto request = fbrequest::parseFlatbufferRequest(schema, "put x 1");
  if (!request) return 2;
  flatbuffers::FlatBufferBuilder input, edited, copy;
  const auto start = input.StartTable();
  input.Finish(flatbuffers::Offset<flatbuffers::Table>(input.EndTable(start)));
  auto root = fbrequest::applyRequest(
      edited, schema, flatbuffers::GetAnyRoot(input.GetBufferPointer()),
      serialized::GetRequest(request->data()));
  if (root.IsNull()) return 3;
  fbrequest::finishBuffer(edited, *schema, root);
  fbrequest::copyTable(copy, schema, edited.GetBufferPointer(), false);
  return flatbuffers::GetAnyRoot(copy.GetBufferPointer())
                     ->GetField<int32_t>(4, 0)
                 == 1
             ? 0
             : 4;
}
