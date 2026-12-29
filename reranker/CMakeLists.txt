find_package(Threads REQUIRED)
add_library(azookey_reranker STATIC src/FeatureExtractor.cpp src/OnnxTinyReranker.cpp
  src/TinyRerankerRuntime.cpp)
# OnnxTinyReranker.cpp includes <Windows.h>.
set_source_files_properties(src/OnnxTinyReranker.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
target_include_directories(azookey_reranker PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(azookey_reranker
  PUBLIC azookey_core PRIVATE Threads::Threads azookey_project_warnings
)
if(AZOOKEY_ONNXRUNTIME_DIR)
  # Only the C API header: the DLL is loaded at run time, never linked.
  target_include_directories(azookey_reranker SYSTEM PRIVATE "${AZOOKEY_ONNXRUNTIME_DIR}/include")
  target_compile_definitions(azookey_reranker PRIVATE AZOOKEY_WITH_ONNXRUNTIME=1)
endif()

# The M56 training tools. Their model tests need the locked dependencies of
# reranker/training and are always skipped here.
if(AZOOKEY_BUILD_TESTS)
  find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
  add_test(NAME reranker_m52_exclusion_check
    COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/scripts/check_reranker_m52_exclusions.py")
  add_test(NAME reranker_m52_exclusion_check_tests
    COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/scripts/tests/test_check_reranker_m52_exclusions.py")
  add_test(NAME tiny_reranker_training_python_tests
    COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/scripts/tests/test_tiny_reranker.py")
  set_tests_properties(tiny_reranker_training_python_tests PROPERTIES
    ENVIRONMENT "AZOOKEY_SKIP_MODEL_TESTS=1")
endif()
