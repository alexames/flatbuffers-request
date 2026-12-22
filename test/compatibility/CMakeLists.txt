cmake_minimum_required(VERSION 3.21)
project(ReplayCompatibility LANGUAGES CXX)

# Build the released implementation and its wire schema in isolation.
# Only the test cases, document schema and frozen bytes come from main.
file(TO_CMAKE_PATH "${TEST_SCHEMA}" schema_path)
find_package(flatbuffers CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
add_subdirectory("${READER_SOURCE}" reader EXCLUDE_FROM_ALL)
add_executable(ReplayCompatibility ../InsertCompatibility.cpp)
target_link_libraries(ReplayCompatibility PRIVATE FlatbuffersRequest GTest::gtest_main)
target_compile_definitions(ReplayCompatibility PRIVATE
    FBREQUEST_READER_060
    FBREQUEST_TEST_SCHEMA_PATH="${schema_path}")

enable_testing()
add_test(NAME ReleasedReplay COMMAND ReplayCompatibility)
