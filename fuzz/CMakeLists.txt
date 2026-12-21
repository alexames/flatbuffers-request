# Fuzz targets require Clang's libFuzzer. On any other compiler this is a no-op
# so a plain -DFBREQUEST_BUILD_FUZZERS=ON never breaks the configure.
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(WARNING
    "FBREQUEST_BUILD_FUZZERS is ON but the compiler is not Clang; "
    "skipping fuzz targets (libFuzzer is Clang-only).")
  return()
endif()

foreach(target fbrequest_fuzz_parse fbrequest_fuzz_apply)
  string(REPLACE "fbrequest_fuzz_" "fuzz_" source "${target}")
  set(schema_definition)
  if(target STREQUAL "fbrequest_fuzz_apply")
    set(schema_definition DEFINITIONS PRIVATE
        FBREQUEST_FUZZ_SCHEMA="${PROJECT_SOURCE_DIR}/test/test_schema.fbs")
  endif()
  cpp_binary(
      TARGET ${target}
      SOURCES "${source}.cpp"
      ${schema_definition}
      DEPENDENCIES PRIVATE FlatbuffersRequest RequestSchemas flatbuffers::flatbuffers
      COPTS PRIVATE -fsanitize=fuzzer
      LINKOPTS PRIVATE -fsanitize=fuzzer
  )
endforeach()
