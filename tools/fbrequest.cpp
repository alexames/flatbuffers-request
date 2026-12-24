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
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ReadJson.hpp"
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

int inspect(const reflection::Schema& schema, const Bytes& input,
            std::string_view path, bool presenceOnly, size_t limit) {
  const auto fail = [](const fbrequest::Error& error) {
    report(error);
    return kRuntimeError;
  };
  auto resolved = fbrequest::resolvePath(schema, path);
  if (!resolved) return fail(resolved.error());
  auto result = fbrequest::get(*resolved, input);
  if (!result) return fail(result.error());
  std::string line = result->stored ? "true" : "false";
  if (!presenceOnly) {
    // Stage a complete line so a failure never leaves partial JSON.
    fbrequest::cli::ReadJson json(limit);
    const auto status = json.appendResult(*result, resolved->type());
    if (!status) return fail(status.error());
    line = json.text();
  }
  std::cout << line << '\n' << std::flush;
  if (!std::cout) {
    std::cerr << "fbrequest: failed to write to stdout\n";
    return kRuntimeError;
  }
  return EXIT_SUCCESS;
}

// Compare two documents. Errors in one of them name its file.
std::expected<fbrequest::Request, fbrequest::Error> diffFiles(
    const reflection::Schema& schema, const Bytes& before,
    const std::string& beforePath, const Bytes& after,
    const std::string& afterPath, const fbrequest::Limits& limits) {
  const auto view = [&](const Bytes& bytes, const std::string& path) {
    auto result = fbrequest::DocumentView::fromBytes(schema, bytes);
    if (!result) result.error().path = path == "-" ? "stdin" : path;
    return result;
  };
  const auto from = view(before, beforePath);
  if (!from) return std::unexpected(from.error());
  const auto to = view(after, afterPath);
  if (!to) return std::unexpected(to.error());
  return fbrequest::diff(*from, *to, {.limits = limits});
}

