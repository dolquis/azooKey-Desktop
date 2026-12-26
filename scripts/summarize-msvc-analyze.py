#!/usr/bin/env python3
"""Summarize the MSVC /analyze warnings of a build log by rule and by file.

Reads the output of building the windows-analyze preset, keeps the code analysis
warnings (C6xxx, C26xxx, C28xxx) of files in the repository, and drops the repeats that
a header gives in every translation unit. Findings do not change the exit code. A log
without any compile step, or in which cl ignored an option, does, so that a build that
analyzed nothing is not read as clean.
"""

from __future__ import annotations

import argparse
import re
import sys
from collections import Counter
from pathlib import Path, PureWindowsPath
from typing import NamedTuple

WARNING = re.compile(
    r"^(?P<path>(?:[A-Za-z]:)?[^:(]+)\((?P<line>\d+)(?:,\d+)?\)\s*:\s*warning "
    r"(?P<rule>C(?:6\d{3}|26\d{3}|28\d{3}))\s*:\s*(?P<message>.*?)\s*$"
)
# Ninja prints one of these for each source file, also with --verbose off.
COMPILE_STEP = re.compile(r"^\[\d+/\d+\] Building CXX object ", re.MULTILINE)
# D9002: unknown option. D9040: this edition of the compiler has no /analyze.
IGNORED_OPTION = re.compile(r"warning D90(?:02|40)\b.*")


class Finding(NamedTuple):
    path: str
    line: int
    rule: str
    message: str


def parse_findings(log: str, root: str) -> list[Finding]:
    base = PureWindowsPath(root)
    findings = set()
    for text in log.splitlines():
        match = WARNING.match(text.strip())
        if not match:
            continue
        path = PureWindowsPath(match["path"].strip())
        if path.is_absolute():
            if not path.is_relative_to(base):
                continue
            path = path.relative_to(base)
        findings.add(Finding(path.as_posix(), int(match["line"]), match["rule"], match["message"]))
    return sorted(findings)


def render(findings: list[Finding]) -> str:
    lines = ["## MSVC /analyze (advisory)", "", f"Findings: {len(findings)}", ""]
    if not findings:
        return "\n".join(lines)
    for title, counts in (
        ("Rule", Counter(finding.rule for finding in findings)),
        ("File", Counter(finding.path for finding in findings)),
    ):
        lines += [f"| {title} | Count |", "|---|---:|"]
        ordered = sorted(counts.items(), key=lambda item: (-item[1], item[0]))
        lines += [f"| `{name}` | {count} |" for name, count in ordered]
        lines.append("")
    lines += ["| Location | Rule | Message |", "|---|---|---|"]
    for finding in findings:
        message = finding.message.replace("|", "\\|")
        lines.append(f"| `{finding.path}:{finding.line}` | {finding.rule} | {message} |")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--output", type=Path, help="write the summary here as well")
    args = parser.parse_args()

    log = args.log.read_text(encoding="utf-8", errors="replace")
    if not COMPILE_STEP.search(log):
        print(f"{args.log} has no compile step; nothing was analyzed.", file=sys.stderr)
        return 1
    ignored = IGNORED_OPTION.search(log)
    if ignored:
        print(f"cl ignored an option: {ignored[0].strip()}", file=sys.stderr)
        return 1
    summary = render(parse_findings(log, str(args.root)))
    if args.output:
        args.output.write_text(summary, encoding="utf-8")
    sys.stdout.reconfigure(encoding="utf-8")
    print(summary)
    return 0


if __name__ == "__main__":
    sys.exit(main())
