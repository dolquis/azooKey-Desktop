add_executable(core_tests
  app_profile_resolver_test.cpp
  azik_table_test.cpp
  body_log_gate_test.cpp
  bracket_pairing_test.cpp
  calculator_rewriter_test.cpp
  character_form_cycle_test.cpp
  command_line_test.cpp
  crash_retention_test.cpp
  custom_romaji_test.cpp
  date_time_rewriter_test.cpp
  etw_logger_test.cpp
  gguf_header_test.cpp
  homophone_notes_test.cpp
  input_state_test.cpp
  kana_input_test.cpp
  katakana_rewriter_test.cpp
  live_conversion_chunker_test.cpp
  m59_input_state_test.cpp
  mixed_romaji_splitter_test.cpp
  number_rewriter_test.cpp
  onnx_genai_model_test.cpp
  punctuation_conversion_input_state_test.cpp
  punctuation_rules_test.cpp
  qwerty_adjacency_test.cpp
  redaction_test.cpp
  rewriter_index_test.cpp
  romaji_kana_converter_test.cpp
  simple_converter_test.cpp
  symbol_rewriter_test.cpp
  utf8_test.cpp
)

# number_rewriter_test.cpp and simple_converter_test.cpp both define FindCandidate.
set_source_files_properties(number_rewriter_test.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)

target_link_libraries(core_tests
  PRIVATE azookey_core GTest::gtest_main azookey_project_options azookey_project_warnings
)

azookey_discover_tests(core_tests)

add_executable(crash_reporting_tests crash_reporting_test.cpp)
target_link_libraries(crash_reporting_tests PRIVATE
  azookey_core GTest::gtest azookey_project_options azookey_project_warnings)
if(WIN32)
  target_link_libraries(crash_reporting_tests PRIVATE dbghelp)
endif()
# Crash probes enforce a one-second report deadline. Keep unrelated parallel
# CTest work from starving their worker while retaining the production deadline.
azookey_discover_tests(crash_reporting_tests RUN_SERIAL)

add_executable(runtime_logger_tests
  runtime_logger_test.cpp
)

target_link_libraries(runtime_logger_tests
  PRIVATE azookey_core GTest::gtest_main azookey_project_options azookey_project_warnings
)

# RuntimeLogger uses a component-scoped OS mutex, so logger cases must not compete
# with one another and hit the best-effort write timeout under parallel CTest.
azookey_discover_tests(runtime_logger_tests RESOURCE_LOCK azookey-runtime-log)

# The lattice reads the dictbuild fixtures (lattice/), generated at build time.
add_executable(lattice_tests
  lattice_dictionary_test.cpp
  lattice_test.cpp
)
add_dependencies(lattice_tests dictionary_fixtures)
target_compile_definitions(lattice_tests PRIVATE
  AZOOKEY_DICT_FIXTURE="${CMAKE_BINARY_DIR}/dictbuild/fixtures")
target_link_libraries(lattice_tests
  PRIVATE azookey_core GTest::gtest_main azookey_project_options azookey_project_warnings
)
azookey_discover_tests(lattice_tests)
