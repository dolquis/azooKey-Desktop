# DEV-2637: summary.fallback_rate (conversion-quality-benchmark-spec section 6.3). A build without
# llama.cpp loads a GGUF that is only a header, and its runtime generates nothing, so the model
# converter answers every request with its fallback. It runs azookey_bench itself, the only place
# that hands the engine's flag to the result. Synthetic data only.
foreach(required_variable BENCH_EXE EVAL_DATA PYTHON WORK_DIR)
  if(NOT DEFINED ${required_variable})
    message(FATAL_ERROR "${required_variable} is required")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
execute_process(
  COMMAND "${PYTHON}" -c "import sys; open(sys.argv[1], 'wb').write(b'GGUF' + bytes([3, 0, 0, 0]))"
          "${WORK_DIR}/model.gguf"
  RESULT_VARIABLE result
)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "cannot write the model file: ${result}")
endif()

function(run_bench report_variable)
  execute_process(
    COMMAND "${BENCH_EXE}" --eval "${EVAL_DATA}" --output "${WORK_DIR}/result.json"
            --iterations 1 ${ARGN}
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
  )
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "azookey_bench ${ARGN} failed: ${error}${output}")
  endif()
  file(READ "${WORK_DIR}/result.json" report)
  set(${report_variable} "${report}" PARENT_SCOPE)
endfunction()

run_bench(report --model "${WORK_DIR}/model.gguf")
string(JSON rate GET "${report}" summary fallback_rate)
if(NOT rate EQUAL 1)
  message(FATAL_ERROR "expected summary.fallback_rate 1, got ${rate}")
endif()
# DEV-2887: the mock runtime decodes nothing, so there is no deadline to measure and no rate.
string(FIND "${report}" "timeout_rate" position)
if(NOT position EQUAL -1)
  message(FATAL_ERROR "a run in which the model never decoded has a timeout rate: ${report}")
endif()

run_bench(report)
string(FIND "${report}" "fallback_rate" position)
if(NOT position EQUAL -1)
  message(FATAL_ERROR "a run without a model has a fallback rate: ${report}")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
