"""Exercise the M52 exclusion check of the Tiny Reranker with artificial evaluation data."""

from __future__ import annotations

from contextlib import redirect_stderr, redirect_stdout
import hashlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import check_reranker_m52_exclusions as check_module
from training_corpus import json_bytes
from training_data import build_exclusions, write_jsonl


def case(reading: str, surface: str) -> dict[str, object]:
    return {"left_context": "", "input": reading, "expected": surface}


class ExclusionCheckTest(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        self.paths = check_module.Paths(
            root / "data", root / "baseline.json", root / "receipt.json", root / "gaps.json",
        )
        self.paths.data.mkdir()
        self.write("kana_kanji_eval.jsonl", case("いち", "一"), case("に", "二"))
        self.write("typo_eval.jsonl", {
            "left_context": "", "observed_reading": "せいせ", "intended_reading": "せいせい",
            "expected_surface": "生成",
        })
        (self.paths.data / "README.md").write_text("notes", encoding="utf-8")
        baseline = json_bytes(build_exclusions(self.paths.data))
        self.paths.baseline.write_bytes(baseline)
        self.paths.receipt.write_bytes(json_bytes(
            {"synthesis": {"m52_exclusions_sha256": hashlib.sha256(baseline).hexdigest()}},
        ))
        self.write_gaps([])

    def write(self, name: str, *rows: dict[str, object]) -> None:
        write_jsonl(self.paths.data / name, rows)

    def write_gaps(self, gaps: list[object]) -> None:
        self.paths.known_gaps.write_bytes(json_bytes({"schema": 1, "gaps": gaps}))

    def register(self, reason: str = "PR #1 で追加") -> None:
        document = json.loads(check_module.known_gaps_document(self.paths))
        for entry in document["gaps"]:
            entry["reason"] = reason
        self.write_gaps(document["gaps"])

    def errors(self) -> list[str]:
        return [finding.message for finding in check_module.check(self.paths)[0]]

    def warnings(self) -> list[str]:
        errors, warnings = check_module.check(self.paths)
        self.assertEqual(errors, [])
        return [finding.message for finding in warnings]

    def assert_fails(self, text: str) -> None:
        errors = self.errors()
        self.assertEqual(len(errors), 1, errors)
        self.assertIn(text, errors[0])

    def test_trained_data_has_no_gap(self) -> None:
        self.assertEqual(self.warnings(), [])

    def test_reordered_and_removed_cases_are_not_reported(self) -> None:
        self.write("kana_kanji_eval.jsonl", case("に", "二"))
        self.assertEqual(self.warnings(), [])

    def test_unlisted_file_fails_until_it_is_listed_with_a_reason(self) -> None:
        self.write("new_eval.jsonl", case("さん", "三"), case("いち", "一"))
        errors = self.errors()
        self.assertEqual(len(errors), 1, errors)
        for text in ("new_eval.jsonl: 1 件", '"uncovered_cases": 1', check_module.COMMAND, "学習し直しは不要"):
            self.assertIn(text, errors[0])
        entry = json.loads(next(line for line in errors[0].splitlines() if line.lstrip().startswith("{")))
        self.write_gaps([entry])
        self.assert_fails("reason を書いてください")
        self.write_gaps([{**entry, "reason": " "}])
        self.assert_fails("reason を書いてください")
        self.write_gaps([{**entry, "reason": "PR #1 で追加"}])
        warnings = self.warnings()
        self.assertEqual(len(warnings), 1)
        self.assertIn("new_eval.jsonl: 1 件", warnings[0])
        self.assertIn("PR #1 で追加", warnings[0])

    def test_case_added_to_a_listed_file_fails(self) -> None:
        self.write("new_eval.jsonl", case("さん", "三"))
        self.register()
        self.write("new_eval.jsonl", case("さん", "三"), case("し", "四"))
        self.assert_fails("登録した内容から変わっています")
        self.assertIn(check_module.PLACEHOLDER_REASON, check_module.known_gaps_document(self.paths))
        # The same number of cases, but another sentence.
        self.write("new_eval.jsonl", case("ご", "五"))
        self.assert_fails("登録した内容から変わっています")

    def test_repeated_case_in_a_listed_file_fails(self) -> None:
        self.write("new_eval.jsonl", case("さん", "三"))
        self.register()
        self.write("new_eval.jsonl", case("さん", "三"), case("さん", "三"))
        self.assert_fails("new_eval.jsonl: 2 件")

    def test_case_added_to_a_trained_file_fails(self) -> None:
        self.write("kana_kanji_eval.jsonl", case("いち", "一"), case("に", "二"), case("さん", "三"))
        self.assert_fails("kana_kanji_eval.jsonl: 1 件")

    def test_stale_entry_fails(self) -> None:
        self.write("new_eval.jsonl", case("さん", "三"))
        self.register()
        (self.paths.data / "new_eval.jsonl").unlink()
        self.assert_fails("古くなっています")

    def test_malformed_gap_list_fails(self) -> None:
        entry = {"file": "a.jsonl", "uncovered_cases": 1, "uncovered_digest": "a", "reason": "x"}
        for gaps in ([entry, entry], [{**entry, "uncovered_cases": True}], [{"file": "a.jsonl"}], ["a.jsonl"]):
            with self.subTest(gaps=gaps):
                self.write_gaps(gaps)
                with self.assertRaisesRegex(ValueError, "gaps.json"):
                    check_module.check(self.paths)

    def test_edited_baseline_fails(self) -> None:
        content = self.paths.baseline.read_bytes()
        self.paths.baseline.write_bytes(content.replace(b"\n", b"\r\n"))
        self.assertEqual(self.warnings(), [])
        manifest = json.loads(content)
        manifest["keys"].pop()
        self.paths.baseline.write_bytes(json_bytes(manifest))
        with self.assertRaisesRegex(ValueError, "m52_exclusions_sha256 と一致しません"):
            check_module.check(self.paths)

    def test_entries_the_exclusion_does_not_read_fail(self) -> None:
        for name in ("extra_eval.tsv", "extra_eval.json", "extra_eval.JSONL"):
            with self.subTest(name=name):
                path = self.paths.data / name
                path.write_text("{}\n", encoding="utf-8")
                self.assert_fails(f"bench/data/{name}: 学習時の除外は")
                path.unlink()
        (self.paths.data / "more").mkdir()
        self.assert_fails("サブディレクトリを読みません")

    def test_provenance_manifest_is_not_an_evaluation_file(self) -> None:
        (self.paths.data / "PROVENANCE.json").write_text("{}\n", encoding="utf-8")
        self.assertEqual(self.warnings(), [])

    def test_unreadable_row_names_the_file_line_and_remedy(self) -> None:
        for row, problem in (({"unknown": 1}, "unsupported evaluation case"), (case("", "三"), "input")):
            with self.subTest(row=row):
                self.write("new_eval.jsonl", case("さん", "三"), row)
                with self.assertRaises(ValueError) as caught:
                    check_module.check(self.paths)
                for text in ("bench/data/new_eval.jsonl:2: ", problem, "row_exclusion_keys"):
                    self.assertIn(text, str(caught.exception))

    def test_broken_line_is_not_reported_as_the_line_before_it(self) -> None:
        self.write("new_eval.jsonl", case("さん", "三"))
        with (self.paths.data / "new_eval.jsonl").open("a", encoding="utf-8") as stream:
            stream.write("not json\n")
        with self.assertRaises(ValueError) as caught:
            check_module.check(self.paths)
        self.assertIn("new_eval.jsonl:2", str(caught.exception))
        self.assertNotIn("new_eval.jsonl:1", str(caught.exception))

    def test_command_exit_codes_and_annotations(self) -> None:
        arguments = [
            "--data", str(self.paths.data), "--baseline", str(self.paths.baseline),
            "--receipt", str(self.paths.receipt), "--known-gaps", str(self.paths.known_gaps),
        ]

        def run(on_actions: str) -> tuple[int, str, str]:
            out, err = io.StringIO(), io.StringIO()
            with patch.dict(os.environ, {"GITHUB_ACTIONS": on_actions}), redirect_stdout(out), redirect_stderr(err):
                status = check_module.main(arguments)
            return status, out.getvalue(), err.getvalue()

        self.write("new_eval.jsonl", case("さん", "三"))
        status, _, err = run("true")
        self.assertEqual(status, 1)
        self.assertTrue(err.startswith("::error file=bench/data/new_eval.jsonl::"), err)
        self.assertEqual(err.count("\n"), 1, err)
        self.register()
        status, out, err = run("true")
        self.assertEqual((status, err), (0, ""))
        self.assertTrue(out.startswith("::warning file=bench/data/new_eval.jsonl::"), out)
        status, out, _ = run("false")
        self.assertEqual(status, 0)
        self.assertTrue(out.startswith("warning: bench/data/new_eval.jsonl"), out)
        self.paths.known_gaps.write_bytes(b"not json")
        status, _, err = run("false")
        self.assertEqual(status, 1)
        self.assertTrue(err.startswith("error: "), err)


if __name__ == "__main__":
    unittest.main(verbosity=2)
