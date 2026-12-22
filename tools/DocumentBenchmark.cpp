#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

// Compiled into the library only when building benchmarks.
namespace fbrequest::detail {
extern thread_local size_t verificationPasses;
}

namespace {
constexpr int steps = 16;
constexpr int trials = 100;
void measure(size_t count, const char* scenario, bool reuse, size_t expected,
             auto run) {
  using fbrequest::detail::verificationPasses;
  if (!run()) std::exit(EXIT_FAILURE);
  std::array<double, 7> samples{};
  for (double& sample : samples) {
    verificationPasses = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < trials; ++i)
      if (!run()) std::exit(EXIT_FAILURE);
    const auto elapsed = std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start);
    if (verificationPasses != trials * expected) std::exit(EXIT_FAILURE);
    sample = elapsed.count() / trials;
  }
  std::ranges::sort(samples);
  std::cout << count << ',' << scenario << ',' << (reuse ? "view" : "span")
            << ',' << verificationPasses / trials << ','
            << samples[samples.size() / 2] << '\n';
}
// Keep source verification and schema construction out of the timed loop.
// Sparse rows store both end fields so the vtable still spans the schema.
void measureWidth(int width, bool dense, bool reverse = false) {
  using namespace fbrequest;
  std::string definition = "table Row {";
  for (int i = 0; i < width; ++i)
    definition += "x" + std::to_string(reverse ? width - 1 - i : i) + ":int;";
  definition += "} root_type Row;";
  flatbuffers::Parser parser;
  if (!parser.Parse(definition.c_str())) std::exit(EXIT_FAILURE);
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  flatbuffers::FlatBufferBuilder b;
  const auto start = b.StartTable();
  for (int i = 0; i < width; ++i)
    if (dense || i == 0 || i == width - 1)
      b.AddElement<int32_t>(static_cast<flatbuffers::voffset_t>(4 + 2 * i),
                            i + 1);
  b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
  auto view =
      DocumentView::fromBytes(schema, {b.GetBufferPointer(), b.GetSize()});
  auto change = put(schema, "x0", 42);
  if (!view || !change) std::exit(EXIT_FAILURE);
  if (dense && width == 1024) {
    PatchBuilder patch(schema);
    for (int i = 0; i < 64; ++i)
      patch.put("x" + std::to_string(17 + i * 15), i + 1);
    auto prepared = patch.finish();
    if (!prepared) std::exit(EXIT_FAILURE);
    measure(width, reverse ? "describe-reversed" : "describe-unpadded", true, 0,
            [&] { return describe(schema, prepared->view()).has_value(); });
    ByteBuffer bytes(view->bytes().begin(), view->bytes().end());
    measure(
        width, reverse ? "inplace-reversed" : "inplace-unpadded", true, 1, [&] {
          return editInPlace(schema, bytes, prepared->view()).value_or(false);
        });
    if (reverse) return;
  }
  measure(width, dense ? "dense-copy" : "sparse-copy", true, 0,
          [&] { return copyBuffer(*view).has_value(); });
  measure(width, dense ? "dense-edit" : "sparse-edit", true, 1,
          [&] { return edit(*view, change->view()).has_value(); });
}
// A flat patch alternating between a wide root and a wide child.
void measureNested() {
  using namespace fbrequest;
  std::string definition;
  for (std::string table : {"A", "B"}) {
    definition += "table " + table + " {";
    for (int i = 0; i < 1024; ++i)
      definition += "x" + std::to_string(i) + ":int;";
    definition += std::string("c:") + (table == "A" ? "B" : "A") + ";}";
  }
  definition += "root_type A;";
  flatbuffers::Parser parser;
  if (!parser.Parse(definition.c_str())) std::exit(EXIT_FAILURE);
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  PatchBuilder patch(schema);
  for (int i = 0; i < 64; ++i)
    patch.put((i % 2 ? "c.x" : "x") + std::to_string(17 + i * 15), i + 1);
  auto prepared = patch.finish();
  if (!prepared) std::exit(EXIT_FAILURE);
  measure(1024, "describe-nested", true, 0,
          [&] { return describe(schema, prepared->view()).has_value(); });
}
}  // namespace

int main() {
  using namespace fbrequest;
  flatbuffers::Parser parser;
  if (!parser.Parse("table Item { n:int; } table Root { items:[Item]; x:int; } "
                    "root_type Root;"))
    return EXIT_FAILURE;
  parser.Serialize();
  const auto& schema =
      *reflection::GetSchema(parser.builder_.GetBufferPointer());
  auto change = put(schema, "x", 42);
  if (!change) return EXIT_FAILURE;
  std::vector<Path> paths;
  for (int i = 0; i < steps; ++i)
    paths.push_back(
        resolvePath(schema, "items[" + std::to_string(i) + "].n").value());
  std::cout << "items,scenario,source,passes,loop_us\n";
  for (int width : {8, 64, 128, 256, 512, 1024})
    for (bool dense : {true, false}) measureWidth(width, dense);
  measureWidth(1024, true, true);
  measureNested();
  for (size_t count : {32u, 2048u}) {
    flatbuffers::FlatBufferBuilder b;
    std::vector<flatbuffers::Offset<flatbuffers::Table>> items;
    for (size_t i = 0; i < count; ++i) {
      auto start = b.StartTable();
      b.AddElement<int32_t>(4, static_cast<int32_t>(i));
      items.emplace_back(b.EndTable(start));
    }
    const auto list = b.CreateVector(items);
    const auto start = b.StartTable();
    b.AddOffset(4, list);
    b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
    const std::span<const uint8_t> input(b.GetBufferPointer(), b.GetSize());
    for (bool reuse : {false, true}) {
      measure(count, "read", reuse, reuse ? 1 : steps, [&] {
        std::optional<DocumentView> view;
        if (reuse) view = DocumentView::fromBytes(schema, input).value();
        for (int i = 0; i < steps; ++i) {
          auto result =
              view ? view->get(paths[i]) : fbrequest::get(paths[i], input);
          if (!result || std::get<int64_t>(result->value) != i) return false;
        }
        return true;
      });
      measure(count, "copy", reuse, reuse ? 1 : steps, [&] {
        std::optional<DocumentView> view;
        if (reuse) view = DocumentView::fromBytes(schema, input).value();
        for (int i = 0; i < steps; ++i) {
          auto result = view ? copyBuffer(*view) : copyBuffer(schema, input);
          if (!result) return false;
        }
        return true;
      });
      measure(count, "edit", reuse, reuse ? steps + 1 : steps * 2, [&] {
        flatbuffers::FlatBufferBuilder scratch[2];
        auto current = input;
        std::optional<DocumentView> view;
        if (reuse) view = DocumentView::fromBytes(schema, input).value();
        for (int i = 0; i < steps; ++i) {
          auto& dest = scratch[i % 2];
          if (view) {
            auto next = editInto(dest, *view, change->view());
            if (!next) return false;
            view = *next;
          } else {
            if (!editInto(dest, schema, current, change->view())) return false;
            current = {dest.GetBufferPointer(), dest.GetSize()};
          }
        }
        return true;
      });
    }
  }
}
