#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "BenchmarkMemory.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/idl.h"

namespace {
using namespace fbrequest;
using Result = std::expected<ByteBuffer, Error>;
void require(bool ok, std::string_view message) {
  if (!ok) {
    std::cerr << message << '\n';
    std::exit(EXIT_FAILURE);
  }
}
template <class T>
auto checked(T result) {
  if (!result) require(false, result.error().message);
  return std::move(*result);
}

struct Scenario {
  const char* name;
  std::vector<std::string> steps;
};

constexpr auto definitions = R"(
  table A { text:string; }
  table B { number:int; }
  union Pick { A, B }
  table Group { left:A; right:A; items:[int]; pick:Pick; }
  table Root { group:Group; data:[ubyte]; }
)";

const reflection::Schema& schema(flatbuffers::Parser& parser,
                                 std::string root) {
  require(parser.Parse(
              (std::string(definitions) + "root_type " + root + ";").c_str()),
          "schema");
  parser.Serialize();
  return *reflection::GetSchema(parser.builder_.GetBufferPointer());
}

struct Trial {
  const reflection::Schema& doc;
  const reflection::Schema& group;
  ByteBuffer input;

  // A benchmark-only prototype for a known, present table. Include the
  // extraction and the cost of turning the result back into a table put.
  Result grouped(RequestView local, EditOptions options) const {
    const auto* child = flatbuffers::GetAnyRoot(input.data())
                            ->GetPointer<const flatbuffers::Table*>(4);
    flatbuffers::FlatBufferBuilder b;
    b.Finish(flatbuffers::CopyTable(b, group, *group.root_table(), *child,
                                    options.useStringPooling));
    auto result =
        edit(group, {b.GetBufferPointer(), b.GetSize()}, local, options);
    if (!result) return result;
    auto replacement = checked(put(doc, "group", Value::table(*result)));
    return edit(doc, input, replacement.view(), options);
  }

  void run(const Scenario& scenario, size_t size, bool pooled) const {
    EditOptions options{.useStringPooling = pooled};
    std::string body;
    std::string rootBody;
    std::vector<Request> singles;
    for (auto step : scenario.steps) {
      if (!body.empty()) body += "; ";
      body += step;
      step.insert(step.find(' ') + 1, "group.");
      if (!rootBody.empty()) rootBody += "; ";
      rootBody += step;
      singles.push_back(checked(parse(doc, step)));
    }
    auto patch = checked(parse(doc, "patch group {" + body + "}"));
    auto ordered = checked(parse(doc, "patch {" + rootBody + "}"));
    auto local = checked(parse(group, "patch {" + body + "}"));
    auto sequential = [&] {
      std::span<const uint8_t> source = input;
      ByteBuffer current;
      for (const auto& step : singles) {
        current = checked(edit(doc, source, step.view(), options));
        source = current;
      }
      return current;
    };
    const auto expected = sequential();
    auto normalized = [&](const auto& bytes) {
      require(verifyBuffer(doc, bytes), "verification");
      return checked(copyBuffer(doc, bytes, {.useStringPooling = true}));
    };
    const auto reference = normalized(expected);
    auto measure = [&](const char* strategy, auto apply) {
      const auto result = apply();
      require(normalized(result) == reference, scenario.name);
      require(result.size() == expected.size(), "pooled output size");
      benchmark::beginSample();
      apply();
      auto memory = benchmark::endSample();
      constexpr int iterations = 20;
      auto start = std::chrono::steady_clock::now();
      for (int i = 0; i < iterations; ++i) apply();
      auto elapsed = std::chrono::duration<double, std::micro>(
          std::chrono::steady_clock::now() - start);
      std::cout << size << ',' << scenario.name << ',' << pooled << ','
                << strategy << ',' << elapsed.count() / iterations << ','
                << memory.temporary.bytes << ',' << memory.peak << ','
                << result.size() << '\n';
    };
    measure("sequential", sequential);
    measure("ordered",
            [&] { return checked(edit(doc, input, ordered.view(), options)); });
    measure("current",
            [&] { return checked(edit(doc, input, patch.view(), options)); });
    measure("grouped", [&] { return checked(grouped(local.view(), options)); });
  }

  void checkFailure() const {
    // A later refusal must take precedence over a missing deletion.
    std::string tail = "{delete items[99]; put items[9] 7}";
    EditOptions options;
    options.limits.maxVectorBytes = 39;
    auto missing = edit(doc, input, "delete group.items[99]", options);
    auto refused = edit(doc, input, "put group.items[9] 7", options);
    require(!missing && missing.error().code == ErrorCode::NotStored && !refused
                && refused.error().code == ErrorCode::ResourceLimit,
            "sequential failure");
    auto local = checked(parse(group, "patch " + tail));
    for (const auto& result : {edit(doc, input, "patch group " + tail, options),
                               grouped(local.view(), options)}) {
      require(!result && result.error().code == refused.error().code
                  && result.error().operations == std::vector<size_t>{1}
                  && result.error().path == "items[9]",
              "failure precedence and location");
    }
    options.limits.maxVectorBytes = 40;
    require(edit(doc, input, "put group.items[9] 7", options).has_value(),
            "exact vector budget");
    auto bounded = checked(parse(group, "patch {put items[9] 7}"));
    auto full =
        checked(edit(doc, input, "patch group {put items[9] 7}", options));
    auto isolated = checked(grouped(bounded.view(), options));
    require(
        checked(copyBuffer(doc, full)) == checked(copyBuffer(doc, isolated)),
        "exact grouped vector budget");
    // Charging all vectors in a replacement would reject an unchanged one.
    options.limits.maxVectorBytes = 0;
    auto text = checked(parse(group, R"(patch {put left.text "new"})"));
    auto actual =
        edit(doc, input, R"(patch group {put left.text "new"})", options);
    auto prototype = grouped(text.view(), options);
    require(actual && !prototype
                && prototype.error().code == ErrorCode::ResourceLimit,
            "replacement budget mismatch");
  }
};
}  // namespace

int main() {
  flatbuffers::Parser docParser, groupParser;
  const auto& doc = schema(docParser, "Root");
  const auto& group = schema(groupParser, "Group");
  std::cout << "bytes,scenario,pooled,strategy,mean_us,total_bytes,peak_bytes,"
               "output_bytes\n";
  for (size_t size : {64U, 4096U, 1048576U}) {
    flatbuffers::FlatBufferBuilder b;
    auto data = b.CreateVector(std::vector<uint8_t>(size, 42));
    auto start = b.StartTable();
    b.AddOffset(6, data);
    b.Finish(flatbuffers::Offset<flatbuffers::Table>(b.EndTable(start)));
    Trial trial{
        doc, group,
        checked(edit(
            doc, {b.GetBufferPointer(), b.GetSize()},
            R"(put group {left:{text:"one"},right:{text:"two"},items:[1,2,3,4]})"))};
    trial.checkFailure();
    for (const auto& scenario : std::vector<Scenario>{
             {"repeated",
              {R"(put left.text "alpha")", R"(put left.text "beta")",
               R"(put left.text "gamma")", R"(put left.text "two")"}},
             {"disjoint",
              {R"(put left {text:"same"})", R"(put right {text:"same"})"}},
             {"shift",
              {"delete items[0]", "put items[1] 22", "delete items[0]",
               "put items[1] 44"}},
             {"union",
              {R"(put pick.A {text:"alpha"})", "put pick.B {number:2}",
               R"(put pick.A {text:"two"})"}}}) {
      for (bool pooled : {false, true}) trial.run(scenario, size, pooled);
    }
  }
}
