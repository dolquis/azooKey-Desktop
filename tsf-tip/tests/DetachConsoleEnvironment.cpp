// Linked into every TIP unit test. Drawing the candidate window makes the
// display driver start about twenty threads. In a process attached to a console,
// each thread start holds the loader lock while it waits for the console host,
// so a fake Host thread stalls and a test waiting for it times out (DEV-2703).
#include <Windows.h>
#include <gtest/gtest.h>

namespace {

bool IsConsole(DWORD standard_handle) {
  DWORD mode = 0;
  return GetConsoleMode(GetStdHandle(standard_handle), &mode) != FALSE;
}

class DetachFromConsole final : public ::testing::Environment {
 public:
  void SetUp() override {
    // Output written to a console would be lost, so a test run by hand in a
    // terminal stays attached. CTest reads the output through pipes.
    if (!IsConsole(STD_OUTPUT_HANDLE) && !IsConsole(STD_ERROR_HANDLE)) FreeConsole();
  }
};

[[maybe_unused]] ::testing::Environment* const kDetachFromConsole =
    ::testing::AddGlobalTestEnvironment(new DetachFromConsole);

}  // namespace
