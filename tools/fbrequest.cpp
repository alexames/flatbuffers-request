// Copyright 2026 Alexander Ames
//
// fbrequest -- apply put/insert/patch/delete requests to FlatBuffers binaries.
//
// Reads a flatbuffer from a file or stdin, applies a reflection-driven request
// against the given schema, and writes the result to stdout, a file, or back
// to the input file in place.

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ReplaceFile.hpp"
#include "cxxopts.hpp"
#include "fbrequest/FlatbufferRequest.hpp"
#include "flatbuffers/util.h"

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

std::expected<fbrequest::Request, fbrequest::Error> loadRequest(
    const reflection::Schema& schema, const std::string& argument,
    bool textFile, const std::optional<std::string>& replayId) {
  if (!textFile && !replayId) return fbrequest::parse(schema, argument);
  const auto bytes = readFile(argument);
  if (!bytes || bytes->empty()) {
    return std::unexpected(
        fbrequest::Error{fbrequest::ErrorCode::InvalidRequest,
                         "empty or unreadable request file"});
  }
  if (replayId) {
    auto view = fbrequest::readBound(*bytes, *replayId);
    if (!view) return std::unexpected(view.error());
    return fbrequest::Request(*view);
  }
  return fbrequest::parse(
      schema, {reinterpret_cast<const char*>(bytes->data()), bytes->size()});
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

// Stage a complete line so an invalid string never leaves partial JSON.
bool appendValue(const fbrequest::ReadResult& result, reflection::BaseType type,
                 std::string& out) {
  return std::visit(
      [&]<typename T>(T value) {
        if constexpr (std::is_same_v<T, std::monostate>)
          out += "null";
        else if constexpr (std::is_same_v<T, bool>)
          out += value ? "true" : "false";
        else if constexpr (std::is_same_v<T, double>) {
          if (!std::isfinite(value)) {
            out += std::isnan(value) ? "\"nan\""
                   : value < 0       ? "\"-inf\""
                                     : "\"inf\"";
          } else {
            char buf[64];
            const auto end = type == reflection::Float
                                 ? std::to_chars(buf, buf + sizeof(buf),
                                                 static_cast<float>(value),
                                                 std::chars_format::general)
                                 : std::to_chars(buf, buf + sizeof(buf), value,
                                                 std::chars_format::general);
            if (end.ec != std::errc{}) return false;
            out.append(buf, end.ptr);
          }
        } else if constexpr (std::is_same_v<T, std::string_view>) {
          return flatbuffers::EscapeString(value.data(), value.size(), &out,
                                           false, false);
        } else if constexpr (std::is_same_v<T, fbrequest::Sequence>) {
          out += "{\"size\":" + std::to_string(value.size) + "}";
        } else if constexpr (std::is_same_v<T, fbrequest::Object>) {
          out += "{\"object\":\"" + value.definition->name()->str() + "\"}";
        } else
          out += std::to_string(value);
        return true;
      },
      result.value);
}

int inspect(const reflection::Schema& schema, const Bytes& input,
            std::string_view path, bool presenceOnly) {
  auto resolved = fbrequest::resolvePath(schema, path);
  if (!resolved) {
    // Only probe prefixes on errors. Bound extra work for very long paths.
    auto end = path.find('.');
    for (size_t probes = 0; end != std::string_view::npos; ++probes) {
      if (probes == 64) {
        end = std::string_view::npos;
        break;
      }
      if (!fbrequest::resolvePath(schema, path.substr(0, end))) break;
      end = path.find('.', end + 1);
    }
    fbrequest::Error error{fbrequest::ErrorCode::InvalidPath, "unknown path"};
    error.path = path.substr(0, end);
    std::cerr << "fbrequest: " << fbrequest::toString(error) << '\n';
    return kRuntimeError;
  }
  auto result = fbrequest::get(*resolved, input);
  if (!result) {
    std::cerr << "fbrequest: " << fbrequest::toString(result.error()) << '\n';
    return kRuntimeError;
  }
  std::string line = result->stored ? "true" : "false";
  if (!presenceOnly) {
    line = "{\"stored\":" + line + ",\"value\":";
    if (!appendValue(*result, resolved->type(), line)) {
      std::cerr << "fbrequest: cannot represent value as JSON\n";
      return kRuntimeError;
    }
    if (result->activeMember)
      line +=
          ",\"activeMember\":\"" + result->activeMember->name()->str() + "\"";
    line += '}';
  }
  std::cout << line << '\n' << std::flush;
  if (!std::cout) {
    std::cerr << "fbrequest: failed to write to stdout\n";
    return kRuntimeError;
  }
  return EXIT_SUCCESS;
}

}  // namespace

