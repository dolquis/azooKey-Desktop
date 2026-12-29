#!/usr/bin/env python3
"""Report evaluation cases that the Tiny Reranker's training did not exclude.

The committed model was trained with the cases in m52_training_exclusions.json left out.
A case added to bench/data later is not in that list, so the model may have learned its
sentence. The training data is not in the repository, so whether it did is unknown.
Every such file has to be listed with a reason in m52_known_gaps.json; retraining is not
required.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
from typing import NamedTuple

ROOT = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "reranker" / "training"))

from training_corpus import json_bytes
from training_data import build_exclusions, read_jsonl, row_exclusion_keys

# Files of bench/data that hold no evaluation case, so nothing has to be excluded for them.
NOT_EVAL_FILES = frozenset({
    "DATA-LICENSE.md", "PROVENANCE.json", "README.md", "nll_fixture.lex.tsv",
    "nll_fixture.metadata.json",
})
PLACEHOLDER_REASON = "<理由を書く>"
COMMAND = "python -B scripts/check_reranker_m52_exclusions.py --print-known-gaps"


class Paths(NamedTuple):
    data: Path = ROOT / "bench" / "data"
    baseline: Path = ROOT / "reranker" / "training" / "m52_training_exclusions.json"
    receipt: Path = ROOT / "models" / "tiny_reranker.receipt.json"
    known_gaps: Path = ROOT / "reranker" / "training" / "m52_known_gaps.json"


class Gap(NamedTuple):
    cases: int
    digest: str  # Of the keys that are missing, so another case in a listed file is noticed.


class Finding(NamedTuple):
    file: str | None  # Name under bench/data.
    message: str


def trained_keys(baseline: Path, receipt: Path) -> set[str]:
    """Return the exclusion keys of the training, checked against the receipt."""
    manifest = json.loads(baseline.read_bytes())
    recorded = json.loads(receipt.read_bytes())["synthesis"]["m52_exclusions_sha256"]
    # Of the canonical JSON: a checkout may rewrite the line endings.
    if hashlib.sha256(json_bytes(manifest)).hexdigest() != recorded:
        raise ValueError(
            f"{baseline.name} は receipt の m52_exclusions_sha256 と一致しません。このファイルは手で編集しません。"
            "モデルと receipt を学習し直して差し替えた場合だけ、その dataset の m52-exclusions.json で置き換え、"
            "m52_known_gaps.json の項目を見直します。"
        )
    return set(manifest["keys"])


def unscanned_entries(data: Path) -> list[Finding]:
    """Return what the exclusion does not read although it may hold evaluation cases."""
    findings = []
    for path in sorted(data.iterdir()):
        if path.is_dir():
            findings.append(Finding(None, (
                f"bench/data/{path.name}/: 学習時の除外はサブディレクトリを読みません。"
                "評価データは bench/data の直下に *.jsonl で置いてください。"
            )))
        elif not path.name.endswith(".jsonl") and path.name not in NOT_EVAL_FILES:
            findings.append(Finding(path.name, (
                f"bench/data/{path.name}: 学習時の除外は *.jsonl だけを読みます。評価データなら *.jsonl にし、"
                "評価データでなければ scripts/check_reranker_m52_exclusions.py の NOT_EVAL_FILES に足してください。"
            )))
    return findings


def current_gaps(data: Path, trained: set[str]) -> dict[str, Gap]:
    gaps = {}
    for path in sorted(data.glob("*.jsonl")):
        cases, missing = 0, set()
        line = None  # Set while a row is examined, not while the next one is read.
        try:
            for number, row in enumerate(read_jsonl(path), 1):  # One row per line.
                line = number
                keys = row_exclusion_keys(row, path.name) - trained
                cases += bool(keys)
                missing |= keys
                line = None
        except ValueError as exc:
            # A line that is not JSON is already named by the reader.
            where = f"bench/data/{path.name}" + (f":{line}" if line else "")
            raise ValueError(
                f"{where}: {exc}\n"
                "学習時の除外がこの行を読めません。行の形を直してください。新しい形の評価データなら "
                "reranker/training/training_data.py の row_exclusion_keys に分岐を足します。"
                "評価データでない .jsonl は bench/data に置かないでください。"
            ) from exc
        if missing:
            gaps[path.name] = Gap(cases, hashlib.sha256(json_bytes(sorted(missing))).hexdigest())
    build_exclusions(data)  # The required files are there, as for the training tools.
    return gaps


def read_known_gaps(path: Path) -> dict[str, tuple[Gap, str]]:
    document = json.loads(path.read_bytes())
    if not isinstance(document, dict) or document.get("schema") != 1 or not isinstance(document.get("gaps"), list):
        raise ValueError(f"{path.name}: schema 1 と gaps の配列が必要です")
    known: dict[str, tuple[Gap, str]] = {}
    for entry in document["gaps"]:
        fields = {"file": str, "uncovered_cases": int, "uncovered_digest": str, "reason": str}
        if (not isinstance(entry, dict) or set(entry) != set(fields)
                or any(type(entry[name]) is not kind for name, kind in fields.items())):
            raise ValueError(f"{path.name}: 項目は {', '.join(fields)} を持ちます: {entry}")
        if entry["file"] in known:
            raise ValueError(f"{path.name}: {entry['file']} の項目が 2 つあります")
        known[entry["file"]] = (Gap(entry["uncovered_cases"], entry["uncovered_digest"]), entry["reason"])
    return known


def gap_entry(file: str, gap: Gap, reason: str) -> dict[str, object]:
    return {"file": file, "uncovered_cases": gap.cases, "uncovered_digest": gap.digest, "reason": reason}


def check(paths: Paths) -> tuple[list[Finding], list[Finding]]:
    """Return the errors, and the listed gaps as warnings."""
    errors = unscanned_entries(paths.data)
    if errors:
        return errors, []
    found = current_gaps(paths.data, trained_keys(paths.baseline, paths.receipt))
    known = read_known_gaps(paths.known_gaps)
    warnings = []
    for file, gap in found.items():
        listed, reason = known.get(file, (None, ""))
        summary = f"bench/data/{file}: {gap.cases} 件が Tiny Reranker の学習時の除外に入っていません"
        if listed != gap:
            entry = json.dumps(gap_entry(file, gap, PLACEHOLDER_REASON), ensure_ascii=False)
            change = "登録した内容から変わっています。同じ file の項目を置き換えて" if listed else "項目を足して"
            errors.append(Finding(file, (
                f"{summary}（学習データと重なるかは分かりません）。\n"
                f"評価データを足した・変えた場合は、reranker/training/m52_known_gaps.json の gaps に{change}、"
                "reason に追加した PR や Issue を書いてください。学習し直しは不要です。\n"
                f"  {entry}\n"
                f"値は {COMMAND} でも出せます。"
            )))
        elif not reason.strip() or reason == PLACEHOLDER_REASON:
            errors.append(Finding(file, f"m52_known_gaps.json: {file} の reason を書いてください。"))
        else:
            warnings.append(Finding(file, f"{summary}（登録済み: {reason}）"))
    for file in sorted(set(known) - set(found)):
        errors.append(Finding(file, (
            f"m52_known_gaps.json: {file} の項目は古くなっています（ファイルが無いか、すべて学習時の除外に入っています）。"
            "項目を削ってください。"
        )))
    return errors, warnings


def known_gaps_document(paths: Paths) -> str:
    """Return m52_known_gaps.json for the current data; a new or changed entry needs a reason."""
    found = current_gaps(paths.data, trained_keys(paths.baseline, paths.receipt))
    known = read_known_gaps(paths.known_gaps)
    entries = []
    for file, gap in found.items():
        listed, reason = known.get(file, (None, ""))
        entries.append(gap_entry(file, gap, reason if listed == gap else PLACEHOLDER_REASON))
    return json.dumps({"schema": 1, "gaps": entries}, ensure_ascii=False, indent=2)


def annotation(level: str, finding: Finding) -> str:
    """Format a GitHub Actions workflow command."""
    message = finding.message.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
    location = f" file=bench/data/{finding.file}" if finding.file else ""
    return f"::{level}{location}::{message}"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Report evaluation cases that the Tiny Reranker's training did not exclude.",
    )
    for name, default in Paths._field_defaults.items():
        parser.add_argument("--" + name.replace("_", "-"), type=Path, default=default)
    parser.add_argument("--print-known-gaps", action="store_true",
                        help="print m52_known_gaps.json for the current data instead of checking")
    args = parser.parse_args(argv)
    paths = Paths(*(getattr(args, name) for name in Paths._fields))
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8")
    try:
        if args.print_known_gaps:
            print(known_gaps_document(paths))
            return 0
        errors, warnings = check(paths)
    except (OSError, ValueError, KeyError, TypeError) as exc:
        errors, warnings = [Finding(None, str(exc))], []
    on_actions = os.environ.get("GITHUB_ACTIONS") == "true"
    for level, findings, stream in (("warning", warnings, sys.stdout), ("error", errors, sys.stderr)):
        for finding in findings:
            print(annotation(level, finding) if on_actions else f"{level}: {finding.message}", file=stream)
    if errors:
        return 1
    print(f"M52 exclusion check passed ({len(warnings)} listed gap(s))")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
