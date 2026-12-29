"""Quality baseline compatibility, advisory reporting, and workflow contracts."""

from contextlib import redirect_stdout
import copy
import importlib.util
import io
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

# CI runs this file by name; unittest.main() below also runs the imported comparison tests.
from test_compare_interaction import CompareInteractionTests  # noqa: F401
from test_compare_quality import CompareQualityTests  # noqa: F401


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("quality_bench", ROOT / "scripts/run-quality-bench.py")
QUALITY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(QUALITY)


def result():
    return {"version": 1, "config": {
        "model_sha256": "", "backend": "cpu", "decode": "simple", "beam_width": 1,
        "n_best": 5, "max_new_tokens": 0, "prompt_template_version": 0,
        "thread_count": 1, "batch_size": 1, "typo_correction_mode": "off",
        "learning_state": "empty", "typo_learning": "none", "typo_guards": "default",
        "typo_hyp_nll": "off", "dictionary_bundle_sha256": "none", "lattice": "off",
        "lattice_with_model": "off", "nll": "off", "nll_breaker": "product",
        "first_clause_probe": "off", "eval_source": "bundled", "profile_sha256": "none",
        "category_filter": "all",
        "eval_dataset_sha256": "dataset-hash", "build_id": "current-commit",
    }, "summary": {key: 0.5 for key in QUALITY.METRICS},
        "by_category": {"general": {key: 0.5 for key in QUALITY.METRICS}},
        "diff_vs_baseline": {}}


class QualityBenchTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="quality-bench-test-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.baseline = self.root / "baseline.json"
        self.current = result()

    def write_baseline(self, value=None):
        self.baseline.write_text(json.dumps(value or self.current), encoding="utf-8")

    def test_missing_baseline_does_not_classify_regression(self):
        self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "not_provided")

    def test_invalid_baselines_do_not_classify_regression(self):
        for data, state in [("{", "unavailable"), ("[]", "incompatible"),
                            ('{"version":true}', "incompatible"),
                            ('{"version":2}', "incompatible"),
                            ('{"version":1}', "incompatible")]:
            with self.subTest(data=data):
                self.baseline.write_text(data, encoding="utf-8")
                self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], state)

    def test_each_compatibility_key_mismatch_or_absence_skips(self):
        for key in QUALITY.COMPATIBLE_KEYS:
            for missing in (True, False):
                if missing and key in QUALITY.COMPATIBLE_KEY_DEFAULTS:
                    continue  # Absence means the default (next test).
                with self.subTest(key=key, missing=missing):
                    baseline = copy.deepcopy(self.current)
                    if missing:
                        del baseline["config"][key]
                    else:
                        baseline["config"][key] = "different"
                    self.write_baseline(baseline)
                    state, reason, _ = QUALITY.baseline_status(self.current, self.baseline)
                    self.assertEqual(state, "incompatible")
                    self.assertIn(key, reason)

    def test_result_without_nll_counts_as_nll_off(self):
        # A baseline kept before the nll key existed was taken with NLL off (spec section 14.1).
        baseline = copy.deepcopy(self.current)
        del baseline["config"]["nll"]
        self.write_baseline(baseline)
        self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "compatible")
        self.current["config"]["nll"] = "on"
        state, reason, _ = QUALITY.baseline_status(self.current, self.baseline)
        self.assertEqual((state, reason), ("incompatible", "config differs: nll"))
        # A result from a binary without the key compares the same way.
        older = copy.deepcopy(baseline)
        self.write_baseline(result())
        self.assertEqual(QUALITY.baseline_status(older, self.baseline)[0], "compatible")

    def test_result_without_source_or_profile_is_bundled_without_profile(self):
        # Spec section 14.1: results kept before M74 are bundled-data runs without a profile.
        for key, other in (("eval_source", "personal"), ("profile_sha256", "a" * 64)):
            with self.subTest(key=key):
                current = result()
                baseline = copy.deepcopy(current)
                del baseline["config"][key]
                self.write_baseline(baseline)
                self.assertEqual(QUALITY.baseline_status(current, self.baseline)[0],
                                 "compatible")
                current["config"][key] = other
                state, reason, _ = QUALITY.baseline_status(current, self.baseline)
                self.assertEqual((state, reason), ("incompatible", f"config differs: {key}"))

    def test_result_without_typo_learning_or_guards_is_empty_store_with_default_guards(self):
        # Spec section 14.1: results kept before DEV-2233 ran on the empty typo store with the
        # engine's own guards.
        for key, other in (("typo_learning", "snapshot=sha256:" + "a" * 64 + ";accepts=3"),
                           ("typo_guards", "min_count=3;ranking=0.7;top=0.95")):
            with self.subTest(key=key):
                current = result()
                baseline = copy.deepcopy(current)
                del baseline["config"][key]
                self.write_baseline(baseline)
                self.assertEqual(QUALITY.baseline_status(current, self.baseline)[0],
                                 "compatible")
                current["config"][key] = other
                state, reason, _ = QUALITY.baseline_status(current, self.baseline)
                self.assertEqual((state, reason), ("incompatible", f"config differs: {key}"))

    def test_result_without_typo_hyp_nll_ran_without_the_hypothesis_ordering(self):
        # Spec section 14.1: results kept before DEV-2308 ran without the NLL ordering of the
        # typo hypothesis words.
        current = result()
        baseline = copy.deepcopy(current)
        del baseline["config"]["typo_hyp_nll"]
        self.write_baseline(baseline)
        self.assertEqual(QUALITY.baseline_status(current, self.baseline)[0], "compatible")
        current["config"]["typo_hyp_nll"] = "typed;n=8;budget=30"
        state, reason, _ = QUALITY.baseline_status(current, self.baseline)
        self.assertEqual((state, reason), ("incompatible", "config differs: typo_hyp_nll"))

    def test_result_without_tiny_reranker_keys_ran_without_the_reranker(self):
        # Spec section 14.1: a run without --tiny-reranker writes neither key, as before DEV-2155,
        # and compares with a run that records the reranker off.
        baseline = result()
        current = copy.deepcopy(baseline)
        self.assertNotIn("tiny_reranker", baseline["config"])
        self.write_baseline(baseline)
        self.assertEqual(QUALITY.baseline_status(current, self.baseline)[0], "compatible")
        current["config"].update(tiny_reranker="off", tiny_reranker_model_sha256="none")
        self.assertEqual(QUALITY.baseline_status(current, self.baseline)[0], "compatible")
        for key, other in (("tiny_reranker", "on"), ("tiny_reranker_model_sha256", "a" * 64)):
            with self.subTest(key=key):
                changed = copy.deepcopy(baseline)
                changed["config"][key] = other
                state, reason, _ = QUALITY.baseline_status(changed, self.baseline)
                self.assertEqual((state, reason), ("incompatible", f"config differs: {key}"))

    def test_result_without_stage_two_or_probe_keys_takes_their_defaults(self):
        # Spec section 14.1: results kept before DEV-2102 ran without lattice stage 2 and the
        # first-clause probe, and with the product NLL breaker.
        for key, other in (("lattice_with_model", "k=2;band=best"),
                           ("nll_breaker", "per_request"), ("first_clause_probe", "on")):
            with self.subTest(key=key):
                current = result()
                baseline = copy.deepcopy(current)
                del baseline["config"][key]
                self.write_baseline(baseline)
                self.assertEqual(QUALITY.baseline_status(current, self.baseline)[0],
                                 "compatible")
                current["config"][key] = other
                state, reason, _ = QUALITY.baseline_status(current, self.baseline)
                self.assertEqual((state, reason), ("incompatible", f"config differs: {key}"))

    def test_nonfinite_or_missing_metrics_skip(self):
        for value in (None, True, float("nan"), float("inf"), "0.5"):
            with self.subTest(value=value):
                baseline = copy.deepcopy(self.current)
                baseline["summary"]["top1_accuracy"] = value
                self.write_baseline(baseline)
                state = "unavailable" if isinstance(value, float) else "incompatible"
                self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], state)

    def test_commit_change_is_comparable(self):
        baseline = copy.deepcopy(self.current)
        baseline["config"]["build_id"] = "prior-commit"
        self.write_baseline(baseline)
        self.assertEqual(QUALITY.baseline_status(self.current, self.baseline),
                         ("compatible", "compatible baseline", "prior-commit"))

    def test_equivalent_numeric_json_values_are_compatible(self):
        baseline = copy.deepcopy(self.current)
        baseline["version"] = 1.0
        baseline["config"]["beam_width"] = 1.0
        self.write_baseline(baseline)
        self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "compatible")
        baseline["config"]["beam_width"] = True
        self.write_baseline(baseline)
        self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "incompatible")

    def test_category_or_category_metric_absence_skips(self):
        for field in ("by_category", "general", "cer"):
            with self.subTest(field=field):
                baseline = copy.deepcopy(self.current)
                if field == "by_category":
                    del baseline[field]
                elif field == "general":
                    del baseline["by_category"][field]
                else:
                    del baseline["by_category"]["general"][field]
                self.write_baseline(baseline)
                self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "incompatible")

    def test_nonfinite_numbers_anywhere_and_duplicate_keys_skip(self):
        for value in ("NaN", "Infinity", "-Infinity", "1e400", "9" * 400):
            for field in ("by_category", "extra"):
                with self.subTest(value=value, field=field):
                    text = json.dumps(self.current)
                    if field == "by_category":
                        offset = text.rindex('"cer": 0.5')
                        text = text[:offset] + text[offset:].replace('"cer": 0.5', '"cer": ' + value, 1)
                    else:
                        text = text[:-1] + ', "extra": ' + value + "}"
                    self.baseline.write_text(text, encoding="utf-8")
                    self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "unavailable")
        for duplicate in ('"version":2', '"config":{}'):
            text = json.dumps(self.current)[:-1] + ", " + duplicate + "}"
            self.baseline.write_text(text, encoding="utf-8")
            self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "unavailable")

    def test_warning_direction_and_diagnostic_exclusion(self):
        diff = {"top1_accuracy": -0.01, "homophone.top5_accuracy": -0.02,
                "exact_match_rate": -0.01, "cer": 0.03,
                "typo.cer": -0.1, "top5_accuracy": 0.0,
                "nfkc_cer": 0.5, "nfkc_exact_match_rate": -0.5,
                "acceptable_match_rate": -0.1, "latency_p95_ms": 100}
        self.assertEqual(set(QUALITY.regression_metrics(diff)),
                         {"top1_accuracy", "exact_match_rate", "cer"})
        self.assertFalse(QUALITY.regression_metrics({"top1_accuracy": 0.01, "cer": -0.1}))

    def test_native_json_string_depth_and_size_limits_skip(self):
        base = json.dumps(self.current)[:-1]
        values = ['"\\ud800"', '"\\udc00"', "[" * 64 + "0" + "]" * 64,
                  "[" * 1100 + "0" + "]" * 1100, json.dumps("x" * (1024 * 1024))]
        for value in values:
            with self.subTest(value_prefix=value[:20]):
                self.baseline.write_text(base + ', "extra":' + value + "}", encoding="utf-8")
                self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "unavailable")
        for key in ('"\\ud800"', '"\\udc00"'):
            self.baseline.write_text(base + ", " + key + ":0}", encoding="utf-8")
            self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "unavailable")
        self.baseline.write_text(base + ', "extra":' + "[" * 63 + "0" + "]" * 63 + "}", encoding="utf-8")
        self.assertEqual(QUALITY.baseline_status(self.current, self.baseline)[0], "compatible")

    def run_dataset(self, baseline=None, diff=None, codes=(0, 0)):
        results = self.root / "results"
        baselines = self.root / "baselines"
        results.mkdir()
        baselines.mkdir()
        if baseline is not None:
            (baselines / "kana_kanji_eval.json").write_text(json.dumps(baseline), encoding="utf-8")
        calls = []

        def run(args, check):
            calls.append(args)
            code = codes[len(calls) - 1]
            if code == 0:
                current = copy.deepcopy(self.current)
                if "--baseline" in args:
                    current["diff_vs_baseline"] = diff or {}
                Path(args[args.index("--output") + 1]).write_text(json.dumps(current), encoding="utf-8")
            return SimpleNamespace(returncode=code)

        output = io.StringIO()
        with patch.object(QUALITY.subprocess, "run", side_effect=run), redirect_stdout(output):
            report = QUALITY.evaluate_dataset(Path("bench.exe"), "kana_kanji_eval", results, baselines)
        return report, calls, output.getvalue()

    def test_compatible_baseline_passes_cli_and_warns_without_failure(self):
        report, calls, output = self.run_dataset(self.current, {"top1_accuracy": -0.01})
        self.assertEqual(len(calls), 2)
        self.assertNotIn("--baseline", calls[0])
        self.assertIn("--baseline", calls[1])
        self.assertEqual(report["status"], "compared")
        self.assertEqual(report["command_exit_code"], 0)
        self.assertTrue(report["warning"])
        self.assertIn("::warning title=Conversion quality regression::", output)

    def test_incompatible_baseline_keeps_current_result_without_retry(self):
        baseline = copy.deepcopy(self.current)
        baseline["config"]["eval_dataset_sha256"] = "old-dataset"
        report, calls, output = self.run_dataset(baseline)
        self.assertEqual(len(calls), 1)
        self.assertEqual(report["status"], "incompatible")
        self.assertFalse(report["warning"])
        self.assertNotIn("::warning title=Conversion quality regression::", output)
        self.assertTrue((self.root / "results/kana_kanji_eval.json").is_file())

    def test_top5_only_decrease_is_preserved_without_warning(self):
        diff = {"top5_accuracy": -0.1, "homophone.top5_accuracy": -0.2}
        report, calls, output = self.run_dataset(self.current, diff)
        self.assertEqual(len(calls), 2)
        self.assertEqual(report["status"], "compared")
        self.assertEqual(report["diff_vs_baseline"], diff)
        self.assertFalse(report["warning"])
        self.assertNotIn("::warning title=Conversion quality regression::", output)

    def test_current_command_failure_is_preserved(self):
        report, calls, _ = self.run_dataset(codes=(2,))
        self.assertEqual(report["command_exit_code"], 2)
        self.assertEqual(len(calls), 1)
        self.assertFalse(report["warning"])

    def test_comparison_command_failure_is_preserved(self):
        report, _, _ = self.run_dataset(self.current, codes=(0, 2))
        self.assertEqual(report["status"], "comparison_failed")
        self.assertEqual(report["command_exit_code"], 2)
        self.assertFalse(report["warning"])

    def test_main_attempts_both_datasets_and_writes_failure_report(self):
        results = self.root / "results"
        reports = [{"command_exit_code": 2}, {"command_exit_code": 0}]
        with patch("sys.argv", ["run-quality-bench.py", "--bench", "bench.exe",
                                "--results-dir", str(results)]), \
                patch.object(QUALITY, "evaluate_dataset", side_effect=reports) as evaluate:
            self.assertEqual(QUALITY.main(), 1)
        self.assertEqual(evaluate.call_count, 2)
        self.assertEqual(set(json.loads((results / "comparison.json").read_text())), set(QUALITY.DATASETS))

    def test_annotations_escape_control_characters(self):
        self.assertEqual(QUALITY.annotation_text("x%\r\ny"), "x%25%0D%0Ay")

    def run_dictionary_matrix(self, mismatch=None, fail_lattice=False, missing=False):
        results = self.root / "results"
        baselines = self.root / "baselines"
        baselines.mkdir(exist_ok=True)
        names = ["kana_kanji_eval", "typo_eval",
                 "kana_kanji_eval_lattice_off", "kana_kanji_eval_lattice_on"]
        for name in names:
            value = result()
            if "_lattice_" in name:
                if missing:
                    continue
                value["config"].update(dictionary_bundle_sha256="bundle-hash",
                                       lattice=name.rsplit("_", 1)[1])
                if mismatch:
                    value["config"][mismatch] = "different"
            (baselines / f"{name}.json").write_text(json.dumps(value), encoding="utf-8")
        calls = []

        def run(args, check):
            calls.append(args)
            current = result()
            if "--dict-dir" in args:
                self.assertEqual(Path(args[args.index("--dict-dir") + 1]), Path("bundled dictionaries/dict"))
                self.assertEqual(args[args.index("--eval") + 1], "bench/data/kana_kanji_eval.jsonl")
                lattice = args[args.index("--lattice") + 1]
                current["config"].update(dictionary_bundle_sha256="bundle-hash", lattice=lattice)
                if fail_lattice and lattice == "off":
                    return SimpleNamespace(returncode=2)
            else:
                self.assertNotIn("--lattice", args)
                dataset = Path(args[args.index("--eval") + 1]).stem
                expected = ["bench.exe", "--eval", f"bench/data/{dataset}.jsonl",
                            "--output", str(results / f"{dataset}.json"), "--backend", "cpu",
                            "--iterations", "30", "--typo-mode", "off"]
                if "--baseline" in args:
                    expected += ["--baseline", str(baselines / f"{dataset}.json")]
                self.assertEqual(args, expected)
            self.assertNotIn("--model", args)
            self.assertNotIn("--nll", args)
            output = Path(args[args.index("--output") + 1])
            if "--baseline" in args:
                self.assertEqual(Path(args[args.index("--baseline") + 1]), baselines / output.name)
                current["diff_vs_baseline"] = {"top1_accuracy": -0.01}
            output.write_text(json.dumps(current), encoding="utf-8")
            return SimpleNamespace(returncode=0)

        with patch("sys.argv", ["run-quality-bench.py", "--bench", "bench.exe",
                                "--results-dir", str(results), "--baseline-dir", str(baselines),
                                "--dict-dir", "bundled dictionaries/dict"]), \
                patch.object(QUALITY.subprocess, "run", side_effect=run), redirect_stdout(io.StringIO()):
            code = QUALITY.main()
        reports = json.loads((results / "comparison.json").read_text(encoding="utf-8"))
        self.assertEqual(list(reports), names)
        return code, reports, calls

    def test_dictionary_matrix_compares_separate_baselines_and_preserves_smoke(self):
        code, reports, calls = self.run_dictionary_matrix()
        self.assertEqual(code, 0)
        self.assertEqual(len(calls), 8)
        for report in reports.values():
            self.assertEqual(report["status"], "compared")
            self.assertTrue(report["warning"])

    def test_dictionary_matrix_skips_changed_dictionary_or_lattice(self):
        for key in ("dictionary_bundle_sha256", "lattice"):
            with self.subTest(key=key):
                code, reports, calls = self.run_dictionary_matrix(mismatch=key)
                self.assertEqual(code, 0)
                self.assertEqual(len(calls), 6)
                for name, report in reports.items():
                    self.assertEqual(report["status"], "incompatible" if "_lattice_" in name else "compared")
                    if "_lattice_" in name:
                        self.assertFalse(report["warning"])

    def test_dictionary_failure_still_attempts_other_configuration(self):
        code, reports, _ = self.run_dictionary_matrix(fail_lattice=True)
        self.assertEqual(code, 1)
        self.assertEqual(reports["kana_kanji_eval_lattice_off"]["command_exit_code"], 2)
        self.assertEqual(reports["kana_kanji_eval_lattice_on"]["status"], "compared")
        for name in QUALITY.DATASETS:
            self.assertEqual(reports[name]["command_exit_code"], 0)
            self.assertEqual(reports[name]["status"], "compared")
            self.assertTrue((self.root / "results" / f"{name}.json").is_file())

    def test_dictionary_matrix_accepts_legacy_artifact_without_new_baselines(self):
        code, reports, calls = self.run_dictionary_matrix(missing=True)
        self.assertEqual(code, 0)
        self.assertEqual(len(calls), 6)
        for name in ("kana_kanji_eval_lattice_off", "kana_kanji_eval_lattice_on"):
            self.assertEqual(reports[name]["status"], "not_provided")
            self.assertFalse(reports[name]["warning"])
            self.assertTrue((self.root / "results" / f"{name}.json").is_file())

    def test_workflow_builds_dictionary_before_evaluation(self):
        workflow = (ROOT / ".github/workflows/quality-benchmarks.yml").read_text(encoding="utf-8")
        self.assertIn('dictbuild/build_bundled.py --output build/bundled-dictionaries --cache', workflow)
        self.assertIn('--dict-dir build/bundled-dictionaries/dict', workflow)
        self.assertLess(workflow.index('dictbuild/build_bundled.py'),
                        workflow.index('python scripts/run-quality-bench.py'))
        build = workflow.split('      - name: Build bundled dictionaries\n', 1)[1].split('      - name:', 1)[0]
        self.assertIn('id: build_dictionaries', build)
        self.assertIn('continue-on-error: true', build)
        evaluate = workflow.split('      - name: Run conversion quality evaluations\n', 1)[1].split('      - name:', 1)[0]
        self.assertIn('DICTIONARY_OUTCOME: ${{ steps.build_dictionaries.outcome }}', evaluate)
        self.assertIn('dict_args=()', evaluate)
        self.assertIn('if [[ "$DICTIONARY_OUTCOME" == "success" ]]; then\n'
                      '            dict_args=(--dict-dir build/bundled-dictionaries/dict)\n'
                      '          fi', evaluate)
        self.assertIn('"${dict_args[@]}" || status=$?', evaluate)
        enforce = workflow.split('      - name: Enforce quality command exit code\n', 1)[1]
        self.assertIn('if: always()', enforce)
        self.assertIn('DICTIONARY_OUTCOME: ${{ steps.build_dictionaries.outcome }}', enforce)
        self.assertIn('if [[ "$DICTIONARY_OUTCOME" != "success" ]]; then', enforce)
        self.assertRegex(enforce, r'if \[\[ "\$DICTIONARY_OUTCOME" != "success" \]\]; then\n[^\n]+\n\s+exit 1\n\s+fi')

    def test_workflow_is_scheduled_not_pr_and_uploads_before_enforcing(self):
        workflow = (ROOT / ".github/workflows/quality-benchmarks.yml").read_text(encoding="utf-8")
        events = workflow.split("permissions:", 1)[0]
        self.assertNotIn("pull_request", events)
        self.assertIn("branches: [main]", events)
        self.assertIn("schedule:", events)
        quality = workflow.split("  quality-benchmark:", 1)[1]
        self.assertIn("runs-on: windows-2022", quality)
        self.assertIn("-DAZOOKEY_FETCH_WIL=ON", quality)
        self.assertIn("--name conversion-quality-results", quality)
        self.assertIn("name: conversion-quality-results", quality)
        self.assertLess(quality.index("Upload conversion quality artifact"),
                        quality.index("Enforce quality command exit code"))

    def test_latency_and_quality_baseline_runs_are_independent(self):
        latency = (ROOT / ".github/workflows/benchmarks.yml").read_text(encoding="utf-8")
        quality = (ROOT / ".github/workflows/quality-benchmarks.yml").read_text(encoding="utf-8")
        self.assertIn("--workflow benchmarks.yml", latency)
        self.assertNotIn("quality-benchmark:", latency)
        self.assertNotIn("conversion-quality-results", latency)
        self.assertIn("--workflow quality-benchmarks.yml", quality)
        self.assertNotIn("--workflow benchmarks.yml", quality)
        self.assertNotIn("  benchmark:", quality)
        self.assertIn("group: conversion-quality-history-${{ github.ref }}", quality)
        self.assertNotIn("group: benchmark-history-${{ github.ref }}", quality)


if __name__ == "__main__":
    unittest.main()
