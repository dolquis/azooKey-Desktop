add_library(azookey_compat_test_support STATIC
  runner/CaseSelection.cpp
  runner/CaseSupport.cpp
  runner/ClipboardIsolation.cpp
  runner/EditorFocus.cpp
  runner/ReadObservation.cpp
  runner/ReportWriter.cpp
  runner/Scenario.cpp
  runner/ScreenshotCapture.cpp
  runner/TargetConfigLoader.cpp
  runner/WindowOwnership.cpp
)
target_include_directories(azookey_compat_test_support
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(azookey_compat_test_support
  PUBLIC azookey_ipc azookey_project_options
  PRIVATE azookey_project_warnings advapi32 ole32 shell32 windowscodecs
)

add_executable(compat_test
  runner/CompatRunner.cpp
  cases/C001_basic_input.cpp
  cases/C002_backspace.cpp
  cases/C003_escape.cpp
  cases/C004_candidate_position.cpp
  cases/C005_monitor_clamp.cpp
  cases/C006_dpi_scaling.cpp
  cases/C007_surrogate_pair.cpp
  cases/C008_undo_redo.cpp
  cases/C009_focus_transition.cpp
  cases/C010_host_recovery.cpp
  cases/C011_shortcut_routing.cpp
  cases/C012_romanization.cpp
  cases/C013_host_hang.cpp
  cases/HostHangWatchdogClient.cpp
  cases/C014_extra_romaji.cpp
  cases/C015_candidate_keys.cpp
  cases/C016_fast_input.cpp
  cases/C017_control_backspace.cpp
  cases/C018_live_conversion.cpp
  cases/C019_prediction_window.cpp
)
target_link_libraries(compat_test
  PRIVATE
    azookey_compat_test_support
    azookey_project_options
    azookey_project_warnings
    ole32
    shcore
    user32
    uiautomationcore
)
target_compile_definitions(compat_test
  PRIVATE
    AZOOKEY_COMPAT_DEFAULT_TARGET="${CMAKE_CURRENT_SOURCE_DIR}/targets/notepad.json"
)

add_executable(compat_host_hang_watchdog
  cases/HostHangWatchdogMain.cpp
)
target_include_directories(compat_host_hang_watchdog
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(compat_host_hang_watchdog
  PRIVATE azookey_project_options azookey_project_warnings
)
add_dependencies(compat_test compat_host_hang_watchdog)

if(AZOOKEY_BUILD_TESTS)
  add_executable(compat_test_unit_tests
    tests/compat_test_unit_tests.cpp
  )
  target_link_libraries(compat_test_unit_tests
    PRIVATE
      azookey_compat_test_support
      GTest::gtest_main
      azookey_project_options
      azookey_project_warnings
  )
  target_compile_definitions(compat_test_unit_tests
    PRIVATE
      AZOOKEY_COMPAT_TARGETS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/targets"
  )
  azookey_discover_tests(compat_test_unit_tests)
endif()
