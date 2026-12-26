import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "summarize-msvc-analyze.py"
SPEC = importlib.util.spec_from_file_location("summarize_msvc_analyze", SCRIPT)
module = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(module)

ROOT = r"D:\repo"
LOG = "\n".join(
    [
        r"[1/2] Building CXX object core\CMakeFiles\azookey_core.dir\src\A.cpp.obj",
        r"D:\repo\core\include\A.h(12) : warning C6011: Dereferencing NULL pointer 'p'. ",
        r"D:\repo\core\src\A.cpp(3): warning C4244: conversion, possible loss of data",
        r"C:\SDK\um\winbase.h(9) : warning C6386: Buffer overrun",
        r"[2/2] Building CXX object core\CMakeFiles\azookey_core.dir\src\B.cpp.obj",
        r"D:\repo\core\include\A.h(12) : warning C6011: Dereferencing NULL pointer 'p'. ",
        r"D:\repo\tsf-tip\src\B.cpp(40,5): warning C28251: Inconsistent annotation for 'a|b'",
    ]
)


class SummarizeMsvcAnalyzeTest(unittest.TestCase):
    def run_script(self, log: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "build.log"
            path.write_text(log, encoding="utf-8")
            return subprocess.run(
                [sys.executable, str(SCRIPT), str(path), "--root", ROOT],
                capture_output=True,
                encoding="utf-8",
            )

    def test_keeps_analysis_warnings_of_the_repository_once(self):
        findings = module.parse_findings(LOG, ROOT)
        self.assertEqual(
            [(f.path, f.line, f.rule) for f in findings],
            [("core/include/A.h", 12, "C6011"), ("tsf-tip/src/B.cpp", 40, "C28251")],
        )

    def test_summary_lists_rules_files_and_escaped_messages(self):
        summary = module.render(module.parse_findings(LOG, ROOT))
        self.assertIn("Findings: 2", summary)
        self.assertIn("| `C6011` | 1 |", summary)
        self.assertIn("| `tsf-tip/src/B.cpp` | 1 |", summary)
        self.assertIn(r"'a\|b'", summary)

    def test_findings_do_not_fail_the_run(self):
        self.assertEqual(self.run_script(LOG).returncode, 0)

    def test_log_without_a_compile_step_fails(self):
        result = self.run_script("ninja: no work to do.\n")
        self.assertEqual(result.returncode, 1)
        self.assertIn("nothing was analyzed", result.stderr)

    def test_log_with_an_ignored_option_fails(self):
        result = self.run_script(LOG + "\ncl : Command line warning D9040 : ignoring option '/analyze'")
        self.assertEqual(result.returncode, 1)
        self.assertIn("D9040", result.stderr)


if __name__ == "__main__":
    unittest.main()
