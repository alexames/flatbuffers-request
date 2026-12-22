// Copyright 2026 Alexander Ames
//
// fbrequest -- apply put/insert/patch/delete requests to FlatBuffers binaries.
//
// Reads a flatbuffer from a file or stdin, applies a reflection-driven request
// against the given schema, and writes the result to stdout, a file, or back
// to the input file in place.

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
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

struct Budgets {
  fbrequest::Limits limits{};
  size_t file = FLATBUFFERS_MAX_BUFFER_SIZE - 1;
  size_t document = FLATBUFFERS_MAX_BUFFER_SIZE - 1;
};

std::optional<Budgets> budgets(const cxxopts::ParseResult& args) {
  Budgets result;
  if (args["external-limits"].as<bool>()) {
    result.limits = fbrequest::Limits::external();
    result.file = result.document = result.limits.maxOutputBytes;
  }
  auto set = [&](const char* option, size_t& value) {
    if (!args.count(option)) return true;
    const auto text = args[option].as<std::string>();
    const auto* end = text.data() + text.size();
    auto parsed = std::from_chars(text.data(), end, value);
    return args.count(option) == 1 && parsed.ec == std::errc{}
           && parsed.ptr == end && value < FLATBUFFERS_MAX_BUFFER_SIZE;
  };
  if (!set("max-file-bytes", result.file)
      || !set("max-document-bytes", result.document)
      || !set("max-request-bytes", result.limits.maxRequestBytes)
      || !set("max-description-bytes", result.limits.maxDescriptionBytes)
      || !set("max-output-bytes", result.limits.maxOutputBytes))
    return {};
  if (args.count("max-builder-bytes")
      && !set("max-builder-bytes", result.limits.maxBuilderBytes.emplace()))
    return {};
  return result;
}

// Report failures to the caller, which prints them once and can keep a
// request file's limit failure distinct from an unreadable file.
using ReadResult = std::expected<Bytes, fbrequest::Error>;

ReadResult readStream(std::istream& in, size_t limit) {
  Bytes buf;
  std::array<char, 8192> chunk;
  for (;;) {
    const auto left = limit - buf.size();
    in.read(chunk.data(),
            static_cast<std::streamsize>(std::min(left + 1, chunk.size())));
    const auto n = static_cast<size_t>(in.gcount());
    if (n > left)
      return std::unexpected(fbrequest::Error{
          fbrequest::ErrorCode::ResourceLimit, "input exceeds byte limit"});
    if (in.bad() || (in.fail() && !in.eof()))
      return std::unexpected(fbrequest::Error{
          fbrequest::ErrorCode::InvalidArgument, "failed to read input"});
    buf.insert(buf.end(), chunk.data(), chunk.data() + n);
    if (in.eof()) return buf;
  }
}

ReadResult readFile(const std::string& path, size_t limit) {
  std::ifstream stream(path, std::ios::binary);
  ReadResult result = std::unexpected(fbrequest::Error{
      fbrequest::ErrorCode::InvalidArgument, "cannot open input file"});
  if (stream) result = readStream(stream, limit);
  if (!result) result.error().path = path;
  return result;
}

void report(const fbrequest::Error& error) {
  std::cerr << "fbrequest: " << fbrequest::toString(error) << '\n';
}

