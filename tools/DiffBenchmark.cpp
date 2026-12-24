#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

namespace {
using Clock = std::chrono::steady_clock;

// Element `id` of a vector. `revised` changes its contents and not its key.
std::string element(std::string_view field, size_t id, bool revised) {
  auto value = std::to_string(id * 2 + (revised ? 1 : 0));
  if (field == "numbers") return value;
  if (field == "names") return "\"name " + value + "\"";
  return "{id:" + std::to_string(id) + ",score:" + value
         + ",name:\"a name of ordinary length\"}";
}

std::string document(std::string_view field, size_t size,
                     std::string_view change, size_t count) {
  std::string out = "{" + std::string(field) + ":[";
  const auto stride = count ? size / count : size + 1;
  for (size_t i = 0; i < size; ++i) {
    const auto chosen = count && i % stride == stride / 2;
    if (chosen && change == "delete") continue;
    // Ids step by two, which leaves room for insertions in key order.
    out += element(field, i * 2, chosen && change == "change") + ",";
    if (chosen && change == "insert")
      out += element(field, i * 2 + 1, false) + ",";
  }
  return out + "]}";
}

double medianMicroseconds(auto run) {
  std::vector<double> times;
  const auto start = Clock::now();
  while (times.size() < 5
         || (times.size() < 101
             && Clock::now() - start < std::chrono::milliseconds(100))) {
    const auto before = Clock::now();
    if (!run()) std::exit(EXIT_FAILURE);
    times.push_back(
        std::chrono::duration<double, std::micro>(Clock::now() - before)
            .count());
  }
  std::ranges::sort(times);
  return times[times.size() / 2];
}
}  // namespace

int main() {
  constexpr auto kSchema =
      "table Row { id:int (key); score:int; name:string; } "
      "table Document { numbers:[int]; names:[string]; rows:[Row]; } "
      "root_type Document;";
  flatbuffers::Parser schemaParser;
  flatbuffers::Parser parser;
  if (!schemaParser.Parse(kSchema) || !parser.Parse(kSchema))
    return EXIT_FAILURE;
  schemaParser.Serialize();
  const auto& schema =
      *reflection::GetSchema(schemaParser.builder_.GetBufferPointer());
  const auto parse = [&](const std::string& json) {
    if (!parser.Parse(json.c_str())) std::exit(EXIT_FAILURE);
    const auto& builder = parser.builder_;
    return fbrequest::ByteBuffer(
        builder.GetBufferPointer(),
        builder.GetBufferPointer() + builder.GetSize());
  };
  std::cout << "field,elements,change,count,delta_bytes,replace_bytes,"
               "diff_us,apply_delta_us,apply_replace_us\n";
  const auto empty = parse("{}");
  for (std::string_view field : {"numbers", "names", "rows"})
    for (size_t size : {100U, 10000U}) {
      const auto before = parse(document(field, size, "none", 0));
      for (std::string_view change : {"change", "insert", "delete"})
        for (size_t count : {1U, 8U, 32U, 64U}) {
          const auto after = parse(document(field, size, change, count));
          const auto delta = fbrequest::diff(schema, before, after);
          // With nothing to edit, a diff writes the whole vector.
          const auto whole = fbrequest::diff(schema, empty, after);
          if (!delta || !whole) return EXIT_FAILURE;
          const auto apply = [&](const fbrequest::Request& request) {
            return medianMicroseconds([&] {
              return fbrequest::edit(schema, before, request.view())
                  .has_value();
            });
          };
          std::cout
              << field << ',' << size << ',' << change << ',' << count << ','
              << delta->bytes().size() << ',' << whole->bytes().size() << ','
              << medianMicroseconds([&] {
                   return fbrequest::diff(schema, before, after).has_value();
                 })
              << ',' << apply(*delta) << ',' << apply(*whole) << '\n';
        }
    }
}
