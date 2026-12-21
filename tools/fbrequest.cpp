// Copyright 2026 Alexander Ames
//
// fbrequest -- apply put/patch/delete requests to FlatBuffers binaries.
//
// Reads a flatbuffer from a file or stdin, applies a reflection-driven request
// against the given schema, and writes the result to stdout, a file, or back
// to the input file in place.

#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ReplaceFile.hpp"
#include "cxxopts.hpp"
#include "fbrequest/FlatbufferRequest.hpp"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {

using Bytes = std::vector<uint8_t>;

// Exit codes: 0 success, 1 runtime failure, 2 usage error.
constexpr int kUsageError = 2;
constexpr int kRuntimeError = 1;

std::optional<Bytes> readStream(std::istream& in) {
  Bytes buf((std::istreambuf_iterator<char>(in)),
            std::istreambuf_iterator<char>());
  if (in.bad()) {
    return std::nullopt;
  }
  return buf;
}

std::optional<Bytes> readFile(const std::string& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    std::cerr << "fbrequest: cannot open input file: " << path << '\n';
    return std::nullopt;
  }
  return readStream(stream);
}

bool writeStream(std::ostream& out, const Bytes& bytes) {
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
  out.flush();
  return out.good();
}

bool writeFile(const std::string& path, const Bytes& bytes) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    std::cerr << "fbrequest: cannot open output file: " << path << '\n';
    return false;
  }
  return writeStream(stream, bytes);
}

// FlatBuffers are binary; keep the standard streams from translating bytes.
void setBinaryStdio() {
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
}

}  // namespace

int main(int argc, char** argv) {
  cxxopts::Options options(
      "fbrequest", "Apply a put/patch/delete request to a FlatBuffers binary.");
  // clang-format off
  options.add_options()
    ("s,schema", "Binary reflection schema (.bfbs) [required]",
     cxxopts::value<std::string>())
    ("o,output", "Write the result to FILE (default: stdout)",
     cxxopts::value<std::string>(), "FILE")
    ("ignore-missing", "Keep the original bytes for an absent standalone delete")
    ("i,in-place", "Modify the input file in place")
    ("h,help", "Show this help and exit")
    ("request", "The request, e.g. 'put player.health 100'",
     cxxopts::value<std::string>())
    ("input", "Input flatbuffer file ('-' or omitted reads stdin)",
     cxxopts::value<std::string>());
  // clang-format on
  options.parse_positional({"request", "input"});
  options.positional_help("REQUEST [INPUT]");
  options.show_positional_help();

  cxxopts::ParseResult args;
  try {
    args = options.parse(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "fbrequest: " << e.what() << "\n\n" << options.help() << '\n';
    return kUsageError;
  }

  if (args.count("help") != 0U) {
    std::cout << options.help() << '\n';
    return EXIT_SUCCESS;
  }
  if (args.count("schema") == 0U) {
    std::cerr << "fbrequest: --schema is required\n\n"
              << options.help() << '\n';
    return kUsageError;
  }
  if (args.count("request") == 0U) {
    std::cerr << "fbrequest: a REQUEST argument is required\n\n"
              << options.help() << '\n';
    return kUsageError;
  }

  const auto request = args["request"].as<std::string>();
  const bool inPlace = args.count("in-place") != 0U;
  const bool haveOutput = args.count("output") != 0U;
  const bool haveInputFile =
      args.count("input") != 0U && args["input"].as<std::string>() != "-";

  if (inPlace && haveOutput) {
    std::cerr << "fbrequest: --in-place cannot be combined with --output\n";
    return kUsageError;
  }
  if (inPlace && !haveInputFile) {
    std::cerr << "fbrequest: --in-place requires an input file (not stdin)\n";
    return kUsageError;
  }

  // Load and verify the reflection schema.
  auto schemaBytes = readFile(args["schema"].as<std::string>());
  if (!schemaBytes) {
    return kRuntimeError;
  }
  const auto owner =
      fbrequest::SchemaBuffer::fromBytes(std::move(*schemaBytes));
  if (!owner) {
    std::cerr << "fbrequest: " << owner.error().message << ": "
              << args["schema"].as<std::string>() << '\n';
    return kRuntimeError;
  }

  // Load the input flatbuffer (file or stdin).
  std::optional<Bytes> input;
  if (haveInputFile) {
    input = readFile(args["input"].as<std::string>());
  } else {
    setBinaryStdio();
    input = readStream(std::cin);
  }
  if (!input) {
    std::cerr << "fbrequest: failed to read input\n";
    return kRuntimeError;
  }

  const auto parsed = fbrequest::parse(owner->schema(), request);
  const auto edited =
      parsed ? fbrequest::edit(owner->schema(), *input, parsed->view())
             : std::expected<Bytes, fbrequest::Error>{
                   std::unexpected(parsed.error())};
  const bool keepInput =
      !edited && args.count("ignore-missing") != 0U && parsed
      && parsed->operation() == fbrequest::Operation::Delete
      && edited.error().code == fbrequest::ErrorCode::NotStored;
  if (!edited && !keepInput) {
    const auto& error = edited.error();
    std::cerr << "fbrequest: " << fbrequest::toString(error.code) << ": "
              << error.message;
    if (error.position) std::cerr << " at byte " << *error.position;
    if (!error.path.empty()) std::cerr << " (" << error.path << ")";
    for (auto index : error.operations)
      std::cerr << " in operation[" << index << "]";
    std::cerr << '\n';
    return kRuntimeError;
  }
  if (keepInput && inPlace) return EXIT_SUCCESS;
  const auto& result = keepInput ? *input : *edited;

  // Write the result: in place, to a file, or to stdout.
  if (inPlace || haveOutput) {
    const auto path = args[inPlace ? "input" : "output"].as<std::string>();
    std::error_code error;
    // equivalent requires two existing paths on some standard libraries.
    const bool replace =
        inPlace
        || (haveInputFile && std::filesystem::exists(path, error)
            && std::filesystem::equivalent(args["input"].as<std::string>(),
                                           path, error));
    if (error) {
      std::cerr << "fbrequest: cannot check output file: " << error.message()
                << '\n';
      return kRuntimeError;
    }
    if (replace) {
      if (auto failure = fbrequest::cli::replaceInPlace(path, result)) {
        std::cerr << "fbrequest: cannot replace " << path << ": "
                  << failure.message() << '\n';
        return kRuntimeError;
      }
      return EXIT_SUCCESS;
    }
    return writeFile(path, result) ? EXIT_SUCCESS : kRuntimeError;
  }
  setBinaryStdio();
  if (!writeStream(std::cout, result)) {
    std::cerr << "fbrequest: failed to write to stdout\n";
    return kRuntimeError;
  }
  return EXIT_SUCCESS;
}