int main(int argc, char** argv) {
  cxxopts::Options options("fbrequest",
                           "Inspect or edit a FlatBuffers binary.");
  // clang-format off
  options.add_options()
    ("s,schema", "Binary reflection schema (.bfbs) [required]",
     cxxopts::value<std::string>())
    ("request-file", "Read REQUEST as a file containing one text operation")
    ("bind", "Save a text request as a binary envelope with this schema ID",
     cxxopts::value<std::string>(), "ID")
    ("describe", "Format a bound request file with this expected schema ID",
     cxxopts::value<std::string>(), "ID")
    ("replay", "Read REQUEST as a bound request file and require this schema ID",
     cxxopts::value<std::string>(), "ID")
    ("get", "Read PATH and print its presence and value as JSON")
    ("exists", "Print true or false for storage at PATH")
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
  options.positional_help("REQUEST|PATH [INPUT]");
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
  if (!args.unmatched().empty()) {
    std::cerr << "fbrequest: unexpected argument '" << args.unmatched().front()
              << "' (expected one REQUEST or a PATH with --get/--exists, "
                 "and at most one INPUT)\n";
    return kUsageError;
  }
  if (args.count("schema") == 0U) {
    std::cerr << "fbrequest: --schema is required\n\n"
              << options.help() << '\n';
    return kUsageError;
  }
  if (args.count("request") == 0U) {
    std::cerr << "fbrequest: a REQUEST or PATH argument is required\n\n"
              << options.help() << '\n';
    return kUsageError;
  }

  const auto request = args["request"].as<std::string>();
  const bool inPlace = args.count("in-place") != 0U;
  const bool haveOutput = args.count("output") != 0U;
  const bool haveInputFile =
      args.count("input") != 0U && args["input"].as<std::string>() != "-";

  const bool get = args.count("get") != 0U;
  const bool exists = args.count("exists") != 0U;
  const bool textFile = args.count("request-file") != 0U;
  const bool bind = args.count("bind") != 0U;
  const bool describe = args.count("describe") != 0U;
  const bool requestOnly = bind || describe;
  if (requestOnly
      && (args.count("bind") + args.count("describe") != 1U
          || args.count("replay") || args.count("input")
          || args.count("ignore-missing") || inPlace || get || exists
          || (describe && (textFile || haveOutput))
          || args[bind ? "bind" : "describe"].as<std::string>().empty())) {
    std::cerr << "fbrequest: --bind or --describe requires one nonempty ID and "
                 "no document or edit options\n";
    return kUsageError;
  }
  std::optional<std::string> replayId;
  if (args.count("replay")) replayId = args["replay"].as<std::string>();
  if (describe) replayId = args["describe"].as<std::string>();
  if ((textFile || replayId)
      && (get || exists || request == "-" || request.empty()
          || (replayId
              && (textFile || replayId->empty()
                  || args.count("replay") > 1U)))) {
    std::cerr
        << "fbrequest: choose --request-file, --describe ID or --replay ID "
           "with a request "
           "filename and no read mode. Stdin is reserved for the document\n";
    return kUsageError;
  }
  const bool ignoreMissing = args.count("ignore-missing") != 0U;
  if ((get && exists)
      || ((get || exists) && (inPlace || haveOutput || ignoreMissing))) {
    std::cerr << "fbrequest: choose one read mode without --output, --in-place "
                 "or --ignore-missing\n";
    return kUsageError;
  }
  if (inPlace && haveOutput) {
    std::cerr << "fbrequest: --in-place cannot be combined with --output\n";
    return kUsageError;
  }
  if (inPlace && !haveInputFile) {
    std::cerr << "fbrequest: --in-place requires an input file (not stdin)\n";
    return kUsageError;
  }

  // Load and verify the reflection schema.
  const auto schemaPath = args["schema"].as<std::string>();
  auto schemaBytes = readFile(schemaPath);
  if (!schemaBytes) {
    return kRuntimeError;
  }
  const auto owner =
      fbrequest::SchemaBuffer::fromBytes(std::move(*schemaBytes));
  if (!owner) {
    std::cerr << "fbrequest: " << fbrequest::toString(owner.error()) << ": "
              << args["schema"].as<std::string>() << '\n';
    return kRuntimeError;
  }

  // Request-only modes never read a document, even from stdin.
  std::optional<Bytes> input;
  if (!requestOnly) {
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
    if (get || exists) return inspect(owner->schema(), *input, request, exists);
  }

  const auto parsed = loadRequest(owner->schema(), request, textFile, replayId);
  if (!parsed) {
    std::cerr << "fbrequest: " << fbrequest::toString(parsed.error()) << '\n';
    return kRuntimeError;
  }
  if (describe) {
    auto description = fbrequest::describe(owner->schema(), parsed->view());
    if (!description) {
      std::cerr << "fbrequest: " << fbrequest::toString(description.error())
                << '\n';
      return kRuntimeError;
    }
    std::cout << description->format() << '\n' << std::flush;
    if (!std::cout) {
      std::cerr << "fbrequest: failed to write to stdout\n";
      return kRuntimeError;
    }
    return EXIT_SUCCESS;
  }
  const auto edited =
      bind ? fbrequest::bindSchema(parsed->view(),
                                   args["bind"].as<std::string>())
           : fbrequest::edit(owner->schema(), *input, parsed->view());
  const bool keepInput =
      !edited && ignoreMissing
      && parsed->operation() == fbrequest::Operation::Delete
      && edited.error().code == fbrequest::ErrorCode::NotStored;
  if (!edited && !keepInput) {
    std::cerr << "fbrequest: " << fbrequest::toString(edited.error()) << '\n';
    return kRuntimeError;
  }
  if (keepInput && inPlace) return EXIT_SUCCESS;
  const auto& result = keepInput ? *input : *edited;

  // Write the result: in place, to a file, or to stdout.
  if (inPlace || haveOutput) {
    const auto path = args[inPlace ? "input" : "output"].as<std::string>();
    std::error_code error;
    const bool existing = std::filesystem::exists(path, error);
    if (existing && std::filesystem::equivalent(schemaPath, path, error)) {
      std::cerr << "fbrequest: output would overwrite the schema file\n";
      return kUsageError;
    }
    if (error) {
      std::cerr << "fbrequest: cannot check schema file: " << error.message()
                << '\n';
      return kRuntimeError;
    }
    if ((textFile || replayId) && existing
        && std::filesystem::equivalent(request, path, error)) {
      std::cerr << "fbrequest: output would overwrite the request file\n";
      return kUsageError;
    }
    if (error) {
      std::cerr << "fbrequest: cannot check request file: " << error.message()
                << '\n';
      return kRuntimeError;
    }
    // equivalent requires two existing paths on some standard libraries.
    const bool replace = inPlace
                         || (haveInputFile && existing
                             && std::filesystem::equivalent(
                                 args["input"].as<std::string>(), path, error));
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
