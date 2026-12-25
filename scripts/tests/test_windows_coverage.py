"""Windows coverage runner and report contract tests."""

import contextlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import textwrap
import unittest
import unittest.mock
import xml.etree.ElementTree as ET


SCRIPT = Path(__file__).resolve().parents[1] / "windows-coverage.py"
SPEC = importlib.util.spec_from_file_location("windows_coverage", SCRIPT)
COVERAGE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(COVERAGE)

# Stands in for a GoogleTest executable and for CTest. It reports the tests that
# it was asked to run, changed by the behavior file next to its report.
FAKE = """
import json, pathlib, sys
args = dict(a.split("=", 1) for a in sys.argv[1:] if a.startswith("--") and "=" in a)
gtest = "--gtest_flagfile" in args
if gtest:
    flags = pathlib.Path(args["--gtest_flagfile"]).read_text(encoding="utf-8").strip()
    tests = flags[len("--gtest_filter="):].split(":")
    report = pathlib.Path(args["--gtest_output"][len("xml:"):])
else:
    tests = pathlib.Path(sys.argv[sys.argv.index("--tests-from-file") + 1])
    tests = tests.read_text(encoding="utf-8").splitlines()
    report = pathlib.Path(sys.argv[sys.argv.index("--output-junit") + 1])
behavior = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
with open(sys.argv[1] + ".log", "a", encoding="utf-8") as log:
    log.write(json.dumps([gtest, tests, str(pathlib.Path.cwd())]) + "\\n")
tests = [t for t in tests if t not in behavior.get("drop", [])] + behavior.get("add", [])
def case(test):
    if gtest:
        suite, name = test.split(".", 1)
        attributes = f'classname="{suite}" name="{name}" status="run"'
        result = "skipped" if test in behavior.get("skip", []) else "completed"
        body = "<failure/>" if test in behavior.get("fail", []) else ""
        return f'<testcase {attributes} result="{result}">{body}</testcase>'
    return f'<testcase name="{test}" status="run"/>'
if not behavior.get("crash"):
    report.write_text("<testsuites>" + "".join(map(case, tests)) + "</testsuites>",
                      encoding="utf-8")
sys.exit(behavior.get("exit", 0))
"""


def gtest(executable, case, name=None, **properties):
    values = {"WORKING_DIRECTORY": None, "TIMEOUT": 60.0, "DEF_SOURCE_LINE": "a.cpp:1",
              **properties}
    return {"name": name or case,
            "command": [executable, f"--gtest_filter={case}",
                        "--gtest_also_run_disabled_tests"],
            "properties": [{"name": key, "value": value}
                           for key, value in values.items() if value is not None]}


class InventoryTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name) / "ctest.json"

    def read(self, tests):
        # CTest output captured by PowerShell starts with a byte order mark.
        self.path.write_text(json.dumps({"tests": tests}), encoding="utf-8-sig")
        return COVERAGE.read_inventory(self.path)

    def test_groups_cases_by_executable_and_leaves_the_rest_to_ctest(self):
        executables, others = self.read([
            gtest("a.exe", "S.One"), gtest("b.exe", "S.One"), gtest("a.exe", "P/S.Two/0"),
            {"name": "smoke", "command": ["bench.exe"], "properties": []},
            {"name": "missing_NOT_BUILT"},
        ])
        self.assertEqual(executables, {("a.exe", None): ["S.One", "P/S.Two/0"],
                                       ("b.exe", None): ["S.One"]})
        self.assertEqual(others, ["smoke", "missing_NOT_BUILT"])

    def test_identity_ignores_the_parameter_dump_in_the_ctest_name(self):
        case = "Stores/HostStartLoadTest.WaitsForAHeldFile/0"
        first, second = (self.read([gtest("a.exe", case, name=f"{case} # <{dump}>")])
                         for dump in ("90-A1", "18-F7"))
        self.assertEqual(first, second)

    def test_property_that_one_process_cannot_honour_stays_with_ctest(self):
        with contextlib.redirect_stdout(io.StringIO()) as output:
            executables, others = self.read([
                gtest("a.exe", "S.One", ENVIRONMENT=["A=1"]), gtest("a.exe", "S.Two")])
        self.assertIn("::warning::1 GoogleTest cases", output.getvalue())
        self.assertEqual(executables, {("a.exe", None): ["S.Two"]})
        self.assertEqual(others, ["S.One"])

    def test_disabled_tests_are_not_expected(self):
        executables, others = self.read([
            gtest("a.exe", "S.One"), gtest("a.exe", "S.DISABLED_Two", DISABLED=True)])
        self.assertEqual(executables, {("a.exe", None): ["S.One"]})
        self.assertEqual(others, [])

    def test_rejects_invalid_inventory(self):
        for tests in ([], None, [None], [{"name": " "}], [{"name": 1}],
                      [{"name": "a\nb"}], [{"name": "a"}, {"name": "a"}],
                      [gtest("a.exe", "S.One"), gtest("a.exe", "S.One")],
                      [gtest("a.exe", "S.*")], [gtest("a.exe", "S.A:S.B")],
                      [gtest("a.exe", "")]):
            with self.subTest(tests=tests), self.assertRaises(ValueError):
                self.read(tests)
        self.path.write_text("[]", encoding="utf-8")
        with self.assertRaises(ValueError):
            COVERAGE.read_inventory(self.path)


class RunTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.fake = self.root / "fake.py"
        self.fake.write_text(FAKE, encoding="utf-8")
        self.behavior = self.root / "behavior.json"
        self.inventory = self.root / "ctest.json"
        self.write([gtest("a.exe", "S.One", WORKING_DIRECTORY=str(self.root)),
                    gtest("a.exe", "S.Two", WORKING_DIRECTORY=str(self.root)),
                    {"name": "smoke", "command": ["bench.exe"], "properties": []}])
        execute = COVERAGE.execute
        self.addCleanup(setattr, COVERAGE, "execute", execute)
        # Replace only the program; the arguments are the real ones.
        COVERAGE.execute = lambda command, cwd, timeout: execute(
            [sys.executable, str(self.fake), str(self.behavior), *command[1:]], cwd, timeout)

    def write(self, tests):
        self.inventory.write_text(json.dumps({"tests": tests}), encoding="utf-8")

    def run_with(self, timeout=60, **behavior):
        self.behavior.write_text(json.dumps(behavior), encoding="utf-8")
        return COVERAGE.run(self.inventory, self.root / "out", ["ctest"], timeout)

    def test_runs_each_executable_once_in_its_directory(self):
        self.assertEqual(self.run_with(), [])
        log = Path(f"{self.behavior}.log").read_text(encoding="utf-8").splitlines()
        calls = [json.loads(line) for line in log]
        self.assertEqual([call[:2] for call in calls],
                         [[False, ["smoke"]], [True, ["S.One", "S.Two"]]])
        self.assertEqual(Path(calls[1][2]).resolve(), self.root)

    def test_a_case_may_skip_itself(self):
        self.assertEqual(self.run_with(skip=["S.One"]), [])

    def test_reports_every_kind_of_failure(self):
        for behavior, message in (
                ({"fail": ["S.Two"]}, "did not pass: ['S.Two']"),
                ({"drop": ["S.Two"]}, "missing=['S.Two']"),
                ({"add": ["S.Three"]}, "unexpected=['S.Three']"),
                ({"add": ["S.One"]}, "duplicate"),
                ({"exit": 3}, "exit code 3")):
            with self.subTest(behavior=behavior):
                self.assertIn(message, "\n".join(self.run_with(**behavior)))

    def test_an_old_report_does_not_hide_a_crash(self):
        self.assertEqual(self.run_with(), [])
        COVERAGE.check_result(self.root / "out")
        self.assertEqual(len(self.run_with(crash=True)), 2)
        with self.assertRaisesRegex(ValueError, "did not pass"):
            COVERAGE.check_result(self.root / "out")

    def test_an_unfinished_run_leaves_no_result(self):
        self.assertEqual(self.run_with(), [])
        COVERAGE.execute = unittest.mock.Mock(side_effect=KeyboardInterrupt)
        with self.assertRaises(KeyboardInterrupt):
            self.run_with()
        with self.assertRaises(FileNotFoundError):
            COVERAGE.check_result(self.root / "out")

    def test_timeout_is_a_problem_and_the_next_program_still_runs(self):
        self.write([gtest("a.exe", "S.One")])
        self.fake.write_text("import time; time.sleep(60)", encoding="utf-8")
        problems = self.run_with(timeout=0.5)
        self.assertEqual(len(problems), 1)
        self.assertIn("did not finish", problems[0])

    def test_ctest_report_accepts_only_intentional_skips(self):
        path = self.root / "junit.xml"

        def check(attributes, body=""):
            path.write_text(f'<testsuite><testcase name="smoke" {attributes}>{body}'
                            "</testcase></testsuite>", encoding="utf-8")
            COVERAGE.check_ctest_report(path, ["smoke"])

        # CTest writes status=notrun and its CompletionStatus as the message.
        check('status="run"')
        for message in ("SKIP_REGULAR_EXPRESSION_MATCHED", "SKIP_RETURN_CODE=77"):
            check('status="notrun"', f'<skipped message="{message}"/>')
        for attributes, body in (
                ('status="run"', "<failure/>"), ('status="run"', "<error/>"),
                ('status="fail"', ""), ('status="disabled"', ""), ('status="notrun"', ""),
                ('status="run"', '<skipped message="SKIP_REGULAR_EXPRESSION_MATCHED"/>'),
                ('status="notrun"', "<skipped/>"),
                ('status="notrun"', '<skipped message="Unable to find executable"/>'),
                ('status="notrun"', '<skipped message="SKIP_RETURN_CODE=77 trailing"/>')):
            with self.subTest(attributes=attributes, body=body), self.assertRaises(ValueError):
                check(attributes, body)