// Format a diff as a line of text that gives the same result. Some values,
// such as NaN payloads, have no exact spelling, so apply the text to be sure.
std::expected<Bytes, fbrequest::Error> formatDiff(
    const reflection::Schema& schema, const Bytes& before, const Bytes& after,
    fbrequest::RequestView request, const fbrequest::Limits& limits) {
  const auto description = fbrequest::describe(schema, request, limits);
  if (!description) {
    // Text cannot name the root, which a diff puts as a last resort.
    if (description.error().code == fbrequest::ErrorCode::InvalidPath)
      return std::unexpected(
          fbrequest::Error{fbrequest::ErrorCode::InvalidPath,
                           "the whole document has to be replaced"});
    return std::unexpected(description.error());
  }
  // A request file includes the newline, so count it towards the limits.
  const auto line = description->format() + '\n';
  const auto edited = fbrequest::edit(schema, before, line, {.limits = limits});
  if (!edited) return std::unexpected(edited.error());
  const auto rest = fbrequest::diff(schema, *edited, after, {.limits = limits});
  if (!rest) return std::unexpected(rest.error());
  const auto left = fbrequest::describe(schema, rest->view(), limits);
  if (!left || !left->children.empty()) {
    fbrequest::Error error{fbrequest::ErrorCode::InvalidValue,
                           "a changed value has no exact text form"};
    if (left) error.path = left->children.front().path;
    return std::unexpected(std::move(error));
  }
  return Bytes(line.begin(), line.end());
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
    ("max-description-bytes", "Limit --describe or --diff text or --get JSON bytes before the newline", cxxopts::value<std::string>(), "N")
    ("max-output-bytes", "Limit output, including passthrough and --diff text", cxxopts::value<std::string>(), "N")
    ("max-builder-bytes", "Limit live builder and offset storage for edits, diffs and descriptions", cxxopts::value<std::string>(), "N")
    ("bind", "Save a text request or a --diff as a binary envelope with this schema ID",
     cxxopts::value<std::string>(), "ID")
    ("describe", "Format a bound request file with this expected schema ID",
     cxxopts::value<std::string>(), "ID")
    ("replay", "Read REQUEST as a bound request file and require this schema ID",
     cxxopts::value<std::string>(), "ID")
    ("diff", "Compare two documents and write the request that turns BEFORE "
     "into AFTER, as text or with --bind as an envelope")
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
  options.positional_help("REQUEST|PATH|BEFORE [INPUT|AFTER]");
  options.show_positional_help();

  cxxopts::ParseResult args;
  try {
    args = options.parse(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "fbrequest: " << e.what() << "\n\n" << options.help() << '\n';
    return kUsageError;
  }

  for (const auto* flag :
       {"in-place", "get", "exists", "diff", "ignore-missing", "request-file",
        "external-limits", "help"}) {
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
              << "' (expected one REQUEST, a PATH with --get/--exists or "
                 "BEFORE with --diff, and at most one INPUT or AFTER)\n";
    return kUsageError;
  }
  if (args.count("schema") == 0U) {
    std::cerr << "fbrequest: --schema is required\n\n"
              << options.help() << '\n';
    return kUsageError;
  }
  if (args.count("request") == 0U) {
    std::cerr << "fbrequest: a REQUEST, PATH or BEFORE argument is required\n\n"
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
  const bool diff = args["diff"].as<bool>();
  if (diff
      && (get || exists || textFile || inPlace || ignoreMissing || describe
          || args.count("replay") || args.count("bind") > 1U
          || (bind && args["bind"].as<std::string>().empty()) || request.empty()
          || (request == "-" && !haveInputFile))) {
    std::cerr << "fbrequest: --diff requires BEFORE and AFTER, at most one of "
                 "them from stdin, and allows only --bind ID, --output and "
                 "limits\n";
    return kUsageError;
  }
  const bool requestOnly = !diff && (bind || describe);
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
      || ((get || exists || (bind && !diff)) && args.count("max-builder-bytes"))
      || (!describe && !get && (!diff || bind)
          && args.count("max-description-bytes"))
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

  const auto readDocument = [&](const std::string& path) {
    if (path != "-")
      return readFile(path, std::min(budget->file, budget->document));
    setBinaryStdio();
    return readStream(std::cin, budget->document);
  };
  const auto inputPath =
      haveInputFile ? args["input"].as<std::string>() : std::string("-");
  // Request-only modes never read a document, even from stdin.
  std::optional<Bytes> input;
  if (!requestOnly) {
    ReadResult read = readDocument(inputPath);
    if (!read) {
      report(read.error());
      return kRuntimeError;
    }
    input = std::move(*read);
    if (get || exists)
      return inspect(owner->schema(), *input, request, exists,
                     budget->limits.maxDescriptionBytes);
  }

  std::optional<Bytes> before;
  if (diff) {
    auto read = readDocument(request);
    if (!read) {
      report(read.error());
      return kRuntimeError;
    }
    before = std::move(*read);
  }
  const auto parsed =
      diff ? diffFiles(owner->schema(), *before, request, *input, inputPath,
                       budget->limits)
           : loadRequest(owner->schema(), request, textFile, replayId, *budget);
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
      bind   ? fbrequest::bindSchema(parsed->view(),
                                     args["bind"].as<std::string>())
      : diff ? formatDiff(owner->schema(), *before, *input, parsed->view(),
                          budget->limits)
             : fbrequest::edit(owner->schema(), *input, parsed->view(),
                               {.limits = budget->limits});
  const bool keepInput =
      !edited && ignoreMissing
      && parsed->operation() == fbrequest::Operation::Delete
      && edited.error().code == fbrequest::ErrorCode::NotStored;
  if (!edited && !keepInput) {
    std::cerr << "fbrequest: " << fbrequest::toString(edited.error()) << '\n';
    // The binary request is already built and checked at this point.
    if (diff && !bind)
      std::cerr << "fbrequest: cannot write this difference as text. Use "
                   "--bind ID to write a binary request\n";
    return kRuntimeError;
  }
  const auto& result = keepInput ? *input : *edited;
  if (result.size() > budget->limits.maxOutputBytes) {
    std::cerr << "fbrequest: ResourceLimit: output exceeds byte limit\n";
    return kRuntimeError;
  }
  // The same limits have to accept the request when it is read back.
  if (diff && result.size() > budget->file) {
    std::cerr << "fbrequest: ResourceLimit: request exceeds file byte limit\n";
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
    if ((textFile || replayId || (diff && request != "-")) && existing
        && std::filesystem::equivalent(request, path, error)) {
      std::cerr << "fbrequest: output would overwrite the "
                << (diff ? "first document\n" : "request file\n");
      return kUsageError;
    }
    if (!error && diff && haveInputFile && existing
        && std::filesystem::equivalent(inputPath, path, error)) {
      std::cerr << "fbrequest: output would overwrite the second document\n";
      return kUsageError;
    }
    if (error) {
      std::cerr << "fbrequest: cannot check " << (diff ? "document" : "request")
                << " file: " << error.message() << '\n';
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