std::expected<fbrequest::Request, fbrequest::Error> loadRequest(
    const reflection::Schema& schema, const std::string& argument,
    bool textFile, const std::optional<std::string>& replayId,
    const Budgets& budget) {
  if (!textFile && !replayId)
    return fbrequest::parse(schema, argument, budget.limits);
  const auto bytes = readFile(
      argument, textFile ? std::min(budget.file, budget.limits.maxRequestBytes)
                         : budget.file);
  if (!bytes) return std::unexpected(std::move(bytes.error()));
  if (bytes->empty())
    return std::unexpected(fbrequest::Error{
        fbrequest::ErrorCode::InvalidRequest, "empty request file"});
  if (replayId) {
    auto view = fbrequest::readBound(*bytes, *replayId);
    if (!view) return std::unexpected(view.error());
    if (view->bytes().size() > budget.limits.maxRequestBytes)
      return std::unexpected(
          fbrequest::Error{fbrequest::ErrorCode::ResourceLimit,
                           "serialized request exceeds byte limit"});
    return fbrequest::Request(*view);
  }
  return fbrequest::parse(
      schema, {reinterpret_cast<const char*>(bytes->data()), bytes->size()},
      budget.limits);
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
  auto resolved = fbrequest::resolvePathChecked(schema, path);
  if (!resolved) {
    std::cerr << "fbrequest: " << fbrequest::toString(resolved.error()) << '\n';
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
    ("external-limits", "Use the small external request preset and 4 MiB input caps")
    ("max-file-bytes", "Limit each file read, including the schema", cxxopts::value<std::string>(), "N")
    ("max-document-bytes", "Limit document bytes from stdin or file", cxxopts::value<std::string>(), "N")
    ("max-request-bytes", "Limit text and serialized request bytes", cxxopts::value<std::string>(), "N")
    ("max-description-bytes", "Limit formatted description bytes before the newline", cxxopts::value<std::string>(), "N")
    ("max-output-bytes", "Limit binary output, including passthrough", cxxopts::value<std::string>(), "N")
    ("max-builder-bytes", "Limit live builder and offset storage for edits and descriptions", cxxopts::value<std::string>(), "N")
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

  for (const auto* flag : {"in-place", "get", "exists", "ignore-missing",
                           "request-file", "external-limits", "help"}) {
    if (args.count(flag) > 1U) {
      std::cerr << "fbrequest: repeated option --" << flag << '\n';
      return kUsageError;
    }
  }
  if (args["help"].as<bool>()) {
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
  const bool inPlace = args["in-place"].as<bool>();
  const bool haveOutput = args.count("output") != 0U;
  const bool haveInputFile =
      args.count("input") != 0U && args["input"].as<std::string>() != "-";

  const bool get = args["get"].as<bool>();
  const bool exists = args["exists"].as<bool>();
  const bool textFile = args["request-file"].as<bool>();
  const bool bind = args.count("bind") != 0U;
  const bool describe = args.count("describe") != 0U;
  const bool ignoreMissing = args["ignore-missing"].as<bool>();
  const bool requestOnly = bind || describe;
  if (requestOnly
      && (args.count("bind") + args.count("describe") != 1U
          || args.count("replay") || args.count("input") || ignoreMissing
          || inPlace || get || exists || (describe && (textFile || haveOutput))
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

  const auto budget = budgets(args);
  if (!budget || ((get || exists || describe) && args.count("max-output-bytes"))
      || ((get || exists || bind) && args.count("max-builder-bytes"))
      || (!describe && args.count("max-description-bytes"))
      || ((get || exists) && args.count("max-request-bytes"))
      || (requestOnly && args.count("max-document-bytes"))) {
    std::cerr << "fbrequest: invalid, repeated or inapplicable limit option\n";
    return kUsageError;
  }
  // Load and verify the reflection schema.
  const auto schemaPath = args["schema"].as<std::string>();
  auto schemaBytes = readFile(schemaPath, budget->file);
  if (!schemaBytes) {
    report(schemaBytes.error());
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
    ReadResult read;
    if (haveInputFile) {
      read = readFile(args["input"].as<std::string>(),
                      std::min(budget->file, budget->document));
    } else {
      setBinaryStdio();
      read = readStream(std::cin, budget->document);
    }
    if (!read) {
      report(read.error());
      return kRuntimeError;
    }
    input = std::move(*read);
    if (get || exists) return inspect(owner->schema(), *input, request, exists);
  }

  const auto parsed =
      loadRequest(owner->schema(), request, textFile, replayId, *budget);
  if (!parsed) {
    std::cerr << "fbrequest: " << fbrequest::toString(parsed.error()) << '\n';
    return kRuntimeError;
  }
  if (describe) {
    auto description =
        fbrequest::describe(owner->schema(), parsed->view(), budget->limits);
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
           : fbrequest::edit(owner->schema(), *input, parsed->view(),
                             {.limits = budget->limits});
  const bool keepInput =
      !edited && ignoreMissing
      && parsed->operation() == fbrequest::Operation::Delete
      && edited.error().code == fbrequest::ErrorCode::NotStored;
  if (!edited && !keepInput) {
    std::cerr << "fbrequest: " << fbrequest::toString(edited.error()) << '\n';
    return kRuntimeError;
  }
  const auto& result = keepInput ? *input : *edited;
  if (result.size() > budget->limits.maxOutputBytes) {
    std::cerr << "fbrequest: ResourceLimit: output exceeds byte limit\n";
    return kRuntimeError;
  }
  if (keepInput && inPlace) return EXIT_SUCCESS;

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
