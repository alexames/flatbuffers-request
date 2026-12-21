#include <fstream>
#include <iterator>
#include <vector>

#include "../tools/ReplaceFile.hpp"
#include "gtest/gtest.h"

namespace {
namespace fs = std::filesystem;
using fbrequest::cli::replaceInPlace;

class Replacement : public ::testing::Test {
 protected:
  fs::path dir = fs::temp_directory_path()
                 / ("fbrequest-test-" + std::to_string(std::random_device{}()));
  fs::path path = dir / "input.bin";
  std::vector<uint8_t> bytes{1, 2, 3};

  void SetUp() override {
    ASSERT_TRUE(fs::create_directory(dir));
    created = true;
    std::ofstream(path, std::ios::binary) << "original";
  }
  void TearDown() override {
    if (!created) return;
    fs::remove(dir / "link");
    fs::remove(path);
    EXPECT_TRUE(fs::is_empty(dir));
    fs::remove(dir);
  }
  std::string read() {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>()};
  }

 private:
  bool created = false;
};

TEST_F(Replacement, PreservesInputOnPartialWrite) {
  const auto fail = [](std::FILE* out, std::span<const uint8_t> data) {
    std::fputc(data.front(), out);
    return false;
  };
  EXPECT_EQ(replaceInPlace(path, bytes, fail), std::errc::io_error);
  EXPECT_EQ(read(), "original");
}

TEST_F(Replacement, PreservesInputOnRenameError) {
  const auto fail = [](const fs::path& temp, const fs::path& target,
                       std::error_code& error) {
    EXPECT_EQ(temp.parent_path(), target.parent_path());
    EXPECT_EQ(fs::file_size(temp), 3u);
    error = std::make_error_code(std::errc::permission_denied);
  };
  EXPECT_EQ(replaceInPlace(path, bytes, fbrequest::cli::writeAll, fail),
            std::errc::permission_denied);
  EXPECT_EQ(read(), "original");
}

TEST_F(Replacement, ReplacesRegularFileAndKeepsAccessBits) {
#ifndef _WIN32
  const auto mode =
      fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read;
  fs::permissions(path, mode);
#endif
  EXPECT_FALSE(replaceInPlace(path, bytes));
  EXPECT_EQ(read(), "\x01\x02\x03");
#ifndef _WIN32
  EXPECT_EQ(fs::status(path).permissions() & fs::perms::all, mode);
#endif
}

TEST_F(Replacement, RejectsSymlinks) {
  std::error_code error;
  const auto link = dir / "link";
  fs::create_symlink(path, link, error);
#ifdef _WIN32
  if (error) GTEST_SKIP() << error.message();
#endif
  ASSERT_FALSE(error);
  EXPECT_EQ(replaceInPlace(link, bytes), std::errc::invalid_argument);
  EXPECT_TRUE(fs::is_symlink(link));
  EXPECT_EQ(read(), "original");
}
}  // namespace
