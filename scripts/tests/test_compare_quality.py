"""Per-case comparison of two quality evaluations (conversion-quality spec section 16)."""

import contextlib
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "compare_quality", ROOT / "scripts/compare-quality-results.py")
COMPARE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(COMPARE)


def plain(case_id, text="よみ", expected="表", category="general", **extra):
    return {"id": case_id, "input": text, "expected": expected, "category": [category], **extra}


def typo(case_id, expected, category="typo", raw_keys="yomi", observed="よみ"):
    return {"id": case_id, "raw_keys": raw_keys, "observed_reading": observed,
            "expected_surface": expected, "category": [category],
            "typo_type": None if category == "typo_clean" else "adjacent_key"}


def row(case, top1=None, corrected=False, candidates=None, rank=None, cer=None):
    """A correct per-case row, or a wrong one when top1 is given without rank=1."""
    expected = COMPARE.answer(case)
    rank = (1 if top1 is None else 0) if rank is None else rank
    cer = (0.0 if top1 is None else 1.0) if cer is None else cer
    top1 = expected if top1 is None else top1
    result = {"id": case["id"], "expected": expected, "top1": top1,
              "candidates": [top1] if candidates is None else candidates,
              "rank": rank, "cer": cer}
    if COMPARE.is_typo(case):
        result["typo_corrected"] = corrected
    return result


class CompareQualityTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="compare-quality-test-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "bench/data").mkdir(parents=True)
        self.runs = 0

    def write(self, path, rows):
        path.write_bytes("".join(json.dumps(r, ensure_ascii=False) + "\n"
                                 for r in rows).encode("utf-8"))
        return path

    def run_files(self, cases, before, after, before_config=None, after_config=None):
        self.runs += 1
        dataset = self.write(self.root / f"bench/data/set{self.runs}.jsonl", cases)
        paths = []
        for side, rows, override in (("before", before, before_config),
                                     ("after", after, after_config)):
            config = {key: "none" for key in COMPARE.QUALITY.COMPATIBLE_KEYS}
            config.update(model_sha256="", category_filter="all",
                          eval_dataset_sha256=COMPARE.dataset_sha256(dataset), build_id=side)
            config.update({k: v for k, v in (override or {}).items() if k == "category_filter"})
            config.update(override or {})
            written = {r["id"]: r for r in rows}
            selected = config["category_filter"]
            chosen = [c for c in cases if selected == "all" or selected in c["category"]]
            clean = [c for c in chosen if "input" not in c and c["typo_type"] is None]
            counted = [c for c in chosen if c not in clean]
            correct = sum(written.get(c["id"], {}).get("rank") == 1 for c in counted)
            lengths = [(written.get(c["id"], {}).get("cer", 0), len(COMPARE.answer(c)))
                       for c in counted]
            length = sum(n for _, n in lengths)
            fired = sum(written.get(c["id"], {}).get("typo_corrected", False) for c in clean)
            summary = {"top1_accuracy": correct / len(counted) if counted else 0,
                       "cer": sum(round(c * n) for c, n in lengths) / length if length else 0,
                       "typo_false_positive_rate": fired / len(clean) if clean else 0}
            result = self.root / f"{side}{self.runs}.json"
            result.write_text(json.dumps({"version": 1, "config": config, "summary": summary}),
                              encoding="utf-8")
            paths += [result, self.write(self.root / f"{side}{self.runs}.jsonl", rows)]
        return [*paths, dataset]

    def compare(self, cases, before, after, **options):
        return COMPARE.compare([self.run_files(cases, before, after)], **options)

    def same(self, cases):
        rows = [row(c) for c in cases]
        return self.compare(cases, rows, rows)

    def group(self, report, name):
        return next(g for g in report["groups"] if g["group"] == name)

    def test_subgroups(self):
        cases = {
            "digit": ("ご", "5"), "digit_wide": ("ご", "５"),
            "latin": ("えー", "A"), "latin_wide": ("ぜっと", "ｚ"),
        }
        for name, (text, expected) in cases.items():
            with self.subTest(name):
                self.assertEqual(COMPARE.subgroups(plain(name, text, expected)),
                                 [name.split("_")[0]])
        for symbol in ("+", "￥", "!", "？", "-", "%", "〜"):
            with self.subTest(symbol):
                self.assertIn("symbol", COMPARE.subgroups(plain("s", expected=symbol)))
        for excluded in "、。，．・()（）「」【】":
            with self.subTest(excluded):
                self.assertEqual(COMPARE.subgroups(plain("s", expected=excluded)), [])
        self.assertEqual(COMPARE.subgroups(plain("l", "あ" * 19)), [])
        self.assertEqual(COMPARE.subgroups(plain("l", "あ" * 20)), ["long"])
        self.assertEqual(COMPARE.subgroups(typo("t", "表", observed="あ" * 20)), ["long"])
        self.assertEqual(COMPARE.subgroups(typo("t", "カ", "typo_clean")), ["katakana"])

    def test_contrast_sets(self):
        cases = {c["id"]: c for c in (
            plain("a", "てんき", "天気"), plain("b", "てんき", "天気"),
            plain("c", "はし", "橋"), plain("d", "はし", "箸"), plain("e", "はし", "端"),
            typo("f", "食べる", raw_keys="taberi"),
            typo("g", "旅", "typo_clean", raw_keys="taberi"),
            typo("h", "何", raw_keys=None), typo("i", "何か", raw_keys=None),
        )}
        self.assertEqual(COMPARE.contrast_sets(cases), [["c", "d", "e"], ["f", "g"]])

    def test_four_outcomes_net_and_cer(self):
        cases = [plain(i, expected="表現") for i in ("keep", "gain", "loss", "miss")]
        before = [row(cases[0]), row(cases[1], "違う"), row(cases[2]), row(cases[3], "違う")]
        after = [row(cases[0]), row(cases[1]), row(cases[2], "違う"), row(cases[3], "違う")]
        group = self.group(self.compare(cases, before, after), "general")
        self.assertEqual([group[k] for k in ("both_correct", "improved", "regressed",
                                             "both_wrong", "net")], [1, 1, 1, 1, 0])
        self.assertEqual((group["before_top1"], group["after_top1"]), (0.5, 0.5))
        self.assertEqual((group["before_cer"], group["after_cer"]), (0.5, 0.5))

    def test_one_sided_rows_are_pending_not_paired(self):
        cases = [plain("a"), plain("b"), plain("c"), plain("d")]
        rows = [row(c) for c in cases]
        report = self.compare(cases, rows[:3], rows[1:3])
        group = self.group(report, "general")
        self.assertEqual(report["pending_ids"], ["a", "d"])
        self.assertEqual((group["n"], group["pending"], group["both_correct"]), (4, 2, 2))
        self.assertIsNone(group["before_top1"])
        self.assertIn("保留（対にできない 2 件）", COMPARE.markdown(report))
        self.assertNotIn("規則に当たらない", COMPARE.markdown(report))

    def test_new_overcorrection_breakdown(self):
        cases = [typo(i, "表", "typo_clean", raw_keys=i) for i in ("a", "b", "c")]
        before = [row(cases[0]), row(cases[1]), row(cases[2], "違")]
        after = [row(cases[0], "補", corrected=True), row(cases[1], "違"),
                 row(cases[2], "補", corrected=True)]
        report = self.compare(cases, before, after)
        self.assertEqual(report["new_overcorrection"],
                         {"count": 2, "denominator": 3, "typo_corrected": 1})
        self.assertEqual(report["rules"], [1, 2])
        self.assertIsNone(self.group(report, "typo_clean")["before_cer"])

    def test_reproduction_case_regression(self):
        cases = [plain("a"), plain("b")]
        before = [row(cases[0]), row(cases[1], "違")]
        after = [row(cases[0], "違"), row(cases[1])]
        report = self.compare(cases, before, after, repro_ids=["a", "b"])
        self.assertEqual(self.group(report, "general")["accidents"]["再現例の悪化"], 1)
        self.assertEqual(report["rules"], [1])
        self.assertEqual([c["id"] for c in report["cases"]], ["a"])

    def test_contrast_skew_needs_the_other_answer(self):
        cases = [plain("a", "てんき", "天気"), plain("b", "てんき", "天気"),
                 plain("c", "てんき", "転記")]
        rows = [row(c) for c in cases]
        self.assertEqual(self.same(cases)["rules"], [])
        skewed = self.compare(cases, rows, [rows[0], rows[1], row(cases[2], "天気")])
        self.assertEqual([c["kinds"] for c in skewed["cases"]], [["対例の片寄り"]])
        self.assertEqual(skewed["rules"], [1])
        unrelated = self.compare(cases, rows, [rows[0], rows[1], row(cases[2], "転機")])
        self.assertEqual(unrelated["rules"], [])
        # The set was not fully correct before, so it is not a skew.
        already = self.compare(cases, [row(cases[0], "違"), rows[1], rows[2]],
                               [rows[0], rows[1], row(cases[2], "天気")])
        self.assertEqual(already["rules"], [])

    def test_group_net_loss_of_one_lists_and_two_hits_rule_2(self):
        cases = [plain(i, i) for i in ("a", "b", "c")]
        before = [row(cases[0]), row(cases[1]), row(cases[2], "違")]
        one = self.compare(cases, before, [row(cases[0], "違"), row(cases[1]), before[2]])
        self.assertEqual(one["rules"], [])
        self.assertEqual([c["kinds"] for c in one["cases"]], [["悪化"]])
        two = self.compare(cases, before,
                           [row(cases[0], "違"), row(cases[1], "違"), before[2]])
        self.assertEqual(two["rules"], [2])
        even = self.compare(cases, before, [row(cases[0], "違"), row(cases[1]), row(cases[2])])
        self.assertEqual(even["cases"], [])

    def test_small_group_is_undecidable_and_zero_has_an_upper_bound(self):
        report = self.same([plain(f"g{i}", f"{i}") for i in range(19)])
        self.assertTrue(self.group(report, "general")["undecidable"])
        self.assertIn("判定不能（20 件未満）", COMPARE.markdown(report))
        report = self.same([plain(f"g{i}", f"{i}") for i in range(20)])
        self.assertFalse(self.group(report, "general")["undecidable"])
        self.assertAlmostEqual(COMPARE.upper_bound(100), 0.02951, places=5)
        self.assertIn("0（上限 13.91%）", COMPARE.markdown(report))

    def test_groups_sum_over_runs_and_empty_candidates_are_counted(self):
        first, second = [plain("a")], [plain("b")]
        report = COMPARE.compare([
            self.run_files(first, [row(first[0])], [row(first[0], "", candidates=[])]),
            self.run_files(second, [row(second[0])], [row(second[0])])])
        group = self.group(report, "general")
        self.assertEqual((group["n"], group["regressed"], group["empty_candidates_after"]),
                         (2, 1, 1))

    def test_only_named_keys_may_differ(self):
        cases = [plain("a")]
        rows = [row(cases[0])]
        run = self.run_files(cases, rows, rows, after_config={"nll": "on"})
        with self.assertRaisesRegex(COMPARE.InputError, "nll"):
            COMPARE.compare([run])
        self.assertEqual(COMPARE.compare([run], changed=["nll"])["runs"][0]["changed"],
                         {"nll": ["none", "on"]})
        with self.assertRaisesRegex(COMPARE.InputError, "eval_dataset_sha256"):
            COMPARE.compare([run], changed=["eval_dataset_sha256"])

    def test_unusable_inputs_are_rejected(self):
        cases = [plain("a")]
        rows = [row(cases[0])]
        run = self.run_files(cases, rows, rows)
        with self.assertRaisesRegex(COMPARE.InputError, "unknown reproduction id"):
            COMPARE.compare([run], repro_ids=["x"])
        with self.assertRaisesRegex(COMPARE.InputError, "two datasets"):
            COMPARE.compare([run, run])
        self.write(run[4], [plain("a", expected="別")])
        with self.assertRaisesRegex(COMPARE.InputError, "sha256"):
            COMPARE.compare([run])

    def test_net_loss_of_a_subgroup_is_not_offset_by_the_main_group(self):
        cases = [plain("a", expected="1"), plain("b", expected="2"), plain("c"), plain("d", "よ")]
        before = [row(cases[0]), row(cases[1]), row(cases[2], "違"), row(cases[3], "違")]
        after = [row(cases[0], "違"), row(cases[1], "違"), row(cases[2]), row(cases[3])]
        report = self.compare(cases, before, after)
        self.assertEqual(self.group(report, "general")["rules"], [])
        self.assertEqual(self.group(report, "digit")["rules"], [2])
        self.assertEqual([c["id"] for c in report["cases"]], ["a", "b"])

    def test_pending_group_claims_neither_rule_2_nor_a_bound(self):
        cases = [plain(i, i) for i in ("a", "b", "c")]
        before = [row(c) for c in cases]
        report = self.compare(cases, before, [row(cases[0], "違"), row(cases[1], "違")])
        self.assertEqual(report["rules"], [])
        self.assertIn("0（未確定）", COMPARE.markdown(report))
        self.assertNotIn("上限", COMPARE.markdown(report))

    def test_cer_is_a_micro_average(self):
        cases = [plain("a", expected="長い表層だ"), plain("b", expected="短")]
        before = [row(c) for c in cases]
        after = [before[0], row(cases[1], "違")]
        group = self.group(self.compare(cases, before, after), "general")
        self.assertAlmostEqual(group["after_cer"], 1 / 6)

    def test_category_filter_narrows_the_denominator(self):
        cases = [plain("a"), plain("b", category="homophone")]
        rows = [row(cases[1])]
        filtered = {"category_filter": "homophone"}
        report = COMPARE.compare([self.run_files(cases, rows, rows, filtered, filtered)])
        self.assertEqual([(g["group"], g["n"]) for g in report["groups"]], [("homophone", 1)])

    def test_conditions_that_cannot_be_the_change(self):
        cases = [plain("a")]
        rows = [row(cases[0])]
        for key in COMPARE.FIXED_KEYS:
            with self.subTest(key), self.assertRaisesRegex(COMPARE.InputError, "may differ"):
                COMPARE.compare([self.run_files(cases, rows, rows)], changed=[key])
        run = self.run_files(cases, rows, rows, after_config={"model_sha256": "a" * 64})
        with self.assertRaisesRegex(COMPARE.InputError, "separate tables"):
            COMPARE.compare([run], changed=["model_sha256"])
        other = [plain("b")]
        second = self.run_files(other, [row(other[0])], [row(other[0])],
                                after_config={"build_id": "another"})
        with self.assertRaisesRegex(COMPARE.InputError, "after_commit"):
            COMPARE.compare([self.run_files(cases, rows, rows), second])

    def test_per_case_from_another_evaluation_is_rejected(self):
        cases = [plain("a")]
        run = self.run_files(cases, [row(cases[0])], [row(cases[0])])
        self.write(run[3], [row(cases[0], "違")])
        with self.assertRaisesRegex(COMPARE.InputError, "do not match"):
            COMPARE.compare([run])

    def test_unusable_input_exits_with_2(self):
        cases = [plain("a")]
        broken = row(cases[0])
        del broken["cer"]
        run = self.run_files(cases, [row(cases[0])], [broken])
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(COMPARE.main(["--run", *map(str, run)]), 2)
            good = self.run_files(cases, [row(cases[0])], [row(cases[0])])
            self.assertEqual(COMPARE.main(["--run", *map(str, good), "--markdown",
                                           str(self.root / "missing/report.md")]), 2)

    def test_changed_key_must_move_the_same_way_in_every_run(self):
        first, second = [plain("a")], [plain("b")]
        off, on = {"nll": "off"}, {"nll": "on"}

        def run(cases, before, after):
            rows = [row(cases[0])]
            return self.run_files(cases, rows, rows, before, after)

        forward = run(first, off, on)
        for name, other in (("reversed", run(second, on, off)),
                            ("another before", run(second, {"nll": "none"}, on))):
            with self.subTest(name), self.assertRaisesRegex(COMPARE.InputError, "before and after"):
                COMPARE.compare([forward, other], changed=["nll"])
        with self.assertRaisesRegex(COMPARE.InputError, "did not change"):
            COMPARE.compare([run(first, on, on), run(second, on, on)], changed=["nll"])
        # A key that is not the change may differ between the runs.
        kept = {"decode": "greedy"}
        report = COMPARE.compare(
            [forward, run(second, {**off, **kept}, {**on, **kept})], changed=["nll"])
        self.assertEqual(len(report["runs"]), 2)

    def test_pending_and_a_rule_are_both_reported(self):
        cases = [plain("a"), plain("b")]
        report = self.compare(cases, [row(cases[0]), row(cases[1])], [row(cases[0], "違")],
                              repro_ids=["a"])
        text = COMPARE.markdown(report)
        self.assertIn("**判定は保留**", text)
        self.assertIn("**自動では採らない**: 規則 1", text)

    def test_unpaired_contrast_partner_leaves_the_group_unsettled(self):
        cases = [plain("a", "てんき", "天気", "homophone"), plain("b", "てんき", "転記")]
        rows = [row(c) for c in cases]
        report = self.compare(cases, rows, [rows[0]])
        line = next(l for l in COMPARE.markdown(report).split("\n") if "`homophone`" in l)
        self.assertIn("0（未確定）", line)
        self.assertIn("保留（対例の相手が対にできない 1 件）", line)
        self.assertNotIn("規則に当たらない", line)

    def test_typo_cer_and_false_positive_rate_must_match_the_result(self):
        clean = [typo("c", "表", "typo_clean", raw_keys="c")]
        run = self.run_files(clean, [row(clean[0])], [row(clean[0])])
        self.write(run[3], [row(clean[0], corrected=True)])
        with self.assertRaisesRegex(COMPARE.InputError, "do not match"):
            COMPARE.compare([run])
        cases = [plain("a", expected="表現")]
        run = self.run_files(cases, [row(cases[0])], [row(cases[0], "違")])
        self.write(run[3], [row(cases[0], "違", cer=0.5)])
        with self.assertRaisesRegex(COMPARE.InputError, "do not match"):
            COMPARE.compare([run])

    def test_typo_rows_need_typo_corrected(self):
        cases = [typo("c", "表", "typo_clean")]
        broken = row(cases[0])
        del broken["typo_corrected"]
        with self.assertRaisesRegex(COMPARE.InputError, "does not match the dataset"):
            self.compare(cases, [row(cases[0])], [broken])

    def test_acceptable_surface_is_correct_and_skews_a_pair(self):
        cases = [plain("a", "てんき", "天気", acceptable=["てんき"]),
                 plain("b", "てんき", "転記", acceptable=["転き"])]
        rows = [row(cases[0]), row(cases[1])]
        accepted = row(cases[0], "てんき", rank=1, cer=1.0)
        report = self.compare(cases, rows, [accepted, rows[1]])
        self.assertEqual(self.group(report, "general")["both_correct"], 2)
        skewed = self.compare(cases, rows, [row(cases[0], "転き"), rows[1]])
        self.assertEqual([c["kinds"] for c in skewed["cases"]], [["対例の片寄り"]])

    def test_read_error_names_the_path_once(self):
        path = self.write(self.root / "twice.jsonl", [{"id": "a"}, {"id": "a"}])
        with self.assertRaises(COMPARE.InputError) as caught:
            COMPARE.read_jsonl(path)
        self.assertEqual(str(caught.exception).count("twice.jsonl"), 1)

    def test_command_writes_markdown_and_json(self):
        cases = [plain("a")]
        before = [row(cases[0])]
        run = self.run_files(cases, before, [row(cases[0], "a|b")])
        markdown, data = self.root / "report.md", self.root / "report.json"
        status = COMPARE.main(["--run", *map(str, run), "--markdown", str(markdown),
                               "--json", str(data)])
        self.assertEqual(status, 0)
        self.assertIn("a\\|b", markdown.read_text(encoding="utf-8"))
        self.assertEqual(json.loads(data.read_text(encoding="utf-8"))["cases"][0]["id"], "a")
