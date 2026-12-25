#!/usr/bin/env python3
"""Run the CTest inventory for OpenCppCoverage and summarize its report.

``run`` is the program that OpenCppCoverage starts with --cover_children.
OpenCppCoverage loads the symbols again for every process, and CTest starts one
process per GoogleTest case. ``run`` therefore starts each GoogleTest executable
once with all of its registered cases, and leaves the other tests to CTest. It
fails unless the cases that ran are exactly the cases that CTest registered.

``report`` counts every source line once. OpenCppCoverage writes one Cobertura
package per executable, and its totals count a line again for each executable
that links it. It also requires the result that ``run`` left, so that the outcome
of the tests does not depend on the exit code that OpenCppCoverage passes on.
"""

import argparse
from collections import Counter
import json
import os
from pathlib import Path, PureWindowsPath
import re
import subprocess
import sys
import xml.etree.ElementTree as ET


GTEST_FILTER = "--gtest_filter="
GTEST_DISABLED = "--gtest_also_run_disabled_tests"
RESULT_NAME = "result.json"
# Properties that a test may have and still share one process with the rest of
# its executable; --timeout replaces TIMEOUT. A test with any other property
# (environment, fixtures, WILL_FAIL, ...) stays with CTest.
GTEST_PROPERTIES = {"DEF_SOURCE_LINE", "LABELS", "RESOURCE_LOCK", "RUN_SERIAL",
                    "SKIP_REGULAR_EXPRESSION", "TIMEOUT", "WORKING_DIRECTORY"}


def read_inventory(path):
    """Split the CTest JSON into GoogleTest executables and remaining tests."""
    inventory = json.loads(Path(path).read_text(encoding="utf-8-sig"))
    tests = inventory.get("tests") if isinstance(inventory, dict) else None
    if not isinstance(tests, list) or not tests:
        raise ValueError("CTest inventory must contain a nonempty tests array")
    executables = {}
    others = []
    unsupported = Counter()
    for test in tests:
        name = test.get("name") if isinstance(test, dict) else None
        if not isinstance(name, str) or not name.strip():
            raise ValueError("CTest inventory contains an invalid test")
        properties = {item["name"]: item.get("value")
                      for item in test.get("properties", [])}
        if properties.get("DISABLED"):
            continue
        # An unbuilt executable has no command. CTest reports it as a failure.
        command = test.get("command", [])
        is_gtest = (len(command) == 3 and command[1].startswith(GTEST_FILTER)
                    and command[2] == GTEST_DISABLED)
        extra = set(properties) - GTEST_PROPERTIES
        if is_gtest and extra:
            unsupported.update(extra)
        if is_gtest and not extra:
            # The filter, unlike the CTest name, never contains GoogleTest's
            # dump of a parameter, whose bytes can change with each build.
            case = command[1][len(GTEST_FILTER):]
            if not case or re.search(r"[*?:\s]", case):
                raise ValueError(f"unsupported GoogleTest filter: {case!r}")
            directory = properties.get("WORKING_DIRECTORY")
            executables.setdefault((command[0], directory), []).append(case)
        else:
            if any(char in name for char in "\r\n\0"):
                raise ValueError(f"unsupported CTest name: {name!r}")
            others.append(name)
    for (executable, _), cases in executables.items():
        require_unique(cases, executable)
    require_unique(others, "CTest inventory")
    # Correct but slow. A new CMake version could add a harmless property to
    # every test, which belongs in GTEST_PROPERTIES.
    for name, count in sorted(unsupported.items()):
        print(f"::warning::{count} GoogleTest cases run one process each, "
              f"because of the CTest property {name}", flush=True)
    return executables, others


def require_unique(names, label):
    duplicates = sorted(name for name, count in Counter(names).items() if count > 1)
    if duplicates:
        raise ValueError(f"{label} contains duplicate tests: {duplicates}")


def compare(expected, actual):
    require_unique(actual, "report")
    missing = sorted(set(expected) - set(actual))
    unexpected = sorted(set(actual) - set(expected))
    if missing or unexpected:
        raise ValueError(f"tests differ: missing={missing}, unexpected={unexpected}")


def check_gtest_report(path, expected):
    """Require every expected case to have completed or skipped itself."""
    cases = list(ET.parse(path).getroot().iter("testcase"))
    compare(expected, [f"{case.get('classname')}.{case.get('name')}" for case in cases])
    failed = [f"{case.get('classname')}.{case.get('name')}" for case in cases
              if case.find("failure") is not None or case.get("status") != "run"
              or case.get("result") not in ("completed", "skipped")]
    if failed:
        raise ValueError(f"tests did not pass: {failed}")


