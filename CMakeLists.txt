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
# Respect a parent or command-line CTest opt-out without changing the cache.
if(DEFINED BUILD_TESTING AND NOT BUILD_TESTING)
  set(FBREQUEST_BUILD_TESTS OFF)
endif()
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
  VERSION 0.8.0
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
# Targets 0.15 enables IDE folders globally when loading its C++ rules.
if(NOT PROJECT_IS_TOP_LEVEL)
  get_property(_fbrequest_parent_folders GLOBAL PROPERTY USE_FOLDERS)
endif()
find_package(Targets 0.15.0 CONFIG REQUIRED)
include(Targets)

set(_fbrequest_defaults CXX_STANDARD 23)
if(PROJECT_IS_TOP_LEVEL)
  list(APPEND _fbrequest_defaults IDE_FOLDERS COMPILE_COMMANDS)
else()
  set_property(GLOBAL PROPERTY USE_FOLDERS ${_fbrequest_parent_folders})
endif()
if(FBREQUEST_BUILD_TESTS)
  list(APPEND _fbrequest_defaults TESTING TEST_DISCOVERY PRE_TEST)
endif()
targets_configure(${_fbrequest_defaults})
unset(_fbrequest_defaults)

find_package(flatbuffers CONFIG REQUIRED)

# ---------------------------------------------------------------------------
# Schema -> generated C++ (fbrequest::wire::Request and friends)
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
set(_fbrequest_instrumentation)
if(FBREQUEST_BUILD_BENCHMARKS)
  set(_fbrequest_instrumentation DEFINITIONS PRIVATE
      FBREQUEST_MEASURE_VERIFICATION FBREQUEST_MEASURE_PATCH_BYTES)
endif()
cpp_library(
    TARGET FlatbuffersRequest
    COMPILE_FEATURES PUBLIC cxx_std_23
    ${_fbrequest_instrumentation}
    SOURCE_DIR "src"
    HEADER_DIR "include"
    SOURCES
        PUBLIC
            fbrequest/Apply.hpp
            fbrequest/Buffer.hpp
            fbrequest/Describe.hpp
            fbrequest/Diff.hpp
            fbrequest/Edit.hpp
            fbrequest/Limits.hpp
            fbrequest/Parse.hpp
            fbrequest/RequestTypes.hpp
            fbrequest/Builder.hpp
            fbrequest/Error.hpp
            fbrequest/Path.hpp
            fbrequest/Inspect.hpp
            fbrequest/FlatbufferRequest.hpp
            fbrequest/SchemaBuffer.hpp
            fbrequest/Tokens.hpp
        PRIVATE
            Builder.cpp
            Describe.cpp
            Diff.cpp
            Edit.cpp
            EditInPlace.cpp
            ElementIndex.hpp
            BuilderBudget.hpp
            IndexChanges.cpp
            IndexChanges.hpp
            ApplyInternal.hpp
            ApplyPut.cpp
            Plan.cpp
            ApplyPatch.cpp
            ApplyDelete.cpp
            FlatbufferRequestApply.cpp
            FlatbufferRequestParse.cpp
            FlexVerification.hpp
            Alignment.hpp
            Alignment.cpp
            PatchRequest.hpp
            PayloadLexer.cpp
            PayloadLexer.hpp
            PayloadNumber.cpp
            PayloadNumber.hpp
            PayloadPolicy.hpp
            PayloadText.cpp
            PayloadText.hpp
            PayloadValue.cpp
            PayloadValue.hpp
            Request.cpp
            RequestApply.hpp
            Inspect.cpp
            Reader.hpp
            SchemaBuffer.cpp
            SchemaPath.cpp
            SchemaPath.hpp
            StructPayload.cpp
            StructPayload.hpp
            PayloadList.hpp
            StringScan.cpp
            StringScan.hpp
            ReflectionLayout.hpp
            Verification.cpp
            TableCopy.cpp
            TableCopy.hpp
            TableJson.cpp
            TableJson.hpp
    DEPENDENCIES
        PUBLIC
            RequestSchemas
            flatbuffers::flatbuffers
)

