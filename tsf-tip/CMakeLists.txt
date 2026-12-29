add_library(azookey_tsf_tip SHARED
  src/BracketEditSession.cpp
  src/CharacterFormEditSession.cpp
  src/AiInputGuard.cpp
  src/CandidateListUIElement.cpp
  src/CandidateUiCoordinator.cpp
  src/CandidateWindow.cpp
  src/CaretRectResolver.cpp
  src/DebugLogBuffer.cpp
  src/DebugWindow.cpp
  src/DelayedActionTimer.cpp
  src/ProofreadDocumentReader.cpp
  src/ProofreadLauncher.cpp
  src/ProofreadSessionServer.cpp
  src/PromptDialog.cpp
  src/PromptDialogModel.cpp
  src/RenderingEngine.cpp
  src/DllMain.cpp
  src/DisplayAttribute.cpp
  src/ForegroundAppDetector.cpp
  src/IpcConnectionState.cpp
  src/IpcReconnectBackoff.cpp
  src/LangBarInputModeItem.cpp
  src/LeftContextReader.cpp
  src/LiveCarry.cpp
  src/ReconversionFunction.cpp
  src/SelectedTextEditSession.cpp
  src/exports.def
  src/SettingsLauncher.cpp
  src/TextService.cpp
  src/ThemeColors.cpp
  src/TipLocalSettings.cpp
  src/TipRuntimeLog.cpp
  src/TipSettingsWriter.cpp
  src/TextServiceFactory.cpp
  resources/azookey_tsf_tip.rc
)

