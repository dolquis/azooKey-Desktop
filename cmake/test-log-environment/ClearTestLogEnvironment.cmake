# CTest includes this file (TEST_INCLUDE_FILES) while it reads the tests, so it
# runs inside the ctest process and every test inherits the result. A developer
# who dogfoods with AZOOKEY_LOG=1 would otherwise have the tests write into the
# real user logs under %LOCALAPPDATA%\azooKey\logs.
#
# Tests that check logging set these variables themselves, in the test process or
# through the ENVIRONMENT test property, and both still apply.
include("${CMAKE_CURRENT_LIST_DIR}/TestLogVariables.cmake")
foreach(azookey_test_log_variable IN LISTS azookey_test_log_variables)
  unset(ENV{${azookey_test_log_variable}})
endforeach()
