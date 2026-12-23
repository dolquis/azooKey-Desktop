# DEV-2155: --tiny-reranker prints what the reranker did with the warm-up and the measured
# requests. Synthetic data only. No expectation depends on how long an inference takes.
foreach(required_variable BENCH_EXE EVAL_DATA MODEL WORK_DIR WITH_ONNXRUNTIME)
  if(NOT DEFINED ${required_variable})
    message(FATAL_ERROR "${required_variable} is required")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
file(STRINGS "${EVAL_DATA}" cases ENCODING UTF-8)
list(LENGTH cases case_count)
math(EXPR requests "${case_count} * 2")

function(run_bench result_variable stdout_variable stderr_variable)
  execute_process(
    COMMAND "${BENCH_EXE}" --eval "${EVAL_DATA}" --output "${WORK_DIR}/result.json"
            --iterations 2 ${ARGN}
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
  )
  set(${result_variable} "${result}" PARENT_SCOPE)
  set(${stdout_variable} "${output}" PARENT_SCOPE)
  set(${stderr_variable} "${error}" PARENT_SCOPE)
endfunction()

function(expect_output output expected)
  string(FIND "${output}" "${expected}" position)
  if(position EQUAL -1)
    message(FATAL_ERROR "expected '${expected}' in: ${output}")
  endif()
endfunction()

run_bench(result output error --tiny-reranker off)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "--tiny-reranker off failed: ${error}${output}")
endif()
expect_output("${output}"
  "tiny_rerank_warmup mode=off requests=3 applied=0 unlogged=0 reasons=disabled:3 ")
expect_output("${output}"
  "tiny_rerank mode=off warmup=3 requests=${requests} applied=0 unlogged=0 reasons=disabled:${requests} ")

run_bench(result output error --tiny-reranker off --tiny-reranker-warmup 0)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "--tiny-reranker-warmup 0 failed: ${error}${output}")
endif()
expect_output("${output}"
  "tiny_rerank_warmup mode=off requests=0 applied=0 unlogged=0 reasons=none first=none")
expect_output("${output}" "tiny_rerank mode=off warmup=0 requests=${requests} ")

# The result records the reranker and its counts.
file(READ "${WORK_DIR}/result.json" report)
string(JSON mode GET "${report}" config tiny_reranker)
string(JSON model_sha GET "${report}" config tiny_reranker_model_sha256)
string(JSON counted GET "${report}" tiny_reranker requests)
string(JSON disabled GET "${report}" tiny_reranker not_applied disabled)
if(NOT mode STREQUAL "off" OR NOT model_sha STREQUAL "none" OR
   NOT counted EQUAL requests OR NOT disabled EQUAL requests)
  message(FATAL_ERROR "unexpected tiny reranker record: ${report}")
endif()

# Without the option the run has no reranker output, and the result is the one of before.
run_bench(result output error)
string(FIND "${output}" "tiny_rerank" unexpected)
if(NOT result EQUAL 0 OR NOT unexpected EQUAL -1)
  message(FATAL_ERROR "a run without --tiny-reranker changed: ${error}${output}")
endif()
file(READ "${WORK_DIR}/result.json" report)
string(FIND "${report}" "tiny_reranker" unexpected)
if(NOT unexpected EQUAL -1)
  message(FATAL_ERROR "a result without --tiny-reranker names the reranker: ${report}")
endif()

function(expect_rejected message_text)
  run_bench(result output error ${ARGN})
  if(result EQUAL 0)
    message(FATAL_ERROR "accepted: ${ARGN}")
  endif()
  expect_output("${error}" "${message_text}")
endfunction()

expect_rejected("require --tiny-reranker" --tiny-reranker-model "${MODEL}")
expect_rejected("require --tiny-reranker" --tiny-reranker-warmup 1)
expect_rejected("must be on or off" --tiny-reranker maybe)
expect_rejected("with a file" --tiny-reranker on)
expect_rejected("with a file" --tiny-reranker on --tiny-reranker-model "${WORK_DIR}/missing.onnx")
expect_rejected("requires --tiny-reranker on" --tiny-reranker off --tiny-reranker-model "${MODEL}")
expect_rejected("without --trace" --tiny-reranker off --trace
                --trace-output "${WORK_DIR}/trace.jsonl")

# With ONNX Runtime the model loads and reranks in the bench; without it the run stops.
run_bench(result output error --tiny-reranker on --tiny-reranker-model "${MODEL}"
          --tiny-reranker-warmup 0)
if(WITH_ONNXRUNTIME)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "--tiny-reranker on failed: ${error}${output}")
  endif()
  expect_output("${output}" "tiny_rerank mode=on warmup=0 requests=${requests} ")
  file(READ "${WORK_DIR}/result.json" report)
  string(JSON model_sha GET "${report}" config tiny_reranker_model_sha256)
  file(SHA256 "${MODEL}" expected_sha)
  if(NOT model_sha STREQUAL expected_sha)
    message(FATAL_ERROR "unexpected model hash ${model_sha}, the file is ${expected_sha}")
  endif()
  # A slow machine can time out every request, but the model must have loaded and run.
  string(REGEX MATCH "tiny_rerank mode=on [^\r\n]*first=(applied|timeout)" ran "${output}")
  if(ran STREQUAL "")
    message(FATAL_ERROR "the model did not run: ${output}")
  endif()
elseif(result EQUAL 0)
  message(FATAL_ERROR "--tiny-reranker on ran without ONNX Runtime: ${output}")
else()
  expect_output("${error}" "the tiny reranker did not load")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