def check_ctest_report(path, expected):
    root = ET.parse(path).getroot()
    if root.tag not in ("testsuite", "testsuites"):
        raise ValueError("JUnit root must be testsuite or testsuites")
    cases = list(root.iter("testcase"))
    compare(expected, [case.get("name") for case in cases])
    for case in cases:
        skipped = case.findall("skipped")
        # CTest uses notrun for both intentional skips and execution problems.
        # Only these CompletionStatus values indicate a test ran and chose to skip.
        legitimate_skip = (
            case.get("status") == "notrun" and len(skipped) == 1
            and re.fullmatch(r"SKIP_REGULAR_EXPRESSION_MATCHED|SKIP_RETURN_CODE=[0-9]+",
                             skipped[0].get("message", "")) is not None
        )
        if (case.find("failure") is not None or case.find("error") is not None
                or case.get("status") in ("fail", "failed", "error", "disabled")
                or ((case.get("status") == "notrun" or skipped) and not legitimate_skip)):
            raise ValueError(f"test did not pass: {case.get('name')}")


def execute(command, cwd, timeout):
    """Run a command, and stop its whole process tree on timeout."""
    process = subprocess.Popen(command, cwd=cwd)
    try:
        return process.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        if os.name == "nt":
            subprocess.run(["taskkill", "/T", "/F", "/PID", str(process.pid)], check=False)
        else:
            process.kill()
        process.wait()
        raise


def run(ctest_json, output_dir, ctest_command, timeout):
    """Run the inventory serially. Return a list of problems."""
    executables, others = read_inventory(ctest_json)
    output_dir = Path(output_dir).resolve()
    output_dir.mkdir(parents=True, exist_ok=True)
    result = output_dir / RESULT_NAME
    result.unlink(missing_ok=True)
    jobs = []
    if others:
        names = output_dir / "ctest-tests.txt"
        names.write_text("\n".join(others) + "\n", encoding="utf-8")
        report = output_dir / "ctest-junit.xml"
        jobs.append(("CTest", [*ctest_command, "--no-tests=error", "--parallel", "1",
                               "--tests-from-file", str(names),
                               "--output-junit", str(report)],
                     None, report, check_ctest_report, others))
    for index, ((executable, directory), cases) in enumerate(executables.items(), 1):
        stem = f"{index:03d}-{PureWindowsPath(executable).stem}"
        flags = output_dir / f"{stem}.flags"
        flags.write_text(GTEST_FILTER + ":".join(cases) + "\n", encoding="utf-8")
        report = output_dir / f"{stem}.xml"
        jobs.append((stem, [executable, f"--gtest_flagfile={flags}",
                            f"--gtest_output=xml:{report}"],
                     directory, report, check_gtest_report, cases))
    problems = []
    for label, command, directory, report, check, expected in jobs:
        print(f"::group::{label} ({len(expected)} tests)", flush=True)
        # A report from an earlier run must not stand in for this one.
        report.unlink(missing_ok=True)
        try:
            code = execute(command, directory, timeout)
            if code != 0:
                problems.append(f"{label}: exit code {code}")
            check(report, expected)
        except subprocess.TimeoutExpired:
            problems.append(f"{label}: did not finish in {timeout} seconds")
        except (OSError, ValueError, ET.ParseError) as error:
            problems.append(f"{label}: {error}")
        print("::endgroup::", flush=True)
    total = len(others) + sum(map(len, executables.values()))
    print(f"{total} tests, {len(executables)} GoogleTest executables, "
          f"{len(problems)} problems", flush=True)
    result.write_text(json.dumps({"tests": total, "problems": problems}, indent=2) + "\n",
                      encoding="utf-8")
    return problems


def check_result(tests_dir):
    """Require a finished ``run`` without problems."""
    result = json.loads((Path(tests_dir) / RESULT_NAME).read_text(encoding="utf-8"))
    if result["problems"] or not result["tests"]:
        raise ValueError(f"the test run did not pass: {result}")


def read_lines(cobertura, source_root):
    """Return {repository path: {line number: hits}} with each line once."""
    root = ET.parse(cobertura).getroot()
    source = root.findtext("sources/source") or ""
    prefix = str(PureWindowsPath(source_root)).rstrip("\\") + "\\"
    spelling = {}
    files = {}
    for entry in root.iter("class"):
        filename = entry.get("filename", "")
        path = str(PureWindowsPath(source + "\\" + filename if source else filename))
        if not path.lower().startswith(prefix.lower()):
            raise ValueError(f"source file is outside the source root: {path}")
        path = path[len(prefix):].replace("\\", "/")
        lines = files.setdefault(spelling.setdefault(path.lower(), path), {})
        for line in entry.iterfind("lines/line"):
            number = int(line.get("number", ""))
            lines[number] = max(lines.get(number, 0), int(line.get("hits", "")))
    return files


