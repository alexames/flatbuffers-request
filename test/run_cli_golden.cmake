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

# Read modes produce one JSON line, never binary output.
if(MODE STREQUAL "file" OR MODE STREQUAL "stdin")
  function(check_read flag path input expected)
    set(args)
    if(MODE STREQUAL "file")
      list(APPEND args "${input}")
    endif()
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" "${flag}" "${path}" ${ARGN} ${args}
                    INPUT_FILE "${input}" OUTPUT_VARIABLE result RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0 OR NOT result STREQUAL "${expected}\n")
      message(FATAL_ERROR "Unexpected read for ${path} (${rc}) ${result}")
    endif()
  endfunction()
  check_read(--get=true i32 "${INPUT}" [[{"stored":true,"value":10}]])
  check_read(--exists=true string "${INPUT}" true --get=false --in-place=false --ignore-missing=false)
  check_read(--get i32 "${INPUT}" [[{"stored":true,"value":10}]] --exists=false --request-file=false)
  check_read(--get i32 "${INPUT}" [[{"stored":true,"value":10}]])
  check_read(--get i8 "${INPUT}" [[{"stored":false,"value":0}]])
  check_read(--get object.i32 "${INPUT}" [[{"stored":false,"value":null}]])
  set(contents "${WORKDIR}/read-contents-${MODE}.bin")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" [[put object {i8:1,string:"a",i32_vector:[1,2],
                  number_type:"Integer",number:{value:3},object_vector:[{},{f32:0.1}]}]]
                  "${INPUT}" -o "${contents}" COMMAND_ERROR_IS_FATAL ANY)
  check_read(--get object "${contents}"
             [[{"stored":true,"value":{"i8":1,"string":"a","number_type":"Integer","number":{"value":3},"i32_vector":[1,2],"object_vector":[{},{"f32":0.1}]}}]])
  check_read(--get object.i32_vector "${contents}" [[{"stored":true,"value":[1,2]}]])
  check_read(--get object.i32_vector "${contents}" [[{"stored":true,"value":[1,2]}]]
             --max-description-bytes 29)
  check_read(--get object.number "${contents}" [[{"stored":true,"value":{"value":3},"activeMember":"Integer"}]])
  check_read(--get object_vector "${contents}" [[{"stored":false,"value":null}]])
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --get object.i32_vector --max-description-bytes 28 "${contents}"
                  RESULT_VARIABLE rc ERROR_VARIABLE message OUTPUT_VARIABLE result)
  if(NOT rc EQUAL 1 OR NOT result STREQUAL "" OR NOT message MATCHES "ResourceLimit")
    message(FATAL_ERROR "Unexpected limited read (${rc}) ${result} ${message}")
  endif()
  check_read(--exists string "${INPUT}" true)
  check_read(--exists i32_vector[3] "${INPUT}" false)
  set(escaped "${WORKDIR}/read-escaped-${MODE}.bin")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" [[put string "a\n\"b\\c"]] "${INPUT}"
                  -o "${escaped}" COMMAND_ERROR_IS_FATAL ANY)
  check_read(--get string "${escaped}" [[{"stored":true,"value":"a\n\"b\\c"}]])
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}"
                  "patch {put f32 0.1; put f64 0.10000000000000002}" "${INPUT}"
                  -o "${escaped}" COMMAND_ERROR_IS_FATAL ANY)
  check_read(--get f32 "${escaped}" [[{"stored":true,"value":0.1}]])
  check_read(--get f64 "${escaped}" [[{"stored":true,"value":0.10000000000000002}]])
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" [[put string "\xFF"]] "${INPUT}"
                  -o "${escaped}" COMMAND_ERROR_IS_FATAL ANY)
  check_read(--exists string "${escaped}" true)
  foreach(case unknown invalid bytes both output inplace ignore_get ignore_exists)
    set(args --get i32)
    set(source "${INPUT}")
    set(code 1)
    if(case STREQUAL "unknown")
      set(args --get object.unknown.i32)
    elseif(case STREQUAL "invalid")
      set(source "${CMAKE_CURRENT_LIST_FILE}")
    elseif(case STREQUAL "bytes")
      set(args --get string)
      set(source "${escaped}")
    else()
      set(code 2)
      if(case STREQUAL "both")
        list(APPEND args --exists)
      elseif(case STREQUAL "ignore_get")
        list(APPEND args --ignore-missing)
      elseif(case STREQUAL "ignore_exists")
        set(args --exists i32 --ignore-missing)
      elseif(case STREQUAL "output")
        list(APPEND args --output "${escaped}")
      else()
        list(APPEND args --in-place)
      endif()
    endif()
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" ${args} "${source}"
                    RESULT_VARIABLE rc ERROR_VARIABLE message OUTPUT_VARIABLE result)
    if(case STREQUAL "unknown" AND NOT message MATCHES "InvalidPath.*\\(object\\.unknown\\)")
      message(FATAL_ERROR "Missing failing path in ${message}")
    endif()
    if(NOT rc EQUAL code OR NOT result STREQUAL "")
      message(FATAL_ERROR "Unexpected ${case} result (${rc}) ${message}")
    endif()
  endforeach()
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

