#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

namespace {
using namespace fbrequest;

// Preserve read failures. For this widget a reachable default has a
// value, a missing parent has none and a different scalar kind is an error.
struct Score {
  bool stored;
  std::optional<int64_t> value;
};
std::expected<Score, Error> readScore(DocumentView doc, const Path& path) {
  auto field = doc.get(path);
  if (!field) return std::unexpected(field.error());
  if (auto number = std::get_if<int64_t>(&field->value))
    return Score{field->stored, *number};
  if (std::holds_alternative<std::monostate>(field->value))
    return Score{false, {}};
  return std::unexpected(
      Error{ErrorCode::InvalidValue, "score requires a signed integer"});
}

// A small editor for the schema below. Invalid paths or absent parents
// disable the widget. A reachable object may have no stored fields.
std::optional<std::vector<std::string_view>> storedFields(DocumentView document,
                                                          const Path& parent) {
  auto result = document.get(parent);
  if (!result || !result->stored) return {};
  const auto* object = std::get_if<Object>(&result->value);
  if (!object) return {};
  std::vector<std::string_view> names;
  const auto& fields = *object->definition->fields();
  for (uint32_t i = 0; i < fields.size(); ++i) {
    const auto* field = fields.Get(i);
    if (field->type()->base_type() == reflection::UType
        || field->type()->element() == reflection::UType)
      continue;
    if (object->getField(i).stored)
      names.push_back(field->name()->string_view());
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
  for (uint32_t index = 0; index < row->fields()->size(); ++index) {
    if (!row->fields()->Get(index)->key()) continue;
    std::vector<uint32_t> matches;
    for (uint32_t i = 0; i < sequence->size; ++i) {
      // Read through the row instead of resolving a path for each one.
      auto element = sequence->get(i);
      auto* object = std::get_if<Object>(&element.value);
      if (!object) return {};
      auto item = object->getField(index);
      // An omitted integer key still has its declared default.
      auto* value = std::get_if<int64_t>(&item.value);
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
    enum Rank:ubyte { Basic, Premium = 4 }
    table Row { id:int (key); score:int = 5; rank:Rank = Premium; }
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
  auto scorePath = row->append("score");
  auto rank = row->append("rank");
  auto unreachable = missing->append("[0].score");
  if (!scorePath || !rank || !unreachable) return 9;
  auto score = readScore(*document, *scorePath);
  auto absent = readScore(*document, *unreachable);
  auto wrong = readScore(*document, *rank);
  if (!score || score->stored || score->value != 5 || !absent || absent->value
      || wrong || wrong.error().code != ErrorCode::InvalidValue)
    return 14;

  // For this unsigned enum the descriptor index belongs to the schema
  // and the ordinal is a value, not a position in the list of names.
  auto index = rank->field().type()->index();
  auto value = document->get(*rank);
  if (index < 0 || !value) return 15;
  auto ordinal = std::get_if<uint64_t>(&value->value);
  auto definition =
      schema.enums()->Get(static_cast<flatbuffers::uoffset_t>(index));
  if (!ordinal || *ordinal > UINT8_MAX) return 16;
  auto member =
      definition->values()->LookupByKey(static_cast<int64_t>(*ordinal));
  if (!member || member->name()->string_view() != "Premium") return 17;

  const auto* data = parser.builder_.GetBufferPointer();
  ByteBuffer copy(data, data + parser.builder_.GetSize());
  auto foreign =
      resolvePath(*reflection::GetSchema(copy.data()), scorePath->text());
  if (!foreign) return 18;
  auto mismatch = readScore(*document, *foreign);
  if (mismatch || mismatch.error().code != ErrorCode::SchemaMismatch) return 19;

  // Only edit an unambiguous selection. Use the original verified view.
  auto parent = path->append("[" + std::to_string(defaults->front()) + "]");
  if (!parent) return 10;
  auto selected = parent->append("score");
  if (!selected || !selected->isDescendantOf(*parent)) return 20;
  auto update = PatchBuilder(document->schema(), parent->text())
                    .put(*selected, 7)
                    .finish();
  if (!update) return 11;
  flatbuffers::FlatBufferBuilder scratch;
  auto edited = editInto(scratch, *document, update->view());
  if (!edited) return 12;
  auto changed = readScore(*edited, *selected);
  return changed && changed->stored && changed->value == 7 ? 0 : 13;
}
