add_test(NAME azookey_test_log_environment_probe
  COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertTestLogEnvironmentCleared.cmake")

# Runs the probe through a second ctest that starts with every log variable set.
# It reads only this directory, so it leaves the outer run's Testing/ logs alone.
include("${CMAKE_CURRENT_SOURCE_DIR}/TestLogVariables.cmake")
set(azookey_test_log_settings)
foreach(name IN LISTS azookey_test_log_variables)
  list(APPEND azookey_test_log_settings "${name}=1")
endforeach()
add_test(NAME azookey_test_log_environment
  COMMAND "${CMAKE_COMMAND}" -E env ${azookey_test_log_settings}
          "${CMAKE_CTEST_COMMAND}" --test-dir "${CMAKE_CURRENT_BINARY_DIR}"
          -C "$<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,NoConfig>"
          -R "^azookey_test_log_environment_probe$" --no-tests=error --output-on-failure)
set_tests_properties(azookey_test_log_environment azookey_test_log_environment_probe
  PROPERTIES TIMEOUT 60)
