"""scripts/compare-interaction-results.py, the axis 2 tables of conversion-quality spec section 16."""

from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
from pathlib import Path
import statistics
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "compare_interaction", ROOT / "scripts/compare-interaction-results.py")
TOOL = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(TOOL)


def sentence(case_id, category="general", subgroups=(), status="committed", counts=(0,) * 5,
             missing=0, duplicated=0, reason="last_segment_missing", late=0, ms=900.0,
             preedit=(12.0,)):
    row = {"id": case_id, "category": [category], "subgroups": list(subgroups),
           "expected": f"正解 {case_id}", "reading": "よみ", "status": status,
           "late_answers": late, "model_deadline_answers": 0, "model_error_answers": 0}
    if status == "failed":
        row["failure"] = {"kind": "host_error", "detail": "x"}
        return row
    row.update(missing=missing, duplicated=duplicated, preedit_ms=list(preedit),
               corrections=dict(zip(TOOL.COUNTS, counts), total=sum(counts)))
    if status == "unreachable":
        row["unreachable_reason"] = reason
    else:
        row["sentence_ms"] = ms
    return row


def group_values(members):
    measured = [c for c in members if c["status"] != "failed"]
    committed = [c for c in measured if c["status"] == "committed"]
    totals = [c["corrections"]["total"] for c in committed]
    times = [c["sentence_ms"] for c in committed]
    preedit = [value for c in measured for value in c["preedit_ms"]]
    return {
        "sentences": len(members), "failed": len(members) - len(measured),
        "committed": len(committed), "unreachable": len(measured) - len(committed),
        "unedited": totals.count(0),
        "corrections": {k: sum(c["corrections"][k] for c in committed) for k in TOOL.COUNTS},
        "corrections_median": statistics.median(totals) if totals else None,
        "sentence_ms_p50": TOOL.percentile(times, 0.50),
        "sentence_ms_p95": TOOL.percentile(times, 0.95),
        "preedit_ms_p95": TOOL.percentile(preedit, 0.95), "preedit_samples": len(preedit),
        **{k: sum(c[k] for c in measured) for k in ("missing", "duplicated")},
        **{k: sum(c[k] for c in members) for k in TOOL.ANSWER_COUNTS},
    }


def report(cases, commit="before", **config):
    main, sub = TOOL.group_members(cases)
    return {
        "version": 1, "policy_version": "v1",
        "config": {
            "model_sha256": "", "backend": "cpu", "decode": "simple", "beam_width": 1,
            "n_best": 5, "max_new_tokens": 0, "prompt_template_version": 0,
            "thread_count": 1, "batch_size": 1, "typo_correction_mode": "suggest",
            "learning_state": "empty", "typo_learning": "none", "typo_guards": "default",
            "typo_hyp_nll": "off", "dictionary_bundle_sha256": "none", "lattice": "off",
            "lattice_with_model": "off", "nll": "off", "nll_breaker": "product",
            "first_clause_probe": "off", "eval_source": "bundled", "profile_sha256": "none",
            "category_filter": "all", "eval_dataset_sha256": "data-hash", "build_id": commit,
            "build_config": "Release", "settings_overrides": {"a": "temporary"}, **config},
        "deadlines": {"window_ms": 0, "per_key_ms": 0, "product_window_ms": 750},
        "summary": group_values(cases),
        "by_category": {n: group_values(m) for n, m in main.items()},
        "by_subgroup": {n: group_values(m) for n, m in sub.items()},
        "cases": cases, "failures": [],
    }


class CompareInteractionTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="compare-interaction-test-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def write(self, name, value):
        path = self.root / name
        path.write_text(value if isinstance(value, str) else json.dumps(value, ensure_ascii=False),
                        encoding="utf-8")
        return path

    def compare(self, before, after, changed=()):
        return TOOL.compare(self.write("before.json", before), self.write("after.json", after),
                            changed)

    def groups(self, result):
        return {g["group"]: g for g in result["groups"]}

    def assert_rejected(self, before, after, message, changed=()):
        with self.assertRaisesRegex(TOOL.InputError, message):
            self.compare(before, after, changed)

    def test_tables_and_list_from_hand_computed_reports(self):
        # before: a needs 0 keys, b 2 moves + 1 resize, c is unreachable, d 1 move, e 4 keys.
        # after:  a needs 0 keys, b 1 move (improved), c commits with 0 (improved),
        #         d 3 moves (regressed), e is unreachable (regressed, an accident).
        # The times of the committed sentences are 100, 300, 500 and 900 ms before, and 1000, 1200,
        # 1400 and 2000 ms after. The preedit times include those of the unreachable sentences.
        before = report([
            sentence("a", ms=100.0), sentence("b", counts=(2, 1, 0, 0, 0), ms=300.0),
            sentence("c", status="unreachable", preedit=(40.0, 40.0)),
            sentence("d", counts=(1, 0, 0, 0, 0), ms=500.0),
            sentence("e", subgroups=["digit"], counts=(0, 0, 1, 1, 2), ms=900.0)])
        after = report([
            sentence("a", ms=2000.0, preedit=(11.0,)),
            sentence("b", counts=(1, 0, 0, 0, 0), ms=1000.0, preedit=(11.0,)),
            sentence("c", ms=1400.0, preedit=(11.0,)),
            sentence("d", counts=(3, 0, 0, 0, 0), ms=1200.0, preedit=(11.0,)),
            sentence("e", subgroups=["digit"], status="unreachable", reason="key_limit",
                     preedit=(11.0,))], commit="after")
        result = self.compare(before, after)
        groups = self.groups(result)
        self.assertEqual(["general", "digit"], list(groups))
        general, digit = groups["general"], groups["digit"]
        self.assertEqual((5, 2, 2, 1, [1]),
                         tuple(general[k] for k in
                               ("n", "improved", "regressed", "accidents", "rules")))
        self.assertEqual((1, 0, 1, 1, [1]),
                         tuple(digit[k] for k in
                               ("n", "improved", "regressed", "accidents", "rules")))
        self.assertEqual([1], result["rules"])
        # d is listed only as a member of a group that loses; general gains as much as it loses.
        self.assertEqual([("e", [TOOL.NEWLY_UNREACHABLE])],
                         [(c["id"], c["kinds"]) for c in result["cases"]])

        text = TOOL.markdown(result)
        self.assertIn(
            "| モデルなし | `general` | 5 | 1→2 | 8 / 2→4 / 0.5 | 3→4 | 1→0 | 1→0 | 1→0 | 2→0 "
            "| 1→1 | 2 | 2 | 1 | 規則 1。判定不能（20 件未満） |", text)
        self.assertIn(
            "| モデルなし | `general` | 5 | 0.30 / 0.50→1.20 / 1.40 | 40.00→11.00 | 未測定 "
            "| 0→0 | 0→0 |", text)
        self.assertIn("| e | general, digit | 新規の到達不能 | 4 | なし | — | あり（key_limit） |",
                      text)
        self.assertIn("**自動では採らない**: 規則 1 に当たる", text)
        self.assertIn("操作の方針の版: v1", text)
        self.assertIn("操作試験のデータの SHA-256: `data-hash`", text)
        self.assertIn("前 `before`、後 `after`", text)

    def test_loss_after_the_change_is_an_accident_and_before_it_is_not(self):
        before = report([sentence("a", missing=1), sentence("b"), sentence("c"),
                         sentence("d", status="unreachable")])
        after = report([sentence("a"), sentence("b", missing=1, duplicated=1), sentence("c"),
                        sentence("d", status="unreachable", duplicated=2)], commit="after")
        result = self.compare(before, after)
        self.assertEqual(2, self.groups(result)["general"]["accidents"])
        self.assertEqual([("b", ["欠落", "重複"]), ("d", ["重複"])],
                         [(c["id"], c["kinds"]) for c in result["cases"]])
        self.assertIn("| 1→1 | 0 | 0 | 2 | 規則 1。判定不能（20 件未満） |", TOOL.markdown(result))
        self.assertIn("| 未測定 | 1→1 | 0→3 |", TOOL.markdown(result))

    def test_net_loss_of_one_lists_the_sentence_and_of_two_hits_rule_two(self):
        same = [sentence(f"s{i}") for i in range(18)]
        worse = (1, 0, 0, 0, 0)
        before = report(same + [sentence("x"), sentence("y")])
        for losses, rules in ((1, []), (2, [2])):
            with self.subTest(losses=losses):
                changed = [sentence("x", counts=worse),
                           sentence("y", counts=worse if losses == 2 else (0,) * 5)]
                result = self.compare(before, report(same + changed, commit="after"))
                general = self.groups(result)["general"]
                self.assertEqual((losses, rules, False),
                                 (general["regressed"], general["rules"], general["undecidable"]))
                self.assertEqual([[TOOL.AXIS1.REGRESSION]] * losses,
                                 [c["kinds"] for c in result["cases"]])
                cell = TOOL.accident_cell(general)
                self.assertEqual("0（上限 13.91%）", cell)
        self.assertEqual("規則に当たらない", TOOL.verdict_cell(self.groups(
            self.compare(before, report(same + [sentence("x"), sentence("y")],
                                        commit="after")))["general"]))

    def test_group_without_a_committed_sentence_is_undecidable(self):
        typo = [sentence(f"t{i}", "typo", status="unreachable") for i in range(20)]
        result = self.compare(report(typo), report(typo, commit="after"))
        self.assertIn(
            "| モデルなし | `typo` | 20 | 判定不能 | 判定不能 | 判定不能 | 判定不能 | 判定不能 "
            "| 判定不能 | 判定不能 | 20→20 | 0 | 0 | 0（上限 13.91%） "
            "| 規則に当たらない。修正の数は判定不能（前か後に確定した文が無い） |",
            TOOL.markdown(result))
        self.assertIn("| — / —→— / — |", TOOL.markdown(result))

    def test_group_that_becomes_unreachable_still_hits_the_rules(self):
        before = report([sentence("a", "typo"), sentence("b", "typo")])
        after = report([sentence("a", "typo", status="unreachable"),
                        sentence("b", "typo", status="unreachable")], commit="after")
        typo = self.groups(self.compare(before, after))["typo"]
        self.assertEqual((2, 2, [1, 2], True),
                         (typo["regressed"], typo["accidents"], typo["rules"],
                          typo["no_committed"]))
        self.assertTrue(TOOL.verdict_cell(typo).startswith("規則 1、規則 2。修正の数は判定不能"))

    def test_failed_sentences_are_counted_and_hold_the_verdict(self):
        before = report([sentence("a", status="failed"), sentence("b"), sentence("c"),
                         sentence("d")])
        after = report([sentence("a"), sentence("b", counts=(1, 0, 0, 0, 0)),
                        sentence("c", counts=(1, 0, 0, 0, 0)),
                        sentence("d", status="failed")], commit="after")
        result = self.compare(before, after)
        general = self.groups(result)["general"]
        # Two regressions, but the failed sentences could be two improvements.
        self.assertEqual((2, 2, []), (general["pending"], general["regressed"], general["rules"]))
        self.assertEqual(["a", "d"], result["pending_ids"])
        text = TOOL.markdown(result)
        self.assertIn("失敗は前 1 件（`a`）、後 1 件（`d`）", text)
        self.assertIn("**判定は保留**", text)
        self.assertNotIn("規則 1・規則 2 に当たらない", text)
        self.assertIn("| 0（未確定） | 保留（対にできない 2 件）。判定不能（20 件未満） |", text)
        # The failed sentence of one side is outside that side's sums alone.
        self.assertIn("| 3→1 | 0 / 0→2 / 1 |", text)

    def test_policy_version_and_compatibility_keys_must_match(self):
        cases = [sentence("a")]
        before, after = report(cases), report(cases, commit="after")
        self.assert_rejected(before, dict(after, policy_version="v2"), "policy_version differs")
        self.assert_rejected(before, dict(after, version=2), "version is not 1")
        for key, value in (("lattice", "on"), ("eval_dataset_sha256", "other"),
                           ("learning_state", "sha256:0"), ("thread_count", 2)):
            with self.subTest(key=key):
                self.assert_rejected(before, report(cases, commit="after", **{key: value}),
                                     f"compatibility key differs: {key}")
        self.assert_rejected(before, report(cases, commit="after", model_sha256="m"),
                             "separate tables", changed=["model_sha256"])
        self.assert_rejected(before, report(cases, commit="after", build_config="Debug"),
                             "build_config differs")
        self.assert_rejected(before, report(cases, commit="after", settings_overrides={}),
                             "settings_overrides differs")
        self.assert_rejected(before, dict(after, deadlines={"window_ms": 750}),
                             "deadlines differ")

    def test_only_the_named_key_may_differ(self):
        cases = [sentence("a")]
        before, after = report(cases), report(cases, commit="after", nll="on")
        result = self.compare(before, after, ["nll"])
        self.assertEqual(["off", "on"], result["changed"]["nll"])
        self.assertIn("違ってよいキー: nll: off → on", TOOL.markdown(result))
        self.assert_rejected(before, after, "not a key that may differ",
                             changed=["eval_dataset_sha256"])
        self.assert_rejected(before, report(cases, commit="after"), "did not change",
                             changed=["nll"])

    def test_sentence_sets_must_be_the_same(self):
        before = report([sentence("a"), sentence("b")])
        self.assert_rejected(before, report([sentence("a")]), "the sentences differ: b")
        self.assert_rejected(before, report([sentence("a"), sentence("c")]),
                             "the sentences differ: b")
        other = sentence("b")
        other["expected"] = "別"
        self.assert_rejected(before, report([sentence("a"), other]),
                             "the sentences differ: b: expected")

    def test_missing_or_inconsistent_fields_are_rejected(self):
        cases = [sentence("a", subgroups=["digit"]), sentence("b")]
        good = report(cases)

        def broken(change):
            value = json.loads(json.dumps(good))
            change(value)
            return value

        for name, change, message in (
                ("no cases", lambda r: r.update(cases=[]), "no cases"),
                ("no summary", lambda r: r.pop("by_category"), "no by_category"),
                ("no build", lambda r: r["config"].pop("build_id"), "config has no build_id"),
                ("case key", lambda r: r["cases"][0].pop("missing"), "case a: missing"),
                ("counts", lambda r: r["cases"][0]["corrections"].update(total=1),
                 "case a: corrections"),
                ("status", lambda r: r["cases"][0].update(status="ok"), "case a: status"),
                ("boolean", lambda r: r["cases"][0].update(missing=False), "case a: missing"),
                ("duplicate", lambda r: r["cases"][1].update(id="a"), "duplicate id"),
                ("dropped", lambda r: r["cases"].pop(), "sentences does not match"),
                ("group", lambda r: r["by_subgroup"].clear(), "does not have the groups"),
                ("sum", lambda r: r["by_category"]["general"]["corrections"].update(resizes=1),
                 "corrections do not match"),
                ("median", lambda r: r["summary"].update(corrections_median=1),
                 "corrections_median"),
                ("p50", lambda r: r["summary"].update(sentence_ms_p50=1.0), "sentence_ms_p50"),
                ("p95", lambda r: r["summary"].update(sentence_ms_p95=None), "sentence_ms_p95"),
                ("preedit", lambda r: r["by_category"]["general"].update(preedit_ms_p95=0.0),
                 "preedit_ms_p95"),
                ("no preedit", lambda r: r["summary"].pop("preedit_ms_p95"), "preedit_ms_p95"),
                ("case time", lambda r: r["cases"][0].pop("sentence_ms"), "case a: sentence_ms"),
                ("case keys", lambda r: r["cases"][0].pop("preedit_ms"), "case a: preedit_ms"),
                ("samples", lambda r: r["cases"][0]["preedit_ms"].append(1.0), "preedit_samples"),
                # A bench result may leave these out; the driver always writes them.
                ("nll", lambda r: r["config"].pop("nll"), "config has no nll"),
                ("backend", lambda r: r["config"].pop("backend"), "config has no backend")):
            with self.subTest(name=name):
                self.assert_rejected(good, broken(change), message)

    def test_summary_values_of_another_type_are_rejected(self):
        # False == 0 and True == 1, so an equality check alone would accept each of these.
        for name, cases, key, value in (
                ("correction", [sentence("a")], "resizes", False),
                ("median", [sentence("a")], "corrections_median", False),
                ("p50", [sentence("a", ms=1.0)], "sentence_ms_p50", True),
                ("p95", [sentence("a", ms=0.0)], "sentence_ms_p95", False),
                ("preedit", [sentence("a", preedit=(1.0,))], "preedit_ms_p95", True)):
            good = report(cases)
            bad = json.loads(json.dumps(good))
            values = bad["summary"]["corrections"] if name == "correction" else bad["summary"]
            values[key] = value
            with self.subTest(name=name):
                self.compare(good, good)
                self.assert_rejected(good, bad, "corrections do not match"
                                     if name == "correction" else key)

    def test_report_of_a_failed_key_state_guard_is_rejected(self):
        passed = {**report([sentence("a")]), "key_state_guard_failed": False}
        older = report([sentence("a")])
        # A report written before the key has none and still compares.
        self.compare(older, passed)
        for value in (True, 0, None):
            failed = {**older, "key_state_guard_failed": value}
            with self.subTest(value=value):
                self.assert_rejected(failed, passed, "before.json: the key state guard failed")
                self.assert_rejected(passed, failed, "after.json: the key state guard failed")

    def test_broken_json_is_rejected_with_exit_code_two(self):
        good = self.write("good.json", report([sentence("a")]))
        text = good.read_text(encoding="utf-8")
        for name, value in (("cut", text[:-3]), ("duplicate", '{"version": 1, "version": 1}'),
                            ("nan", text.replace("900.0", "NaN")),
                            ("huge", text.replace("900.0", "1e999")), ("list", "[]")):
            with self.subTest(name=name):
                bad = self.write(f"{name}.json", value)
                errors, output = io.StringIO(), self.root / "table.md"
                with redirect_stderr(errors):
                    code = TOOL.main([str(good), str(bad), "--markdown", str(output)])
                self.assertEqual(2, code)
                self.assertIn(f"{name}.json", errors.getvalue())
                self.assertFalse(output.exists())
        with redirect_stderr(io.StringIO()):
            self.assertEqual(2, TOOL.main([str(good), str(self.root / "absent.json")]))

    def test_command_writes_markdown_and_json_and_exits_zero_on_a_hit_rule(self):
        before = self.write("before.json", report([sentence("a")]))
        after = self.write("after.json", report(
            [sentence("a", status="unreachable")], commit="after"))
        table, data = self.root / "table.md", self.root / "table.json"
        with redirect_stdout(io.StringIO()):
            code = TOOL.main([str(before), str(after), "--markdown", str(table),
                              "--json", str(data)])
        self.assertEqual(0, code)
        self.assertIn("### 表 3", table.read_text(encoding="utf-8"))
        self.assertEqual([1], json.loads(data.read_text(encoding="utf-8"))["rules"])


if __name__ == "__main__":
    unittest.main()
