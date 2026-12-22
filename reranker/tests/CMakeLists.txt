add_executable(reranker_feature_tests feature_extractor_test.cpp)
target_link_libraries(reranker_feature_tests
  PRIVATE azookey_reranker azookey_json GTest::gtest_main azookey_project_warnings
)
target_compile_definitions(reranker_feature_tests PRIVATE
  AZOOKEY_FEATURES_V1_GOLDEN="${CMAKE_CURRENT_SOURCE_DIR}/features_v1_golden.json")
azookey_discover_tests(reranker_feature_tests)

add_executable(tiny_reranker_runtime_tests tiny_reranker_runtime_test.cpp)
target_link_libraries(tiny_reranker_runtime_tests
  PRIVATE azookey_reranker GTest::gtest_main azookey_project_warnings
)
azookey_discover_tests(tiny_reranker_runtime_tests)

if(AZOOKEY_ONNXRUNTIME_DIR)
  add_executable(onnx_tiny_reranker_tests onnx_tiny_reranker_test.cpp)
  target_link_libraries(onnx_tiny_reranker_tests
    PRIVATE azookey_reranker GTest::gtest_main azookey_project_warnings
  )
  target_compile_definitions(onnx_tiny_reranker_tests PRIVATE
    AZOOKEY_ONNXRUNTIME_DLL="${AZOOKEY_ONNXRUNTIME_DIR}/lib/onnxruntime.dll")
  # The production factory looks beside the executable, as in inference-host/CMakeLists.txt.
  set_property(TARGET onnx_tiny_reranker_tests APPEND PROPERTY LINK_DEPENDS
    "${AZOOKEY_ONNXRUNTIME_DIR}/lib/onnxruntime.dll")
  add_custom_command(TARGET onnx_tiny_reranker_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${AZOOKEY_ONNXRUNTIME_DIR}/lib/onnxruntime.dll"
      "$<TARGET_FILE_DIR:onnx_tiny_reranker_tests>/onnxruntime.dll"
  )
  azookey_discover_tests(onnx_tiny_reranker_tests)
endif()
