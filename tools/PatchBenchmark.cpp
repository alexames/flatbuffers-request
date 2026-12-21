#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "BenchmarkMemory.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

namespace fbrequest::detail {
extern thread_local uint64_t patchScratchBytes;
}

namespace {
uint64_t destinationBytes = 0;
std::string patch(std::string_view scenario, int count) {
  auto text = std::string("patch { ");
  for (int i = 0; i < count; ++i) {
    if (i) text += "; ";
    if (scenario == "sequential") {
      text += "delete data[0]";
      continue;
    }
    text += "put ";
    if (scenario == "vector") {
      text += "data[" + std::to_string(i) + "]";
    } else {
      if (scenario == "nested") text += "child.";
      text += scenario == "overlap" ? 'a' : "abcd"[i];
    }
    text += " " + std::to_string(i + 1);
  }
  return text + " }";
}

void measure(size_t size, std::string_view scenario, int count,
             std::string_view phase, auto run) {
  if (!run()) std::exit(EXIT_FAILURE);
  fbrequest::detail::patchScratchBytes = 0;
  destinationBytes = 0;
  benchmark::beginSample();
  if (!run()) std::exit(EXIT_FAILURE);
  const auto memory = benchmark::endSample();
  const auto scratch = fbrequest::detail::patchScratchBytes;
  const auto destination = destinationBytes;
  constexpr int trials = 20;
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < trials; ++i)
    if (!run()) std::exit(EXIT_FAILURE);
  const auto elapsed = std::chrono::duration<double, std::micro>(
      std::chrono::steady_clock::now() - start);
  std::cout << size << ',' << scenario << ',' << count << ',' << phase << ','
            << elapsed.count() / trials;
  for (const auto& c : {memory.temporary, memory.destination})
    std::cout << ',' << c.allocations << ',' << c.bytes << ',' << c.peak;
  std::cout << ',' << memory.temporary.bytes + memory.destination.bytes << ','
            << memory.peak << ',' << scratch << ',' << destination << '\n';
}
}  // namespace

int main() {
  // A known overlap checks that the executable intercepts both kinds of
  // allocation, and counts a combined peak independently of the totals.
  benchmark::Destination check;
  benchmark::beginSample();
  auto* temp = ::operator new(64);
  auto* dest = check.allocate(32);
  ::operator delete(temp);
  auto* next = check.allocate(16);
  check.deallocate(dest, 32);
  check.deallocate(next, 16);
  const auto sample = benchmark::endSample();
  if (sample.peak != 96 || sample.temporary.bytes != 64
      || sample.destination.bytes != 48 || sample.temporary.allocations != 1
      || sample.destination.allocations != 2)
    return EXIT_FAILURE;

  flatbuffers::Parser schemaBuilder;
  if (!schemaBuilder.Parse("table Child { a:int; b:int; c:int; d:int; } "
                           "table Document { a:int; b:int; c:int; d:int; "
                           "data:[ubyte]; child:Child; } root_type Document;"))
    return EXIT_FAILURE;
  schemaBuilder.Serialize();
  const auto& schema =
      *reflection::GetSchema(schemaBuilder.builder_.GetBufferPointer());
  std::cout << "bytes,scenario,operations,phase,mean_us,"
               "temporary_count,temporary_bytes,temporary_peak,"
               "destination_count,destination_bytes,destination_peak,"
               "total_bytes,peak_live_bytes,scratch_written,output_written\n";
  for (size_t size : {4096U, 1048576U}) {
    flatbuffers::FlatBufferBuilder source;
    const auto data = source.CreateVector(std::vector<uint8_t>(size, 1));
    const auto childStart = source.StartTable();
    for (flatbuffers::voffset_t offset : {4, 6, 8, 10})
      source.AddElement<int32_t>(offset, -1);
    const auto child =
        flatbuffers::Offset<flatbuffers::Table>(source.EndTable(childStart));
    const auto start = source.StartTable();
    source.AddOffset(12, data);
    source.AddOffset(14, child);
    source.Finish(
        flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
    if (!fbrequest::verifyBuffer(schema,
                                 {source.GetBufferPointer(), source.GetSize()}))
      return EXIT_FAILURE;
    const auto& root = *flatbuffers::GetAnyRoot(source.GetBufferPointer());
    for (std::string_view scenario :
         {"independent", "nested", "vector", "overlap", "sequential"}) {
      for (int count : {1, 2, 4}) {
        auto text = patch(scenario, count);
        measure(size, scenario, count, "parse",
                [&] { return fbrequest::parse(schema, text).has_value(); });
        const auto request = fbrequest::parse(schema, text);
        if (!request) return EXIT_FAILURE;
        measure(size, scenario, count, "apply", [&] {
          benchmark::Destination allocator;
          flatbuffers::FlatBufferBuilder output(1024, &allocator);
          auto result =
              fbrequest::tryApplyRequest(output, schema, root, request->view());
          if (result.outcome != fbrequest::ApplyOutcome::Applied) return false;
          fbrequest::finishBuffer(output, schema, result.root);
          destinationBytes = output.GetSize();
          return true;
        });
        if (scenario != "nested" && scenario != "sequential") continue;
        for (std::string_view phase :
             {"checked", "late-limit", "builder-limit"}) {
          fbrequest::EditOptions options{.limits =
                                             fbrequest::Limits::external()};
          if (phase == "late-limit")
            options.limits.maxOutputBytes = destinationBytes - 1;
          if (phase == "builder-limit") options.limits.maxBuilderBytes = 2048;
          measure(size, scenario, count, phase, [&] {
            benchmark::Destination allocator;
            flatbuffers::FlatBufferBuilder output(1024, &allocator);
            auto result = fbrequest::editInto(
                output, schema, {source.GetBufferPointer(), source.GetSize()},
                request->view(), options);
            destinationBytes = output.GetSize();
            if (phase == "checked") return result.has_value();
            return !result
                   && result.error().code == fbrequest::ErrorCode::ResourceLimit
                   && destinationBytes == 0;
          });
        }
      }
    }
  }
}
