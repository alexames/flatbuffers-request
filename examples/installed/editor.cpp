#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

namespace {
using namespace fbrequest;

// A small editor for the schema below. Invalid paths or absent parents
// disable the widget. A reachable object may have no stored fields.
std::optional<std::vector<std::string_view>> storedFields(DocumentView document,
                                                          const Path& parent) {
  auto result = document.get(parent);
  if (!result || !result->stored) return {};
  const auto* object = std::get_if<Object>(&result->value);
  if (!object) return {};
  std::vector<std::string_view> names;
  for (const auto* field : *object->definition->fields()) {
    if (field->type()->base_type() == reflection::UType
        || field->type()->element() == reflection::UType)
      continue;
    auto path = parent.append(field->name()->string_view());
    if (!path) return {};
    auto present = document.exists(*path);
    if (!present) return {};
    if (*present) names.push_back(field->name()->string_view());
  }
  return names;
}

// Scan every row. The verifier permits duplicate keys and unsorted input.
std::optional<std::vector<uint32_t>> matchingRows(DocumentView document,
                                                  const Path& list,
                                                  int64_t key) {
  auto read = document.get(list);
  if (!read || !read->stored) return {};
  const auto* sequence = std::get_if<Sequence>(&read->value);
  const auto* type = list.field().type();
  if (!sequence || type->base_type() != reflection::Vector
      || type->element() != reflection::Obj)
    return {};
  const auto* row = document.schema().objects()->Get(type->index());
  for (const auto* field : *row->fields()) {
    if (!field->key()) continue;
    std::vector<uint32_t> matches;
    for (uint32_t i = 0; i < sequence->size; ++i) {
      auto path =
          list.append("[" + std::to_string(i) + "]." + field->name()->str());
      if (!path) return {};
      auto item = document.get(*path);
      if (!item) return {};
      // An omitted integer key still has its declared default.
      auto* value = std::get_if<int64_t>(&item->value);
      if (!value) return {};
      if (*value == key) matches.push_back(i);
    }
    return matches;
  }
  return {};
}
}  // namespace

int main() {
  flatbuffers::Parser parser;
  if (!parser.Parse(R"(
    table Row { id:int (key); score:int = 5; }
    table Panel { rows:[Row]; child:Panel; }
    root_type Panel;
  )"))
    return 1;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());

  // Model an old, unsorted document without the JSON parser sorting it.
  flatbuffers::FlatBufferBuilder builder;
  using Offset = flatbuffers::Offset<flatbuffers::Table>;
  std::vector<Offset> rows;
  for (int id : {4, 0, 4}) {
    auto start = builder.StartTable();
    builder.AddElement<int32_t>(4, id, 0);
    rows.emplace_back(builder.EndTable(start));
  }
  auto list = builder.CreateVector(rows);
  auto start = builder.StartTable();
  builder.AddOffset(4, list);
  builder.Finish(Offset(builder.EndTable(start)));

  const std::span<const uint8_t> bytes(builder.GetBufferPointer(),
                                       builder.GetSize());
  auto document = DocumentView::fromBytes(schema, bytes);
  auto path = resolvePath(schema, "rows");
  auto child = resolvePath(schema, "child");
  auto missing = resolvePath(schema, "child.rows");
  if (!document || !path || !child || !missing) return 2;

  auto matches = matchingRows(*document, *path, 4);
  if (!matches || *matches != std::vector<uint32_t>{0, 2}) return 3;
  auto defaults = matchingRows(*document, *path, 0);
  if (!defaults || *defaults != std::vector<uint32_t>{1}) return 4;
  auto none = matchingRows(*document, *path, 3);
  if (!none || !none->empty()) return 5;
  if (matchingRows(*document, *missing, 4) || storedFields(*document, *child))
    return 6;

  auto row = path->append("[0]");
  if (!row) return 7;
  auto fields = storedFields(*document, *row);
  if (!fields || *fields != std::vector<std::string_view>{"id"}) return 8;
  auto score = document->get("rows[0].score");
  if (!score || score->stored || std::get<int64_t>(score->value) != 5) return 9;

  // Only edit an unambiguous selection. Use the original verified view.
  auto selected =
      path->append("[" + std::to_string(defaults->front()) + "].score");
  if (!selected) return 10;
  auto update = put(*selected, 7);
  if (!update) return 11;
  flatbuffers::FlatBufferBuilder scratch;
  auto edited = editInto(scratch, *document, update->view());
  if (!edited) return 12;
  auto changed = edited->get(*selected);
  return changed && changed->stored && std::get<int64_t>(changed->value) == 7
             ? 0
             : 13;
}