# Extra inputs must fail before any file is changed or stdout is written.
if(MODE STREQUAL "file")
  set(first "${WORKDIR}/extra-first.bin")
  set(second "${WORKDIR}/extra-second.bin")
  file(COPY_FILE "${INPUT}" "${first}")
  file(COPY_FILE "${GOLDEN}" "${second}")
  function(check_extra_input)
    foreach(path IN ITEMS first second out)
      file(SHA256 "${${path}}" "before_${path}")
    endforeach()
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" ${ARGN} "${first}" "${second}"
                    RESULT_VARIABLE rc ERROR_VARIABLE message OUTPUT_VARIABLE result)
    if(NOT rc EQUAL 2 OR NOT message MATCHES "unexpected argument" OR NOT result STREQUAL "")
      message(FATAL_ERROR "Expected usage error for ${ARGN} (${rc}) ${message}")
    endif()
    foreach(path IN ITEMS first second out)
      file(SHA256 "${${path}}" after)
      if(NOT after STREQUAL before_${path})
        message(FATAL_ERROR "Unexpected change to ${${path}} for ${ARGN}")
      endif()
    endforeach()
  endfunction()
  check_extra_input(-i "put i32 27")
  check_extra_input(--get i32)
  check_extra_input("put i32 27")
  check_extra_input(-o "${out}" "put i32 27")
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

