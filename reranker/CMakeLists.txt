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
