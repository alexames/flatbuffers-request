#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

namespace {
class CountingAllocator final : public flatbuffers::Allocator {
 public:
  size_t bytes = 0;
  uint8_t* allocate(size_t size) override {
    bytes += size;
    return new uint8_t[size];
  }
  void deallocate(uint8_t* data, size_t) override { delete[] data; }
};
}  // namespace

int main() {
  flatbuffers::Parser schemaBuilder;
  if (!schemaBuilder.Parse("table Document { a:int; b:int; c:int; d:int; "
                           "data:[ubyte]; } root_type Document;"))
    return EXIT_FAILURE;
  schemaBuilder.Serialize();
  const auto* schema =
      reflection::GetSchema(schemaBuilder.builder_.GetBufferPointer());
  std::cout
      << "bytes,scenario,operations,mean_us,destination_allocated_bytes\n";
  for (size_t size : {4096U, 1048576U}) {
    flatbuffers::FlatBufferBuilder source;
    const auto data = source.CreateVector(std::vector<uint8_t>(size, 1));
    const auto start = source.StartTable();
    source.AddOffset(12, data);
    source.Finish(
        flatbuffers::Offset<flatbuffers::Table>(source.EndTable(start)));
    for (auto scenario :
         {std::string_view("independent"), std::string_view("overlap"),
          std::string_view("sequential")}) {
      for (int count : {1, 2, 4}) {
        auto text = std::string("patch { ");
        for (int i = 0; i < count; ++i) {
          if (i) text += "; ";
          if (scenario == "sequential")
            text += "delete data[0]";
          else {
            text += "put ";
            text += scenario == "overlap" ? 'a' : "abcd"[i];
            text += ' ';
            text += std::to_string(i + 1);
          }
        }
        text += " }";
        const auto request = fbrequest::parseFlatbufferRequest(schema, text);
        if (!request) return EXIT_FAILURE;
        CountingAllocator allocations;
        constexpr int trials = 20;
        const auto before = std::chrono::steady_clock::now();
        for (int i = 0; i < trials; ++i) {
          flatbuffers::FlatBufferBuilder output(1024, &allocations);
          auto result = fbrequest::tryApplyRequest(
              output, schema,
              flatbuffers::GetAnyRoot(source.GetBufferPointer()),
              fbrequest::wire::GetRequest(request->data()));
          if (result.outcome != fbrequest::ApplyOutcome::Applied)
            return EXIT_FAILURE;
          fbrequest::finishBuffer(output, *schema, result.root);
        }
        const auto elapsed = std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - before);
        std::cout << size << ',' << scenario << ',' << count << ','
                  << elapsed.count() / trials << ','
                  << allocations.bytes / trials << '\n';
      }
    }
  }
}