target_include_directories(azookey_tsf_tip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(azookey_tsf_tip
  PRIVATE
    azookey_core
    azookey_ipc
    azookey_learning
    azookey_binary_hardening
    azookey_release_symbols
    azookey_project_options
    azookey_project_warnings
    WIL::WIL
    imm32
    ole32
    oleaut32
    uuid
    shlwapi
    shcore
    shell32
    dwrite
    d3d11
    d2d1
    dcomp
    dwmapi
    dxgi
)
target_compile_definitions(azookey_tsf_tip PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)

add_subdirectory(tools/ime_switch)

if(AZOOKEY_BUILD_TESTS)
  # Compile the shared implementation once with the test-only hooks enabled.
  add_library(azookey_tsf_tip_test_objects OBJECT
    src/BracketEditSession.cpp
    src/CharacterFormEditSession.cpp
    src/AiInputGuard.cpp
    src/CandidateListUIElement.cpp
    src/CandidateUiCoordinator.cpp
    src/CandidateWindow.cpp
  src/CaretRectResolver.cpp
    src/DebugLogBuffer.cpp
    src/DebugWindow.cpp
    src/DelayedActionTimer.cpp
    src/ProofreadDocumentReader.cpp
    src/ProofreadLauncher.cpp
    src/ProofreadSessionServer.cpp
    src/PromptDialog.cpp
    src/PromptDialogModel.cpp
    src/RenderingEngine.cpp
    src/DisplayAttribute.cpp
    src/ForegroundAppDetector.cpp
    src/IpcConnectionState.cpp
    src/IpcReconnectBackoff.cpp
    src/LangBarInputModeItem.cpp
    src/LeftContextReader.cpp
    src/LiveCarry.cpp
    src/ReconversionFunction.cpp
    src/SelectedTextEditSession.cpp
    src/SettingsLauncher.cpp
    src/TextService.cpp
    src/ThemeColors.cpp
    src/TipLocalSettings.cpp
    src/TipRuntimeLog.cpp
    src/TipSettingsWriter.cpp
    src/TextServiceFactory.cpp
  )
  target_include_directories(azookey_tsf_tip_test_objects PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_compile_definitions(azookey_tsf_tip_test_objects PUBLIC
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN AZOOKEY_TSF_TESTING)
  target_link_libraries(azookey_tsf_tip_test_objects
    PUBLIC
      azookey_core
      azookey_ipc
      azookey_learning
      GTest::gtest_main
      azookey_project_options
      azookey_project_warnings
      WIL::WIL
      imm32
      ole32
      oleaut32
      uuid
      shlwapi
      shcore
      shell32
      user32
      gdi32
      dwrite
      d3d11
      d2d1
      dcomp
      dwmapi
      dxgi
  )

  function(add_tsf_tip_unit_test target_name test_source)
    set(one_value_args LABEL TIMEOUT)
    cmake_parse_arguments(TSF_TIP_TEST "" "${one_value_args}" "" ${ARGN})

    add_executable(${target_name} ${test_source} tests/DetachConsoleEnvironment.cpp)
    target_link_libraries(${target_name} PRIVATE azookey_tsf_tip_test_objects)
    set(tsf_tip_discover_args)
    if(TSF_TIP_TEST_LABEL)
      list(APPEND tsf_tip_discover_args LABEL ${TSF_TIP_TEST_LABEL})
    endif()
    if(TSF_TIP_TEST_TIMEOUT)
      list(APPEND tsf_tip_discover_args TIMEOUT ${TSF_TIP_TEST_TIMEOUT})
    endif()
    azookey_discover_tests(${target_name} ${tsf_tip_discover_args})
  endfunction()

  add_executable(tsf_tip_com_smoke_tests
    tests/com_smoke_test.cpp
  )
  target_include_directories(tsf_tip_com_smoke_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_compile_definitions(tsf_tip_com_smoke_tests PRIVATE
    AZOOKEY_TSF_TIP_DLL_PATH="$<TARGET_FILE:azookey_tsf_tip>"
  )
  target_compile_definitions(tsf_tip_com_smoke_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  # ole32/uuid: CoCreateInstance + TSF GUIDs for the registration round-trip test.
  # advapi32: process-elevation check (the round-trip test is skipped unelevated).
  target_link_libraries(tsf_tip_com_smoke_tests
    PRIVATE GTest::gtest_main azookey_project_options azookey_project_warnings
            ole32 uuid advapi32
  )
  add_dependencies(tsf_tip_com_smoke_tests azookey_tsf_tip)
  # Registration smoke cases mutate shared TSF/COM registration state. Keep this
  # target mutually exclusive while unrelated tests continue in parallel.
  azookey_discover_tests(tsf_tip_com_smoke_tests
    LABEL tsf-com
    RESOURCE_LOCK azookey-tsf-com-registration
    TIMEOUT 30)

  # Reads the brand icon the TSF profile points at (uIconIndex 0) straight from
  # the built DLL; it neither loads nor registers the TIP.
  add_executable(tsf_tip_brand_icon_tests tests/brand_icon_test.cpp)
  target_compile_definitions(tsf_tip_brand_icon_tests PRIVATE
    AZOOKEY_TSF_TIP_DLL_PATH="$<TARGET_FILE:azookey_tsf_tip>"
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(tsf_tip_brand_icon_tests PRIVATE
    GTest::gtest_main azookey_project_options azookey_project_warnings shell32 user32 gdi32)
  target_include_directories(tsf_tip_brand_icon_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/resources)
  add_dependencies(tsf_tip_brand_icon_tests azookey_tsf_tip)
  azookey_discover_tests(tsf_tip_brand_icon_tests TIMEOUT 30)

  add_tsf_tip_unit_test(tsf_tip_onkeydown_preedit_tests tests/onkeydown_preedit_test.cpp)
  # The Release object of this one large test source exceeds the default COFF
  # section limit (C1128).
  if(MSVC)
    target_compile_options(tsf_tip_onkeydown_preedit_tests PRIVATE /bigobj)
  endif()
  add_executable(tsf_tip_typo_correction_tracker_tests tests/typo_correction_tracker_test.cpp)
  target_include_directories(tsf_tip_typo_correction_tracker_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(tsf_tip_typo_correction_tracker_tests PRIVATE
    azookey_core GTest::gtest_main azookey_project_options azookey_project_warnings)
  azookey_discover_tests(tsf_tip_typo_correction_tracker_tests)
  add_tsf_tip_unit_test(tsf_tip_keyboard_state_guard_tests tests/keyboard_state_guard_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_live_carry_tests tests/live_carry_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_bracket_edit_session_tests tests/bracket_edit_session_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_character_form_edit_session_tests tests/character_form_edit_session_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_ai_input_guard_tests tests/ai_input_guard_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_prompt_dialog_tests tests/prompt_dialog_test.cpp)
  add_executable(tsf_tip_local_settings_tests src/TipLocalSettings.cpp tests/local_settings_test.cpp)
  target_include_directories(tsf_tip_local_settings_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_compile_definitions(tsf_tip_local_settings_tests PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN AZOOKEY_TSF_TESTING)
  target_link_libraries(tsf_tip_local_settings_tests PRIVATE
    azookey_core GTest::gtest_main azookey_project_options azookey_project_warnings)
  azookey_discover_tests(tsf_tip_local_settings_tests TIMEOUT 30)
  add_executable(tsf_tip_debug_log_buffer_tests src/DebugLogBuffer.cpp tests/debug_log_buffer_test.cpp)
  target_include_directories(tsf_tip_debug_log_buffer_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(tsf_tip_debug_log_buffer_tests PRIVATE
    azookey_core GTest::gtest_main azookey_project_options azookey_project_warnings)
  azookey_discover_tests(tsf_tip_debug_log_buffer_tests TIMEOUT 30)
  add_executable(tsf_tip_runtime_log_tests src/TipRuntimeLog.cpp tests/runtime_log_test.cpp)
  target_include_directories(tsf_tip_runtime_log_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_compile_definitions(tsf_tip_runtime_log_tests PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(tsf_tip_runtime_log_tests PRIVATE
    azookey_core GTest::gtest_main azookey_project_options azookey_project_warnings)
  azookey_discover_tests(tsf_tip_runtime_log_tests RESOURCE_LOCK azookey-runtime-log TIMEOUT 30)
  # The keymap is the pure core map; this target only adds <windows.h> to check
  # the core VK constants against VK_* and needs no TIP objects.
  add_executable(tsf_tip_keymap_tests tests/keymap_test.cpp)
  # The TIP's open/close key classification (OpenCloseKey.h) is header-only.
  target_include_directories(tsf_tip_keymap_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_compile_definitions(tsf_tip_keymap_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(tsf_tip_keymap_tests PRIVATE
    azookey_core GTest::gtest_main azookey_project_options azookey_project_warnings)
  azookey_discover_tests(tsf_tip_keymap_tests TIMEOUT 30)
  # The switch policy is header-only and independent of the TIP objects.
  add_executable(tsf_tip_ime_switch_tests tests/ime_switch_test.cpp)
  target_include_directories(tsf_tip_ime_switch_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tools/ime_switch)
  target_compile_definitions(tsf_tip_ime_switch_tests PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(tsf_tip_ime_switch_tests PRIVATE
    GTest::gtest_main azookey_project_options azookey_project_warnings)
  azookey_discover_tests(tsf_tip_ime_switch_tests TIMEOUT 30)
  add_tsf_tip_unit_test(tsf_tip_staleness_tests tests/staleness_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_ipc_connection_state_tests tests/ipc_connection_state_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_handshake_log_tests tests/handshake_log_test.cpp TIMEOUT 60)
  add_tsf_tip_unit_test(tsf_tip_ipc_reconnect_backoff_tests tests/ipc_reconnect_backoff_test.cpp)
  # The worker against a real Host process that is killed and started again
  # (DEV-1960). The Host runs on its own pipe name, token and data root.
  add_tsf_tip_unit_test(tsf_tip_host_process_reconnect_tests tests/host_process_reconnect_test.cpp
    TIMEOUT 120)
  target_compile_definitions(tsf_tip_host_process_reconnect_tests PRIVATE
    HOST_RECONNECT_TEST_EXE="$<TARGET_FILE:azookey_inference_host>")
  add_dependencies(tsf_tip_host_process_reconnect_tests azookey_inference_host)
  add_tsf_tip_unit_test(tsf_tip_display_attribute_tests tests/display_attribute_test.cpp
    LABEL tsf-com
    TIMEOUT 15)
  add_tsf_tip_unit_test(tsf_tip_activate_uiless_tests tests/activate_uiless_test.cpp
    LABEL tsf-com
    TIMEOUT 15)
  add_tsf_tip_unit_test(tsf_tip_candidate_ui_coordinator_tests tests/candidate_ui_coordinator_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_candidate_window_dpi_tests tests/candidate_window_dpi_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_theme_colors_tests tests/theme_colors_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_langbar_input_mode_tests tests/langbar_input_mode_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_reconversion_function_tests tests/reconversion_function_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_space_candidate_window_tests tests/space_candidate_window_test.cpp
    TIMEOUT 60)
  add_tsf_tip_unit_test(tsf_tip_caret_position_tests tests/caret_position_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_proofread_document_reader_tests
    tests/proofread_document_reader_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_proofread_session_tests tests/proofread_session_test.cpp)
  add_tsf_tip_unit_test(tsf_tip_query_interface_contract_tests
    tests/query_interface_contract_test.cpp
    LABEL tsf-com
    TIMEOUT 15)

  # The operation test (docs/conversion-quality-benchmark-spec.md section 16.5):
  # the policy on a scripted session, and the TIP on an in-process Host.
  add_executable(tsf_tip_interaction_policy_tests tests/interaction_policy_test.cpp)
  target_link_libraries(tsf_tip_interaction_policy_tests PRIVATE
    azookey_core GTest::gtest_main azookey_project_options azookey_project_warnings)
  azookey_discover_tests(tsf_tip_interaction_policy_tests)
  add_tsf_tip_unit_test(tsf_tip_interaction_driver_tests tests/interaction_driver_test.cpp
    TIMEOUT 180)
  target_sources(tsf_tip_interaction_driver_tests PRIVATE tests/InteractionDriver.cpp)
  target_link_libraries(tsf_tip_interaction_driver_tests PRIVATE azookey_host icu)
  target_compile_definitions(tsf_tip_interaction_driver_tests PRIVATE
    AZOOKEY_INTERACTION_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests")

  if(AZOOKEY_BUILD_BENCH)
    # Run by hand on bench/data/interaction_eval.jsonl; not a CTest entry.
    add_executable(azookey_interaction_eval
      tests/interaction_eval_main.cpp tests/InteractionDriver.cpp)
    add_dependencies(azookey_interaction_eval azookey_benchmark_commit_header)
    target_include_directories(azookey_interaction_eval PRIVATE
      "${PROJECT_BINARY_DIR}/bench/generated")
    target_link_libraries(azookey_interaction_eval PRIVATE
      azookey_tsf_tip_test_objects azookey_host azookey_conversion_quality icu)
    target_compile_definitions(azookey_interaction_eval PRIVATE
      AZOOKEY_BENCH_CONFIG="$<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,unknown>")
  endif()
endif()