# File requests use one complete operation. Stdin belongs to the document.
if(MODE STREQUAL "file")
  set(request_file "${WORKDIR}/edit.txt")
  set(envelope "${CMAKE_CURRENT_LIST_DIR}/golden/put-i8.fbrq")
  set(document "${WORKDIR}/file-mode-input.bin")
  set(output "${WORKDIR}/file-mode-output.bin")
  file(WRITE "${request_file}" "patch {\nput i8 99\n}\n")
  file(COPY_FILE "${INPUT}" "${document}")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --request-file "${request_file}"
                  INPUT_FILE "${document}" OUTPUT_FILE "${output}"
                  COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${GOLDEN}" "${output}"
                  COMMAND_ERROR_IS_FATAL ANY)
  file(WRITE "${output}" "existing")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --replay matcher/1 "${envelope}"
                          "${document}" -o "${output}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${GOLDEN}" "${output}"
                  COMMAND_ERROR_IS_FATAL ANY)

  # Leaves the diagnostic in `message`.
  function(expect_file_failure code)
    foreach(path IN ITEMS document output request_file)
      file(SHA256 "${${path}}" "before_${path}")
    endforeach()
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" ${ARGN}
                    RESULT_VARIABLE rc ERROR_VARIABLE message OUTPUT_VARIABLE result)
    if(NOT rc EQUAL code OR message STREQUAL "" OR NOT result STREQUAL "")
      message(FATAL_ERROR "Expected exit ${code} for ${ARGN}, got ${rc} ${message}")
    endif()
    foreach(path IN ITEMS document output request_file)
      file(SHA256 "${${path}}" after)
      if(NOT after STREQUAL before_${path})
        message(FATAL_ERROR "Changed ${${path}} on failure")
      endif()
    endforeach()
    set(message "${message}" PARENT_SCOPE)
  endfunction()
  file(WRITE "${output}" "existing")
  # Explicit false flags must behave exactly like omitted flags. Use a
  # disposable document even for the case that must never replace it.
  foreach(channel IN ITEMS stdout file)
    set(args)
    if(channel STREQUAL "file")
      set(args -o "${output}")
    endif()
    set(stdout "${WORKDIR}/flags-stdout.bin")
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --in-place=false --help=false
                    --get=false --exists=false --request-file=false "${REQUEST}" "${document}" ${args}
                    OUTPUT_FILE "${stdout}" COMMAND_ERROR_IS_FATAL ANY)
    if(channel STREQUAL "file")
      set(actual "${output}")
    else()
      set(actual "${stdout}")
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${actual}" "${GOLDEN}"
                    COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${document}" "${INPUT}"
                    COMMAND_ERROR_IS_FATAL ANY)
  endforeach()
  foreach(flag IN ITEMS in-place get exists help ignore-missing request-file external-limits)
    expect_file_failure(2 "--${flag}=false" "--${flag}" "${REQUEST}" "${document}")
    expect_file_failure(2 "--${flag}=false" "--${flag}=false" "${REQUEST}" "${document}")
  endforeach()
  expect_file_failure(2 --in-place=false -i "${REQUEST}" "${document}")
  expect_file_failure(2 -i --in-place=false "${REQUEST}" "${document}")
  foreach(flag IN ITEMS --in-place=FALSE --in-place=no --in-place=off --in-place= --no-in-place -i=false)
    expect_file_failure(2 "${flag}" "${REQUEST}" "${document}")
  endforeach()
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --in-place=false "${REQUEST}"
                  INPUT_FILE "${document}" OUTPUT_FILE "${output}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${output}" "${GOLDEN}"
                  COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --in-place=true "${REQUEST}" "${document}"
                  COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${document}" "${GOLDEN}"
                  COMMAND_ERROR_IS_FATAL ANY)
  file(COPY_FILE "${INPUT}" "${document}")
  expect_file_failure(2 --in-place=true "${REQUEST}" "${document}" -o "${output}")
  expect_file_failure(1 --ignore-missing=false "delete i8" "${document}")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --ignore-missing=true "delete i8" "${document}"
                  OUTPUT_FILE "${output}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${output}" "${INPUT}"
                  COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" --help=true OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
  file(WRITE "${output}" "existing")
  expect_file_failure(1 --replay other "${envelope}" "${document}" -o "${output}")
  expect_file_failure(1 --bind matcher/1 "put object {number_type:Integer}" -o "${output}")
  set(bound "${WORKDIR}/new.fbrq")
  set(line "patch {insert i32_vector[0] 7; patch {put i8 99}}")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --bind matcher/1 "${line}"
                  OUTPUT_FILE "${bound}" COMMAND_ERROR_IS_FATAL ANY)
  string(LENGTH "${line}" description_bytes)
  math(EXPR shorter "${description_bytes}-1")
  expect_file_failure(1 --max-description-bytes "${shorter}" --describe matcher/1 "${bound}")
  expect_file_failure(2 --max-description-bytes 100 "${REQUEST}" "${document}")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --describe matcher/1 "${bound}"
                  --max-description-bytes "${description_bytes}" OUTPUT_VARIABLE formatted COMMAND_ERROR_IS_FATAL ANY)
  if(NOT formatted STREQUAL "${line}\n")
    message(FATAL_ERROR "Unexpected description: ${formatted}")
  endif()
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --replay matcher/1 "${bound}" "${document}"
                  OUTPUT_FILE "${output}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" "${line}" "${document}"
                  OUTPUT_FILE "${WORKDIR}/direct.bin" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${output}" "${WORKDIR}/direct.bin"
                  COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --bind matcher/1 --request-file=true --ignore-missing=false "${request_file}"
                  -o "${bound}" COMMAND_ERROR_IS_FATAL ANY)
  expect_file_failure(1 --describe other "${bound}")
  expect_file_failure(2 --max-description-bytes 1 --bind a "${REQUEST}" -o "${output}")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --bind matcher/1 "put object {i8:7}"
                  -o "${bound}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --max-builder-bytes 65536
                  --describe matcher/1 "${bound}" OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
  expect_file_failure(1 --max-builder-bytes 0 --describe matcher/1 "${bound}")
  set(shared "${CMAKE_CURRENT_LIST_DIR}/golden/shared.fbrq")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --external-limits --describe matcher/1 "${shared}"
                  RESULT_VARIABLE rc ERROR_VARIABLE message OUTPUT_VARIABLE result)
  if(NOT rc EQUAL 1 OR NOT message MATCHES "ResourceLimit: description exceeds byte limit"
     OR NOT result STREQUAL "")
    message(FATAL_ERROR "Expected shared string expansion to exceed the description limit: ${message}")
  endif()
  file(SIZE "${document}" input_bytes)
  file(SIZE "${GOLDEN}" output_bytes)
  math(EXPR short_input "${input_bytes}-1")
  math(EXPR short_output "${output_bytes}-1")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --external-limits
                  --max-document-bytes "${input_bytes}" --max-output-bytes "${output_bytes}"
                  "${REQUEST}" INPUT_FILE "${document}" OUTPUT_FILE "${output}"
                  COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${GOLDEN}" "${output}"
                  COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --max-document-bytes "${short_input}"
                  "${REQUEST}" INPUT_FILE "${document}" RESULT_VARIABLE rc
                  ERROR_VARIABLE message OUTPUT_VARIABLE result)
  if(NOT rc EQUAL 1 OR NOT message MATCHES "ResourceLimit" OR NOT result STREQUAL "")
    message(FATAL_ERROR "Expected stdin limit refusal: ${message}")
  endif()
  expect_file_failure(1 --max-document-bytes "${short_input}" "${REQUEST}" "${document}" -i)
  expect_file_failure(1 --max-output-bytes "${short_output}" "${REQUEST}" "${document}" -o "${output}")
  expect_file_failure(1 --max-builder-bytes 0 "${REQUEST}" "${document}" -i)
  expect_file_failure(2 --max-builder-bytes 100 --bind a "${REQUEST}" -o "${output}")
  expect_file_failure(1 --max-file-bytes 1 "${REQUEST}" "${document}" -i)
  expect_file_failure(1 --max-request-bytes 1 --request-file "${request_file}" "${document}" -i)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --max-request-bytes 1 --request-file
                  "${request_file}" "${document}" RESULT_VARIABLE rc ERROR_VARIABLE message)
  if(NOT rc EQUAL 1 OR NOT message MATCHES "^fbrequest: ResourceLimit: input exceeds byte limit"
     OR message MATCHES "InvalidRequest")
    message(FATAL_ERROR "Expected one request file limit diagnostic: ${message}")
  endif()
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --request-file "${WORKDIR}/missing.txt"
                  "${document}" RESULT_VARIABLE rc ERROR_VARIABLE message)
  if(NOT rc EQUAL 1 OR NOT message MATCHES "InvalidArgument: cannot open input file")
    message(FATAL_ERROR "Expected an unreadable request file diagnostic: ${message}")
  endif()
  expect_file_failure(1 --max-request-bytes 1 --replay matcher/1 "${bound}" "${document}" -i)
  expect_file_failure(1 --max-output-bytes 1 --bind a "${REQUEST}" -o "${output}")
  expect_file_failure(1 --max-output-bytes "${short_input}" --ignore-missing "delete i8" "${document}" -i)
  foreach(value IN ITEMS 12x -1 2147483648 18446744073709551616)
    expect_file_failure(2 "--max-file-bytes=${value}" "${REQUEST}" "${document}" -i)
  endforeach()
  expect_file_failure(2 --max-document-bytes 4 --max-document-bytes 5 "${REQUEST}" "${document}")
  string(REPEAT "put i8 1; " 64 many)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --bind matcher/1 "patch {${many}put i8 2}"
                  -o "${bound}" COMMAND_ERROR_IS_FATAL ANY)
  expect_file_failure(1 --external-limits --replay matcher/1 "${bound}" "${document}" -i)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --external-limits=false --describe matcher/1
                  "${bound}" OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
  expect_file_failure(1 --external-limits=true --describe matcher/1 "${bound}")
  expect_file_failure(1 --external-limits --describe matcher/1 "${bound}")
  expect_file_failure(1 --describe matcher/1 "${request_file}")
  expect_file_failure(2 --bind= "put i8 1")
  expect_file_failure(2 --describe= "${bound}")
  expect_file_failure(2 --bind a --describe a "${bound}")
  expect_file_failure(2 --describe a "${bound}" "${document}")
  expect_file_failure(2 --describe a "${bound}" -o "${output}")
  expect_file_failure(2 --bind a --request-file "${request_file}" -o "${request_file}")
  expect_file_failure(2 --bind a --replay b "${bound}")
  expect_file_failure(2 --bind a "put i8 1" -i)
  expect_file_failure(1 --replay matcher/1 "${request_file}" "${document}" -i)
  expect_file_failure(2 --request-file --replay matcher/1 "${envelope}" "${document}")
  expect_file_failure(2 --request-file --get "${request_file}" "${document}")
  expect_file_failure(2 --request-file - "${document}")
  expect_file_failure(2 --request-file "${request_file}" "${document}" -o "${request_file}")
  # A diff turns the first document into the second in either form.
  set(delta "${WORKDIR}/delta.txt")
  set(patched "${WORKDIR}/patched.bin")
  function(check_diff before after expected)
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --diff "${before}" "${after}" -o "${delta}"
                    COMMAND_ERROR_IS_FATAL ANY)
    file(READ "${delta}" text)
    if(NOT text STREQUAL "${expected}\n")
      message(FATAL_ERROR "Unexpected diff: ${text}")
    endif()
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --request-file "${delta}" "${before}"
                    -o "${patched}" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${patched}" "${after}"
                    COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --bind matcher/1 --diff "${before}" "${after}"
                    OUTPUT_FILE "${bound}" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --replay matcher/1 "${bound}" "${before}"
                    -o "${patched}" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${patched}" "${after}"
                    COMMAND_ERROR_IS_FATAL ANY)
  endfunction()
  # Copy each document once so that every file has the layout an edit writes.
  set(first "${WORKDIR}/first.bin")
  set(second "${WORKDIR}/second.bin")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" "patch {}" "${INPUT}" -o "${first}"
                  COMMAND_ERROR_IS_FATAL ANY)
  set(change [[patch {put i8 99; put object.string "a\n\"b"; put object_vector[1].i16 -3}]])
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" "${change}" "${first}" -o "${second}"
                  COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --diff "${first}" "${second}"
                  OUTPUT_VARIABLE shown COMMAND_ERROR_IS_FATAL ANY)
  string(REGEX REPLACE "\n$" "" shown "${shown}")
  if(NOT shown MATCHES "^patch {put i8 99; ")
    message(FATAL_ERROR "Unexpected diff on stdout: ${shown}")
  endif()
  check_diff("${first}" "${second}" "${shown}")
  check_diff("${first}" "${first}" "patch {}")

  # Either document can come from stdin.
  foreach(args IN ITEMS "-;${second}" "${first};-" "${first}")
    set(stdin "${second}")
    if(args MATCHES "^-")
      set(stdin "${first}")
    endif()
    execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --diff ${args} INPUT_FILE "${stdin}"
                    OUTPUT_VARIABLE piped COMMAND_ERROR_IS_FATAL ANY)
    if(NOT piped STREQUAL "${shown}\n")
      message(FATAL_ERROR "Unexpected diff from stdin: ${piped}")
    endif()
  endforeach()
  expect_file_failure(2 --diff - -)
  expect_file_failure(2 --diff -)

  # A new struct that contains an array of structs can only be written with
  # the whole document, which has no text form.
  set(untextual "${WORKDIR}/untextual.bin")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" "put nested.tail 5" "${first}" -o "${untextual}"
                  COMMAND_ERROR_IS_FATAL ANY)
  expect_file_failure(1 --diff "${first}" "${untextual}" -o "${output}")
  if(NOT message MATCHES "whole document has to be replaced.*Use --bind ID")
    message(FATAL_ERROR "Expected a hint to use --bind: ${message}")
  endif()
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --bind matcher/1 --diff "${first}" "${untextual}"
                  -o "${bound}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --replay matcher/1 "${bound}" "${first}"
                  -o "${patched}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --diff "${patched}" "${untextual}"
                  OUTPUT_VARIABLE rest COMMAND_ERROR_IS_FATAL ANY)
  if(NOT rest STREQUAL "patch {}\n")
    message(FATAL_ERROR "Replay left a difference: ${rest}")
  endif()

  # Text cannot spell a NaN payload. The error names the field.
  set(nan "${WORKDIR}/nan.bin")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --replay matcher/1
                  "${CMAKE_CURRENT_LIST_DIR}/golden/put-nan-payload.fbrq" "${first}" -o "${nan}"
                  COMMAND_ERROR_IS_FATAL ANY)
  expect_file_failure(1 --diff "${first}" "${nan}" -o "${output}")
  if(NOT message MATCHES "no exact text form \\(f64\\).*Use --bind ID")
    message(FATAL_ERROR "Expected the field with a NaN payload: ${message}")
  endif()
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --bind matcher/1 --diff "${first}" "${nan}"
                  -o "${bound}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --replay matcher/1 "${bound}" "${first}"
                  -o "${patched}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${patched}" "${nan}"
                  COMMAND_ERROR_IS_FATAL ANY)

  # Escapes make this text longer than the binary request. Limits that accept
  # the diff also accept the file it writes.
  string(REPEAT "\\xFF" 300 escapes)
  set(escaped "${WORKDIR}/escaped.bin")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" "put string \"${escapes}\"" "${first}" -o "${escaped}"
                  COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --diff "${first}" "${escaped}" -o "${delta}"
                  COMMAND_ERROR_IS_FATAL ANY)
  file(SIZE "${delta}" delta_bytes)
  math(EXPR shorter "${delta_bytes}-1")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --max-request-bytes "${delta_bytes}"
                  --diff "${first}" "${escaped}" -o "${delta}" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --max-request-bytes "${delta_bytes}"
                  --request-file "${delta}" "${first}" -o "${patched}" COMMAND_ERROR_IS_FATAL ANY)
  expect_file_failure(1 --max-request-bytes "${shorter}" --diff "${first}" "${escaped}" -o "${output}")
  if(NOT message MATCHES "ResourceLimit.*Use --bind ID")
    message(FATAL_ERROR "Expected a limit and a hint: ${message}")
  endif()
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --max-request-bytes "${shorter}" --bind a
                  --diff "${first}" "${escaped}" OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)

  foreach(flag IN ITEMS --get --exists -i --ignore-missing --request-file --replay=a --describe=a --bind=)
    expect_file_failure(2 --diff "${flag}" "${first}" "${second}")
  endforeach()
  expect_file_failure(2 --diff "${first}" "${second}" "${document}")
  expect_file_failure(2 --diff=false --diff "${first}" "${second}")
  expect_file_failure(1 --diff "${request_file}" "${second}")
  if(NOT message MATCHES "edit.txt")
    message(FATAL_ERROR "Expected the name of the first document: ${message}")
  endif()
  expect_file_failure(1 --diff "${first}" "${request_file}")
  if(NOT message MATCHES "edit.txt")
    message(FATAL_ERROR "Expected the name of the second document: ${message}")
  endif()
  expect_file_failure(1 --diff "${WORKDIR}/missing.bin" "${second}")
  # The output cannot replace either document or the schema.
  expect_file_failure(2 --diff "${document}" "${second}" -o "${document}")
  expect_file_failure(2 --diff "${first}" "${document}" -o "${document}")
  string(LENGTH "${shown}" shown_bytes)
  math(EXPR shorter "${shown_bytes}-1")
  execute_process(COMMAND "${TOOL}" -s "${SCHEMA}" --external-limits --max-description-bytes "${shown_bytes}"
                  --diff "${first}" "${second}" OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
  expect_file_failure(1 --max-description-bytes "${shorter}" --diff "${first}" "${second}")
  expect_file_failure(2 --max-description-bytes 100 --bind a --diff "${first}" "${second}")
  expect_file_failure(1 --max-document-bytes "${short_input}" --diff "${first}" "${second}")
  expect_file_failure(1 --max-request-bytes 8 --diff "${first}" "${second}")
  expect_file_failure(1 --max-output-bytes 8 --bind a --diff "${first}" "${second}")

  # Use a disposable schema so a regression cannot corrupt the build fixture.
  function(check_schema_output original_schema)
    set(SCHEMA "${WORKDIR}/protected.bfbs")
    file(COPY_FILE "${original_schema}" "${SCHEMA}")
    file(SHA256 "${SCHEMA}" before)
    expect_file_failure(2 "${REQUEST}" "${document}" -o "${SCHEMA}")
    expect_file_failure(2 --bind matcher/1 "${REQUEST}" -o "${SCHEMA}")
    expect_file_failure(2 --diff "${document}" "${document}" -o "${SCHEMA}")
    expect_file_failure(2 --request-file "${request_file}" "${document}" -o "${WORKDIR}/./protected.bfbs")
    expect_file_failure(2 --replay matcher/1 "${envelope}" "${document}" -o "${SCHEMA}")
    foreach(kind IN ITEMS HARD SYMBOLIC)
      set(alias "${WORKDIR}/protected-${kind}.bfbs")
      file(REMOVE "${alias}")
      set(options)
      if(kind STREQUAL "SYMBOLIC")
        set(options SYMBOLIC)
      endif()
      file(CREATE_LINK "${SCHEMA}" "${alias}" ${options} RESULT link_result)
      if(link_result STREQUAL "0")
        expect_file_failure(2 "${REQUEST}" "${document}" -o "${alias}")
        file(REMOVE "${alias}")
      endif()
    endforeach()
    file(SHA256 "${SCHEMA}" after)
    if(NOT before STREQUAL after)
      message(FATAL_ERROR "Changed schema on failure")
    endif()
  endfunction()
  check_schema_output("${SCHEMA}")
  file(WRITE "${request_file}" "put i32 3\nput i32 4")
  expect_file_failure(1 --request-file "${request_file}" "${document}" -o "${output}")
  file(WRITE "${request_file}" "patch {put i32 3; delete i8}")
  expect_file_failure(1 --request-file "${request_file}" "${document}" -i)
endif()
