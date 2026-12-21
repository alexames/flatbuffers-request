#include <cstdint>
#include <iostream>
#include <span>
#include <variant>

#include "fbrequest/FlatbufferRequest.hpp"
#include "fbrequest/SchemaBuffer.hpp"
#include "flatbuffers/idl.h"

// FBREQUEST_NO_LEGACY_NAMES leaves this name available to the caller.
struct serialized {};

int main() {
  flatbuffers::Parser parser;
  if (!parser.Parse(
          R"(table Player { health:int; } root_type Player; file_identifier "PLAY";)"))
    return 1;
  parser.Serialize();
  const auto* begin = parser.builder_.GetBufferPointer();
  auto owner = fbrequest::SchemaBuffer::fromBytes(
      {begin, begin + parser.builder_.GetSize()});
  if (!owner) return 13;
  const auto& schema = owner->schema();
  flatbuffers::FlatBufferBuilder initial;
  const auto start = initial.StartTable();
  initial.Finish(
      flatbuffers::Offset<flatbuffers::Table>(initial.EndTable(start)), "PLAY");
  std::span<const uint8_t> input(initial.GetBufferPointer(), initial.GetSize());
  auto request = fbrequest::put(schema, "health", 100);
  if (!request) return 2;
  auto saved = fbrequest::bindSchema(request->view(), "player/1");
  if (!saved) return 3;
  auto replay = fbrequest::readBound(*saved, "player/1");
  if (!replay) return 4;
  auto updated = fbrequest::edit(schema, input, *replay);
  if (!updated) {
    std::cerr << updated.error().message << '\n';
    return 5;
  }
  // A checked copy returns an unfinished root. Finish it exactly once.
  flatbuffers::FlatBufferBuilder copy;
  auto copied = fbrequest::tryCopyTable(copy, schema, *updated);
  if (copied.IsNull()) return 8;
  fbrequest::finishBuffer(copy, schema, copied);
  if (!flatbuffers::BufferHasIdentifier(copy.GetBufferPointer(), "PLAY"))
    return 9;
  if (!fbrequest::verifyBuffer(schema, input)) return 10;
  flatbuffers::FlatBufferBuilder trusted;
  auto applied = fbrequest::tryApplyRequest(
      trusted, schema, *flatbuffers::GetAnyRoot(input.data()), *replay);
  if (applied.outcome != fbrequest::ApplyOutcome::Applied) return 11;
  fbrequest::finishBuffer(trusted, schema, applied.root);
  if (!fbrequest::verifyBuffer(schema,
                               {trusted.GetBufferPointer(), trusted.GetSize()}))
    return 12;
  auto health = fbrequest::get(schema, *updated, "health");
  if (!health || !health->stored) return 6;
  return std::get<int64_t>(health->value) == 100 ? 0 : 7;
}
