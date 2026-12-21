# Driver for the fbrequest CLI golden-file tests.
#
# Runs the tool in one of three I/O modes and byte-compares its output against
# the committed golden. Invoked by ctest via `cmake -P` with these -D inputs:
#   TOOL SCHEMA INPUT REQUEST GOLDEN MODE WORKDIR
set(out "${WORKDIR}/cli_golden_${MODE}.bin")

if(MODE STREQUAL "file")
  # REQUEST and INPUT as positionals; result written to a file via --output.
  execute_process(
    COMMAND "${TOOL}" --schema "${SCHEMA}" "${REQUEST}" "${INPUT}" --output "${out}"
    RESULT_VARIABLE rc)
elseif(MODE STREQUAL "stdin")
  # Input on stdin (no INPUT positional); result on stdout.
  execute_process(
    COMMAND "${TOOL}" --schema "${SCHEMA}" "${REQUEST}"
    INPUT_FILE "${INPUT}"
    OUTPUT_FILE "${out}"
    RESULT_VARIABLE rc)
elseif(MODE STREQUAL "inplace")
  # Edit a scratch copy of the input in place.
  file(COPY_FILE "${INPUT}" "${out}")
  execute_process(
    COMMAND "${TOOL}" --schema "${SCHEMA}" "${REQUEST}" "${out}" --in-place
    RESULT_VARIABLE rc)
else()
  message(FATAL_ERROR "run_cli_golden: unknown MODE '${MODE}'")
endif()

if(NOT rc EQUAL 0)
  message(FATAL_ERROR "fbrequest (MODE=${MODE}) exited with ${rc}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" -E compare_files "${out}" "${GOLDEN}"
  RESULT_VARIABLE diff)
if(NOT diff EQUAL 0)
  message(FATAL_ERROR
    "MODE=${MODE}: output '${out}' does not match golden '${GOLDEN}'")
endif()

# Failure diagnostics must retain the failing child and its local path.
if(MODE STREQUAL "file")
  execute_process(
    COMMAND "${TOOL}" --schema "${SCHEMA}"
            "patch {put i8 1; patch object {delete i32_vector[999]}}" "${INPUT}"
    RESULT_VARIABLE rc
    ERROR_VARIABLE message
    OUTPUT_VARIABLE result)
  if(NOT rc EQUAL 1 OR NOT result STREQUAL "" OR
     NOT message MATCHES "NotStored.*i32_vector\\[999\\].*operation\\[1\\].*operation\\[0\\]")
    message(FATAL_ERROR "Unexpected CLI error (${rc}) ${message}")
  endif()
endif()

# An explicit output alias must also avoid truncating the input.
if(MODE STREQUAL "inplace")
  file(COPY_FILE "${INPUT}" "${out}")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" "${REQUEST}" "${out}" -o "${out}"
                  RESULT_VARIABLE rc)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${out}" "${GOLDEN}"
                  RESULT_VARIABLE diff)
  if(NOT rc EQUAL 0 OR NOT diff EQUAL 0)
    message(FATAL_ERROR "Replacing an explicit output alias failed")
  endif()
endif()

# Only an absent standalone delete may pass the input through unchanged.
if(MODE STREQUAL "file")
  set(original "${WORKDIR}/missing-delete.bin")
  foreach(request "delete i8" "delete i32_vector[999]" "delete object.i32")
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" "${request}" "${INPUT}"
                    RESULT_VARIABLE rc ERROR_VARIABLE message OUTPUT_VARIABLE result)
    if(NOT rc EQUAL 1 OR NOT message MATCHES "NotStored" OR NOT result STREQUAL "")
      message(FATAL_ERROR "Expected strict missing delete for ${request}: ${message}")
    endif()
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --ignore-missing "${request}"
                    INPUT_FILE "${INPUT}" OUTPUT_FILE "${original}" RESULT_VARIABLE rc)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${original}" "${INPUT}"
                    RESULT_VARIABLE diff)
    if(NOT rc EQUAL 0 OR NOT diff EQUAL 0)
      message(FATAL_ERROR "Expected original bytes for ${request}")
    endif()
  endforeach()
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --ignore-missing "delete i32" "${INPUT}"
                  -o "${original}" RESULT_VARIABLE rc)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${original}" "${INPUT}"
                  RESULT_VARIABLE diff)
  if(NOT rc EQUAL 0 OR diff EQUAL 0)
    message(FATAL_ERROR "Stored delete should still edit the document")
  endif()
  foreach(request "patch {delete i8}" "patch {put i32 1; patch object {delete i32}}"
                  "delete unknown_field")
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --ignore-missing "${request}" "${INPUT}"
                    RESULT_VARIABLE rc ERROR_VARIABLE message OUTPUT_VARIABLE result)
    if(NOT rc EQUAL 1 OR NOT result STREQUAL "")
      message(FATAL_ERROR "Unexpected success or output for ${request}: ${message}")
    endif()
  endforeach()
elseif(MODE STREQUAL "inplace")
  file(COPY_FILE "${INPUT}" "${out}")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --ignore-missing --in-place "delete i8" "${out}"
                  RESULT_VARIABLE rc)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${out}" "${INPUT}"
                  RESULT_VARIABLE diff)
  if(NOT rc EQUAL 0 OR NOT diff EQUAL 0)
    message(FATAL_ERROR "Missing in-place delete should leave the input alone")
  endif()
endif()