# Optional benchmarks and command-line tool.
if(FBREQUEST_BUILD_BENCHMARKS)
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
      TARGET InPlaceBenchmark
      SOURCE_DIR "tools"
      SOURCES
          "InPlaceBenchmark.cpp"
      DEPENDENCIES
          PRIVATE
              FlatbuffersRequest
              flatbuffers::flatbuffers
  )
  cpp_binary(
      TARGET SubtreeBenchmark
      SOURCE_DIR "tools"
      SOURCES
          "SubtreeBenchmark.cpp"
          "BenchmarkMemory.cpp"
          "BenchmarkMemory.hpp"
      DEPENDENCIES
          PRIVATE
              FlatbuffersRequest
              flatbuffers::flatbuffers
  )
  cpp_binary(
      TARGET DiffBenchmark
      SOURCE_DIR "tools"
      SOURCES
          "DiffBenchmark.cpp"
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
          "ReadJson.hpp"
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
      FRAMEWORK gtest
      NO_MAIN
      DEFINITIONS PRIVATE
          FBREQUEST_TEST_SCHEMA_PATH="${FBREQUEST_BFBS_DIR}/test_schema.bfbs"
      SOURCES
          # Share only the declaration for the growth-limit test.
          src/RequestApply.hpp
          # And the index-shift map for its equivalence test.
          src/IndexChanges.hpp
          src/FlexVerification.hpp
          src/PayloadLexer.hpp
          src/ReflectionLayout.hpp
          ${FBREQUEST_CLI_TEST_SOURCES}
          # The tests compare documents through the CLI's JSON output.
          tools/ReadJson.hpp
          test/ReadJsonTest.cpp
          test/TestSchema.hpp
          test/ApiTest.cpp
          src/Alignment.hpp
          test/AlignmentTest.cpp
          test/DiffTest.cpp
          test/EditInPlaceTest.cpp
          test/InsertTest.cpp
          test/InsertCompatibility.cpp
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

  # Debug template instantiations exceed the default COFF section limit.
  if(MSVC)
    target_compile_options(FlatbufferRequestTest PRIVATE /bigobj)
  endif()

  # Compile private headers in isolation, as for the installed examples.
  file(GLOB private_headers CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp")
  foreach(header IN LISTS private_headers)
    get_filename_component(name "${header}" NAME_WE)
    set(source "${CMAKE_CURRENT_BINARY_DIR}/header-checks/${name}.cpp")
    file(GENERATE OUTPUT "${source}" CONTENT "#include \"${header}\"\n")
    target_sources(FlatbuffersRequest PRIVATE "${source}")
  endforeach()

  # CLI golden-file tests. Each I/O mode (file, stdin, in-place) applies a
  # fixed request to golden/input.bin and byte-compares against golden/expected.bin.
  if(FBREQUEST_BUILD_TOOLS)
    foreach(mode file stdin inplace)
      targets_test(
          DEPENDENCIES fbrequest TestSchemas
          LABELS cli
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
# Targets exports declared public headers, including the generated schema.
# Keep the source .fbs available separately for downstream code generation.
if(FBREQUEST_INSTALL)
  include(GNUInstallDirs)
  set(_fbrequest_tools)
  if(FBREQUEST_BUILD_TOOLS)
    set(_fbrequest_tools BINARIES fbrequest)
  endif()
  targets_package(
      NAME FlatbuffersRequest
      VERSION "${PROJECT_VERSION}"
      COMPATIBILITY SameMinorVersion
      LIBRARIES FlatbuffersRequest RequestSchemas
      ${_fbrequest_tools}
      DEPENDENCIES "flatbuffers CONFIG"
  )
  targets_package_files(
      PACKAGE FlatbuffersRequest
      COMPONENT Development
      FILES schemas/fbrequest/FlatbufferRequest.fbs
      DESTINATION "${CMAKE_INSTALL_DATADIR}/fbrequest/schemas/fbrequest"
  )
endif()

if(PROJECT_IS_TOP_LEVEL)
  targets_validate(NO_CYCLES NO_TEST_DEPENDENCIES NO_UNRESOLVED_DEPENDENCIES
                   NO_ABSOLUTE_INSTALL_PATHS)
endif()
