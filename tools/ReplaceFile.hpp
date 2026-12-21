#pragma once
#include <fcntl.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <random>
#include <span>
#include <string>
#include <system_error>
#ifdef _WIN32
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

namespace fbrequest::cli {
namespace fs = std::filesystem;

inline std::FILE* createExclusive(const fs::path& path) {
#ifdef _WIN32
  int fd = -1;
  if (_wsopen_s(&fd, path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                _SH_DENYRW, _S_IREAD | _S_IWRITE))
    return nullptr;
  auto* stream = _fdopen(fd, "wb");
  if (!stream) _close(fd);
#else
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) return nullptr;
  auto* stream = ::fdopen(fd, "wb");
  if (!stream) ::close(fd);
#endif
  if (!stream) {
    std::error_code ignored;
    fs::remove(path, ignored);
    errno = EIO;
  }
  return stream;
}

inline bool writeAll(std::FILE* stream, std::span<const uint8_t> bytes) {
  return std::fwrite(bytes.data(), 1, bytes.size(), stream) == bytes.size();
}

inline void renameFile(const fs::path& from, const fs::path& to,
                       std::error_code& error) {
  fs::rename(from, to, error);
}

// Never unlink the input. Publish only after every write, flush and close
// succeeded. The two callbacks let tests fail each stage deterministically.
inline std::error_code replaceInPlace(
    const fs::path& path, std::span<const uint8_t> bytes,
    decltype(&writeAll) write = writeAll,
    decltype(&renameFile) publish = renameFile) {
  std::error_code error;
  const auto status = fs::symlink_status(path, error);
  if (error) return error;
  if (!fs::is_regular_file(status))
    return std::make_error_code(std::errc::invalid_argument);
  fs::path temp;
  std::FILE* stream = nullptr;
  std::random_device random;
  for (int attempt = 0; attempt < 32; ++attempt) {
    temp = path.parent_path()
           / (".fbrequest-" + std::to_string(random()) + ".tmp");
    stream = createExclusive(temp);
    if (stream) break;
    if (errno != EEXIST) return {errno, std::generic_category()};
  }
  if (!stream) return std::make_error_code(std::errc::file_exists);
  const bool written = write(stream, bytes) && std::fflush(stream) == 0;
  const bool closed = std::fclose(stream) == 0;
  if (!written || !closed) error = std::make_error_code(std::errc::io_error);
#ifndef _WIN32
  if (!error)
    fs::permissions(temp, status.permissions() & fs::perms::all, error);
#endif
  if (!error) publish(temp, path, error);
  if (error) {
    std::error_code ignored;
    fs::remove(temp, ignored);
  }
  return error;
}
}  // namespace fbrequest::cli
