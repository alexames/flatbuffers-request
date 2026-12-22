#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

// One root scalar put on documents holding a vector of keyed tables, timed
// as a rebuild, in place, and as verification alone.
namespace {
constexpr int batches = 15;

double medianMicros(int iterations, auto run) {
  std::vector<double> samples;
  for (int batch = 0; batch < batches; ++batch) {
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < iterations; ++i)
      if (!run()) std::exit(EXIT_FAILURE);
    samples.push_back(std::chrono::duration<double, std::micro>(
                          std::chrono::steady_clock::now() - start)
                          .count()
                      / iterations);
  }
  std::ranges::sort(samples);
  return samples[batches / 2];
}
}  // namespace

int main() {
  using namespace fbrequest;
  flatbuffers::IDLOptions options;
  options.binary_schema_builtins = true;
  flatbuffers::Parser parser(options);
  if (!parser.Parse("table Item { id:int (key); value:int; } "
                    "table Root { i32:int; items:[Item]; } root_type Root;"))
    return EXIT_FAILURE;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto request = parse(schema, "put i32 7");
  if (!request) return EXIT_FAILURE;
  std::cout << "rows,bytes,edit_us,in_place_us,verify_us\n";
  for (int rows : {0, 1000, 40000}) {
    std::string json = "{i32: 1, items: [";
    for (int i = 0; i < rows; ++i)
      json += "{id: " + std::to_string(i) + ", value: 1},";
    json += "]}";
    flatbuffers::Parser documents;
    if (!documents.Parse("table Item { id:int (key); value:int; } "
                         "table Root { i32:int; items:[Item]; } "
                         "root_type Root;")
        || !documents.ParseJson(json.c_str()))
      return EXIT_FAILURE;
    const auto* data = documents.builder_.GetBufferPointer();
    const ByteBuffer document(data, data + documents.builder_.GetSize());
    auto mutable_ = document;
    const int iterations = rows > 10000 ? 5 : 50;
    const auto rebuild = medianMicros(iterations, [&] {
      return edit(schema, document, request->view()).has_value();
    });
    const auto inPlace = medianMicros(iterations, [&] {
      return editInPlace(schema, mutable_, request->view()).value_or(false);
    });
    const auto verify = medianMicros(iterations, [&] {
      return DocumentView::fromBytes(schema, document).has_value();
    });
    std::cout << rows << ',' << document.size() << ',' << rebuild << ','
              << inPlace << ',' << verify << '\n';
  }
}
