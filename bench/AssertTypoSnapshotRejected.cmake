if(NOT DEFINED BENCH_EXE OR NOT DEFINED EVAL_DATA OR NOT DEFINED SNAPSHOT OR NOT DEFINED WORK_DIR)
  message(FATAL_ERROR "BENCH_EXE, EVAL_DATA, SNAPSHOT and WORK_DIR are required")
endif()

# conversion-quality-benchmark-spec section 7: a snapshot of other evaluation data, or one that
# cannot be read, stops the run with exit code 2 before any result is written.
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

function(expect_rejected name snapshot expected_error)
  set(output "${WORK_DIR}/${name}.json")
  execute_process(
    COMMAND "${BENCH_EXE}" --eval "${EVAL_DATA}" --typo-mode rank --typo-snapshot "${snapshot}"
            --output "${output}"
    RESULT_VARIABLE bench_result
    OUTPUT_VARIABLE bench_stdout
    ERROR_VARIABLE bench_stderr
  )
  if(NOT bench_result EQUAL 2)
    message(FATAL_ERROR "${name}: expected exit code 2, got ${bench_result}: ${bench_stderr}")
  endif()
  if(NOT bench_stderr MATCHES "${expected_error}")
    message(FATAL_ERROR "${name}: the error was not reported: ${bench_stderr}")
  endif()
  if(EXISTS "${output}")
    message(FATAL_ERROR "${name}: the rejected run wrote ${output}")
  endif()
endfunction()

expect_rejected(other_eval "${SNAPSHOT}" "the typo snapshot was built from other evaluation data")
expect_rejected(missing "${WORK_DIR}/no-such-snapshot.jsonl" "failed to open")
