cmake_minimum_required(VERSION 3.21)

# vcpkg installs manifest dependencies during project(). Decide which
# optional targets need dependencies before the toolchain runs. Subprojects
# consume their parent's packages and leave its feature list alone.
set(_fbrequest_top_level OFF)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(_fbrequest_top_level ON)
endif()
option(FBREQUEST_BUILD_TESTS "Build FlatbuffersRequest tests" ${_fbrequest_top_level})
option(FBREQUEST_BUILD_TOOLS "Build the fbrequest command-line tool" ${_fbrequest_top_level})
if(_fbrequest_top_level)
  if(FBREQUEST_BUILD_TESTS AND NOT "tests" IN_LIST VCPKG_MANIFEST_FEATURES)
    list(APPEND VCPKG_MANIFEST_FEATURES tests)
  endif()
  if(FBREQUEST_BUILD_TOOLS AND NOT "tools" IN_LIST VCPKG_MANIFEST_FEATURES)
    list(APPEND VCPKG_MANIFEST_FEATURES tools)
  endif()
endif()
unset(_fbrequest_top_level)

project(FlatbuffersRequest
  VERSION 0.6.0
  DESCRIPTION "Reflection-driven put/patch/delete requests for FlatBuffers"
  HOMEPAGE_URL "https://github.com/alexames/flatbuffers-request"
  LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(FBREQUEST_BUILD_BENCHMARKS "Build benchmarks and instrument library verification" OFF)
option(FBREQUEST_BUILD_FUZZERS "Build FlatbuffersRequest fuzz targets" OFF)
option(FBREQUEST_INSTALL "Generate install/export rules" ${PROJECT_IS_TOP_LEVEL})

# ---------------------------------------------------------------------------
# Build helpers (Bazel-style targets library) + dependencies
# ---------------------------------------------------------------------------
find_package(Targets 0.15.0 CONFIG REQUIRED)
include(Targets)

find_package(flatbuffers CONFIG REQUIRED)

# ---------------------------------------------------------------------------
# Schema -> generated C++ (serialized::Request and friends)
#
# SCHEMA_ROOT_DIR is the schemas/ dir so the schema's own subdirectory
# (fbrequest/) becomes the generated header's include prefix, i.e. the code
# includes "fbrequest/FlatbufferRequest_generated.h".
# ---------------------------------------------------------------------------
flatbuffer_cpp_library(
    TARGET RequestSchemas
    SCHEMAS
        "schemas/fbrequest/FlatbufferRequest.fbs"
    SCHEMA_ROOT_DIR
        "${CMAKE_CURRENT_SOURCE_DIR}/schemas"
)

# ---------------------------------------------------------------------------
# Library
# ---------------------------------------------------------------------------
cpp_library(
    TARGET FlatbuffersRequest
    SOURCE_DIR "src"
    HEADER_DIR "include"
    SOURCES
        PUBLIC
            fbrequest/Apply.hpp
            fbrequest/Buffer.hpp
            fbrequest/Describe.hpp
            fbrequest/Edit.hpp
            fbrequest/Legacy.hpp
            fbrequest/Parse.hpp
            fbrequest/RequestTypes.hpp
            fbrequest/Builder.hpp
            fbrequest/Error.hpp
            fbrequest/Path.hpp
            fbrequest/Inspect.hpp
            fbrequest/FlatbufferRequest.hpp
            fbrequest/Request.hpp
            fbrequest/SchemaBuffer.hpp
            fbrequest/Tokens.hpp
        PRIVATE
            Builder.cpp
            Describe.cpp
            Edit.cpp
            ElementIndex.hpp
            ApplyInternal.hpp
            ApplyPut.cpp
            Plan.cpp
            ApplyPatch.cpp
            ApplyDelete.cpp
            FlatbufferRequestApply.cpp
            FlatbufferRequestParse.cpp
            PayloadValue.cpp
            PayloadValue.hpp
            Request.cpp
            RequestApply.hpp
            Inspect.cpp
            SchemaBuffer.cpp
            StringScan.cpp
            StringScan.hpp
            ReflectionLayout.hpp
            Verification.cpp
            TableCopy.cpp
            TableCopy.hpp
            TableJson.hpp
    DEPENDENCIES
        PUBLIC
            RequestSchemas
            flatbuffers::flatbuffers
)

# cpp_library sets CXX_STANDARD only as a private build property, so the
# language level does not flow to consumers of the installed/exported target.
# The public headers use std::optional / std::span / std::string_view, so
# export the requirement to make find_package() consumers compile as C++23.
target_compile_features(FlatbuffersRequest PUBLIC cxx_std_23)

# ---------------------------------------------------------------------------
# Command-line tool
# ---------------------------------------------------------------------------
if(FBREQUEST_BUILD_BENCHMARKS)
  target_compile_definitions(FlatbuffersRequest PRIVATE
      FBREQUEST_MEASURE_VERIFICATION FBREQUEST_MEASURE_PATCH_BYTES)
  cpp_binary(
      TARGET DocumentBenchmark
      SOURCE_DIR "tools"
      SOURCES
          "DocumentBenchmark.cpp"
      DEPENDENCIES
          PRIVATE
              FlatbuffersRequest
              flatbuffers::flatbuffers
  )
  cpp_binary(
      TARGET PatchBenchmark
      SOURCE_DIR "tools"
      SOURCES
          "PatchBenchmark.cpp"
          "BenchmarkMemory.cpp"
          "BenchmarkMemory.hpp"
      DEPENDENCIES
          PRIVATE
              FlatbuffersRequest
              flatbuffers::flatbuffers
  )
endif()

if(FBREQUEST_BUILD_TOOLS)
  find_package(cxxopts CONFIG REQUIRED)
  cpp_binary(
      TARGET fbrequest
      SOURCE_DIR "tools"
      SOURCES
          "fbrequest.cpp"
          "ReplaceFile.hpp"
      DEPENDENCIES
          PRIVATE
              FlatbuffersRequest
              flatbuffers::flatbuffers
              cxxopts::cxxopts
  )
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(FBREQUEST_BUILD_TESTS)
  enable_testing()
  if(CMAKE_VERSION VERSION_EQUAL "3.31.0")
    message(WARNING "CMake 3.31.0 can register GoogleTests more than once. "
                    "Use a patched release such as 3.31.10 or run the "
                    "test executable directly. See CONTRIBUTING.md.")
  endif()

  set(FBREQUEST_BFBS_DIR "${PROJECT_BINARY_DIR}/flatbuffers")

  # The reflection schema the tests load at run time (as a stand-in user
  # schema) plus its generated C++ for constructing/verifying test buffers.
  flatbuffer_cpp_library(
      TARGET TestSchemas
      SCHEMAS
          "test/test_schema.fbs"
      SCHEMA_ROOT_DIR
          "${CMAKE_CURRENT_SOURCE_DIR}/test"
      BINARY_SCHEMAS_DIR
          "${FBREQUEST_BFBS_DIR}"
  )

  if(FBREQUEST_BUILD_TOOLS)
    set(FBREQUEST_CLI_TEST_SOURCES tools/ReplaceFile.hpp test/ReplaceFileTest.cpp)
  endif()

  cpp_test(
      TARGET FlatbufferRequestTest
      SOURCES
          # Share only the declaration for the growth-limit test.
          src/RequestApply.hpp
          ${FBREQUEST_CLI_TEST_SOURCES}
          test/TestSchema.hpp
          test/ApiTest.cpp
          test/KeyOrderTest.cpp
          test/FlatbufferRequestTest.cpp
          test/RequestProperties.cpp
          test/TableCopyTest.cpp
          test/matchers/FlatbufferMatcher.cpp
          test/matchers/FlexbufferMatcher.cpp
          test/matchers/MatcherInternal.cpp
          test/matchers/testing/FlatbufferMatcher.hpp
          test/matchers/testing/FlexbufferMatcher.hpp
          test/matchers/testing/MatcherInternal.hpp
      INCLUDES
          PRIVATE
              "${CMAKE_CURRENT_SOURCE_DIR}/test/matchers"
      DEPENDENCIES
          PRIVATE
              FlatbuffersRequest
              RequestSchemas
              TestSchemas
              flatbuffers::flatbuffers
              GTest::gmock_main
  )
  target_compile_definitions(FlatbufferRequestTest PRIVATE
      FBREQUEST_TEST_SCHEMA_PATH="${FBREQUEST_BFBS_DIR}/test_schema.bfbs")

  # CLI golden-file tests. Each I/O mode (file, stdin, in-place) applies a
  # fixed request to golden/input.bin and byte-compares against golden/expected.bin.
  if(FBREQUEST_BUILD_TOOLS)
    foreach(mode file stdin inplace)
      add_test(
          NAME "fbrequest_cli_golden_${mode}"
          COMMAND "${CMAKE_COMMAND}"
              "-DTOOL=$<TARGET_FILE:fbrequest>"
              "-DSCHEMA=${FBREQUEST_BFBS_DIR}/test_schema.bfbs"
              "-DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/test/golden/input.bin"
              "-DREQUEST=put i8 99"
              "-DGOLDEN=${CMAKE_CURRENT_SOURCE_DIR}/test/golden/expected.bin"
              "-DMODE=${mode}"
              "-DWORKDIR=${CMAKE_CURRENT_BINARY_DIR}"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/test/run_cli_golden.cmake")
    endforeach()
  endif()
endif()

# ---------------------------------------------------------------------------
# Fuzzing (clang/libFuzzer only; opt-in)
# ---------------------------------------------------------------------------
if(FBREQUEST_BUILD_FUZZERS)
  add_subdirectory(fuzz)
endif()

# ---------------------------------------------------------------------------
# Install / export
#
# Both the library and the generated-schema target are exported together (the
# library PUBLIC-links the schema target). The generated header and the public
# headers are installed, and each target gains an install-interface include dir.
# ---------------------------------------------------------------------------
if(FBREQUEST_INSTALL)
  include(GNUInstallDirs)
  include(CMakePackageConfigHelpers)

  target_include_directories(FlatbuffersRequest INTERFACE
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
  target_include_directories(RequestSchemas INTERFACE
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")

  install(TARGETS FlatbuffersRequest RequestSchemas
    EXPORT FlatbuffersRequestTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

  # The command-line tool (relocated to tools/<port>/ by the vcpkg portfile).
  if(FBREQUEST_BUILD_TOOLS)
    install(TARGETS fbrequest RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  endif()

  # Hand-written public headers.
  install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
  # Generated schema header (produced under the RequestSchemas build dir).
  install(DIRECTORY
    "${CMAKE_CURRENT_BINARY_DIR}/_flatbuffer_cpp_library/RequestSchemas/fbrequest"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
  # Ship the schema so consumers can regenerate or extend it.
  install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/schemas/fbrequest/FlatbufferRequest.fbs"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/fbrequest/schemas/fbrequest")

  install(EXPORT FlatbuffersRequestTargets
    NAMESPACE FlatbuffersRequest::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/FlatbuffersRequest")

  configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/FlatbuffersRequestConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/FlatbuffersRequestConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/FlatbuffersRequest")
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/FlatbuffersRequestConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion)
  install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/FlatbuffersRequestConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/FlatbuffersRequestConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/FlatbuffersRequest")
endif()