def totals(files):
    valid = sum(len(lines) for lines in files.values())
    covered = sum(1 for lines in files.values() for hits in lines.values() if hits)
    return covered, valid


def rate(covered, valid):
    return covered / valid if valid else 0.0


def write_cobertura(areas, output):
    covered, valid = totals({path: lines for files in areas.values()
                             for path, lines in files.items()})
    root = ET.Element("coverage", {
        "line-rate": f"{rate(covered, valid):.6f}", "branch-rate": "0",
        "lines-covered": str(covered), "lines-valid": str(valid),
        "branches-covered": "0", "branches-valid": "0",
        "complexity": "0", "timestamp": "0", "version": "0"})
    ET.SubElement(ET.SubElement(root, "sources"), "source").text = "."
    packages = ET.SubElement(root, "packages")
    for area, files in areas.items():
        package = ET.SubElement(packages, "package", {
            "name": area, "line-rate": f"{rate(*totals(files)):.6f}",
            "branch-rate": "0", "complexity": "0"})
        classes = ET.SubElement(package, "classes")
        for path, lines in sorted(files.items()):
            entry = ET.SubElement(classes, "class", {
                "name": path.rsplit("/", 1)[-1], "filename": path,
                "line-rate": f"{rate(*totals({path: lines})):.6f}",
                "branch-rate": "0", "complexity": "0"})
            ET.SubElement(entry, "methods")
            element = ET.SubElement(entry, "lines")
            for number, hits in sorted(lines.items()):
                ET.SubElement(element, "line", number=str(number), hits=str(hits))
    ET.indent(root)
    ET.ElementTree(root).write(output, encoding="utf-8", xml_declaration=True)


def report(cobertura, source_root, output, required):
    """Write the deduplicated report. Return its Markdown summary."""
    files = read_lines(cobertura, source_root)
    covered, valid = totals(files)
    if valid == 0:
        raise ValueError("no instrumented source lines")
    for name in required:
        if not any(path.rsplit("/", 1)[-1] == name for path in files):
            raise ValueError(f"{name} is missing from the coverage report")
    areas = {}
    for path, lines in sorted(files.items()):
        areas.setdefault(path.split("/", 1)[0], {})[path] = lines
    write_cobertura(areas, output)
    rows = [f"| `{area}` | {rate(*totals(group)):.2%} | {totals(group)[0]} | {totals(group)[1]} |"
            for area, group in areas.items()]
    return "\n".join([
        "## Windows OpenCppCoverage (informational)", "",
        f"Line coverage: **{rate(covered, valid):.2%}** "
        f"({covered} of {valid} source lines, {len(files)} files)", "",
        "| Area | Line coverage | Covered | Valid |", "|---|---:|---:|---:|", *rows, "",
        "Each source line counts once. The HTML report shows rates per executable instead.",
        "Portable Linux LLVM coverage is reported separately.", ""])


def main(argv=None):
    parser = argparse.ArgumentParser(description="Windows coverage runner and report")
    commands = parser.add_subparsers(dest="command", required=True)
    command = commands.add_parser("run")
    command.add_argument("--ctest-json", required=True, type=Path)
    command.add_argument("--output-dir", required=True, type=Path)
    command.add_argument("--preset", required=True)
    command.add_argument("--timeout", type=int, default=1200,
                         help="seconds to allow each executable, and CTest")
    command = commands.add_parser("report")
    command.add_argument("--cobertura", required=True, type=Path)
    command.add_argument("--tests-dir", required=True, type=Path,
                         help="the --output-dir of the run")
    command.add_argument("--source-root", required=True)
    command.add_argument("--output", required=True, type=Path)
    command.add_argument("--summary", type=Path, help="Markdown file to append to")
    command.add_argument("--require-file", action="append", default=[])
    args = parser.parse_args(argv)
    try:
        if args.command == "run":
            problems = run(args.ctest_json, args.output_dir,
                           ["ctest", "--preset", args.preset], args.timeout)
            for problem in problems:
                print(f"windows-coverage: {problem}", file=sys.stderr)
            return 1 if problems else 0
        check_result(args.tests_dir)
        summary = report(args.cobertura, args.source_root, args.output, args.require_file)
        print(summary)
        if args.summary:
            with args.summary.open("a", encoding="utf-8") as target:
                target.write(summary)
    except (ValueError, OSError, ET.ParseError) as error:
        parser.exit(1, f"windows-coverage: {error}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