class ReportTests(unittest.TestCase):
    # b.exe links the same Shared.cpp as a.exe, but never runs line 2.
    REPORT = textwrap.dedent("""\
        <coverage line-rate="0.6" lines-covered="3" lines-valid="5">
          <sources><source>D:</source></sources>
          <packages>
            <package name="D:\\w\\build\\a.exe"><classes>
              <class name="Shared.cpp" filename="w\\core\\src\\Shared.cpp"><lines>
                <line number="1" hits="1"/><line number="2" hits="1"/>
              </lines></class>
            </classes></package>
            <package name="D:\\w\\build\\b.exe"><classes>
              <class name="shared.cpp" filename="W\\core\\src\\shared.cpp"><lines>
                <line number="1" hits="1"/><line number="2" hits="0"/>
              </lines></class>
              <class name="Pipe.cpp" filename="w\\ipc\\src\\Pipe.cpp"><lines>
                <line number="7" hits="0"/>
              </lines></class>
            </classes></package>
          </packages>
        </coverage>
        """)

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.raw = self.root / "raw.xml"
        self.raw.write_text(self.REPORT, encoding="utf-8")
        self.output = self.root / "coverage.xml"

    def test_counts_each_source_line_once(self):
        summary = COVERAGE.report(self.raw, "D:\\w", self.output, ["Pipe.cpp"])
        self.assertIn("**66.67%** (2 of 3 source lines, 2 files)", summary)
        self.assertIn("| `core` | 100.00% | 2 | 2 |", summary)
        self.assertIn("| `ipc` | 0.00% | 0 | 1 |", summary)
        root = ET.parse(self.output).getroot()
        self.assertEqual((root.get("lines-covered"), root.get("lines-valid")), ("2", "3"))
        self.assertEqual([entry.get("filename") for entry in root.iter("class")],
                         ["core/src/Shared.cpp", "ipc/src/Pipe.cpp"])

    def test_rejects_a_report_without_the_required_data(self):
        with self.assertRaisesRegex(ValueError, "Missing.cpp"):
            COVERAGE.report(self.raw, "D:\\w", self.output, ["Missing.cpp"])
        with self.assertRaisesRegex(ValueError, "outside"):
            COVERAGE.report(self.raw, "D:\\other", self.output, [])
        self.raw.write_text("<coverage/>", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "no instrumented"):
            COVERAGE.report(self.raw, "D:\\w", self.output, [])
        self.assertFalse(self.output.exists())

    def test_command_line_appends_the_summary_and_reports_errors(self):
        summary = self.root / "summary.md"
        summary.write_text("before\n", encoding="utf-8")
        (self.root / COVERAGE.RESULT_NAME).write_text('{"tests": 1, "problems": []}',
                                                      encoding="utf-8")
        command = [sys.executable, str(SCRIPT), "report", "--cobertura", str(self.raw),
                   "--tests-dir", str(self.root),
                   "--source-root", "D:\\w", "--output", str(self.output),
                   "--summary", str(summary)]
        subprocess.run(command, check=True, capture_output=True)
        self.assertTrue(summary.read_text(encoding="utf-8").startswith("before\n## Windows"))
        failed = subprocess.run([*command, "--require-file", "Missing.cpp"],
                                capture_output=True, text=True, check=False)
        self.assertEqual(failed.returncode, 1)
        self.assertIn("Missing.cpp", failed.stderr)


if __name__ == "__main__":
    unittest.main()
