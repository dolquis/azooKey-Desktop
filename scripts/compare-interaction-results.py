"""Compare two operation tests per sentence (conversion-quality spec section 16, axis 2).

BEFORE and AFTER are the --output files of azookey_interaction_eval on the same data. The exit
code is 0 whatever the verdict (section 16 does not fail CI) and 2 for unusable input.
"""

import argparse
import importlib.util
import json
from pathlib import Path
import statistics
import sys


# The compatibility check, the bound of rule 3 and the input errors are those of axis 1.
_SPEC = importlib.util.spec_from_file_location(
    "compare_quality", Path(__file__).with_name("compare-quality-results.py"))
AXIS1 = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(AXIS1)
QUALITY = AXIS1.QUALITY
InputError = AXIS1.InputError

REPORT_VERSION = 1
# A report holds the times of every key, so it outgrows the limit of the bench results.
MAX_REPORT_BYTES = 64 * 1024 * 1024
STATUSES = ("committed", "unreachable", "failed")
COUNTS = ("candidate_moves", "resizes", "partial_commits", "deletions", "retypes")
ANSWER_COUNTS = ("late_answers", "model_deadline_answers", "model_error_answers")
# Not compatibility keys of section 14.1, but the numbers do not compare when they differ.
FIXED_REPORT_KEYS = ("build_config", "settings_overrides")
# The driver writes every other compatibility key, so the defaults for older bench results do not
# apply to its reports.
UNWRITTEN_KEYS = ("tiny_reranker", "tiny_reranker_model_sha256")
MISSING = "欠落"
DUPLICATED = "重複"
NEWLY_UNREACHABLE = "新規の到達不能"


def require(condition, path, what):
    if not condition:
        raise InputError(f"{path}: {what}")


def is_count(value):
    return type(value) is int and value >= 0


def is_time(value):
    return type(value) in (int, float) and value >= 0


def percentile(values, fraction):
    """InteractionPercentile of the driver; None without a sample."""
    return sorted(values)[int(fraction * (len(values) - 1))] if values else None


def is_text(value):
    return isinstance(value, str) and value != ""


def check_case(case, path):
    require(isinstance(case, dict) and is_text(case.get("id")), path, "a case has no id")
    where = f"case {case['id']}"
    category, subgroups = case.get("category"), case.get("subgroups")
    require(isinstance(category, list) and category and all(map(is_text, category)),
            path, f"{where}: category")
    require(isinstance(subgroups, list) and all(s in AXIS1.SUBGROUPS for s in subgroups)
            and len(set(subgroups)) == len(subgroups), path, f"{where}: subgroups")
    require(is_text(case.get("expected")) and is_text(case.get("reading")),
            path, f"{where}: expected or reading")
    require(case.get("status") in STATUSES, path, f"{where}: status")
    for key in ANSWER_COUNTS:
        require(is_count(case.get(key)), path, f"{where}: {key}")
    if case["status"] == "failed":
        failure = case.get("failure")
        require(isinstance(failure, dict) and is_text(failure.get("kind")),
                path, f"{where}: failure")
        return
    for key in ("missing", "duplicated"):
        require(is_count(case.get(key)), path, f"{where}: {key}")
    corrections = case.get("corrections")
    require(isinstance(corrections, dict)
            and all(is_count(corrections.get(k)) for k in (*COUNTS, "total"))
            and corrections["total"] == sum(corrections[k] for k in COUNTS),
            path, f"{where}: corrections")
    preedit = case.get("preedit_ms")
    require(isinstance(preedit, list) and all(map(is_time, preedit)),
            path, f"{where}: preedit_ms")
    if case["status"] == "committed":
        require(is_time(case.get("sentence_ms")), path, f"{where}: sentence_ms")
    if case["status"] == "unreachable":
        require(is_text(case.get("unreachable_reason")), path, f"{where}: unreachable_reason")


def group_members(cases):
    """Main groups by the first category, then the subgroups (spec section 16.3)."""
    main, sub = {}, {}
    for case in cases:
        main.setdefault(case["category"][0], []).append(case)
        for name in case["subgroups"]:
            sub.setdefault(name, []).append(case)
    return main, sub


def check_summary(summary, members, path, name):
    """Reject group values that are not those of the sentences in the same report."""
    require(isinstance(summary, dict), path, f"{name}: the group values are missing")
    measured = [c for c in members if c["status"] != "failed"]
    committed = [c for c in measured if c["status"] == "committed"]
    totals = [c["corrections"]["total"] for c in committed]
    preedit = [value for c in measured for value in c["preedit_ms"]]
    sentence_ms = [c["sentence_ms"] for c in committed]
    expected = {
        "sentences": len(members), "failed": len(members) - len(measured),
        "committed": len(committed), "unreachable": len(measured) - len(committed),
        "unedited": totals.count(0), "preedit_samples": len(preedit),
        **{k: sum(c[k] for c in measured) for k in ("missing", "duplicated")},
        **{k: sum(c[k] for c in members) for k in ANSWER_COUNTS},
    }
    for key, value in expected.items():
        require(is_count(summary.get(key)) and summary[key] == value,
                path, f"{name}: {key} does not match the sentences")
    corrections = summary.get("corrections")
    require(isinstance(corrections, dict)
            and all(is_count(corrections.get(k))
                    and corrections[k] == sum(c["corrections"][k] for c in committed)
                    for k in COUNTS), path, f"{name}: corrections do not match the sentences")
    # The type is checked too: False == 0 and True == 1.
    for key, value in (("corrections_median", statistics.median(totals) if totals else None),
                       ("sentence_ms_p50", percentile(sentence_ms, 0.50)),
                       ("sentence_ms_p95", percentile(sentence_ms, 0.95)),
                       ("preedit_ms_p95", percentile(preedit, 0.95))):
        require(key in summary and (summary[key] is None or is_time(summary[key]))
                and summary[key] == value, path, f"{name}: {key} does not match the sentences")


def load_report(path):
    try:
        report = QUALITY.read_result(path, MAX_REPORT_BYTES)
    except (OSError, UnicodeError, ValueError) as error:
        raise InputError(f"{path}: {error}") from error
    require(isinstance(report, dict), path, "not an object")
    require(type(report.get("version")) is int and report["version"] == REPORT_VERSION,
            path, f"version is not {REPORT_VERSION}")
    # A report written before the driver had the key has none.
    require(report.get("key_state_guard_failed", False) is False,
            path, "the key state guard failed, or key_state_guard_failed is not a boolean")
    require(is_text(report.get("policy_version")), path, "no policy_version")
    for key in ("config", "deadlines", "summary", "by_category", "by_subgroup"):
        require(isinstance(report.get(key), dict), path, f"no {key}")
    written = [k for k in QUALITY.COMPATIBLE_KEYS if k not in UNWRITTEN_KEYS]
    for key in ("build_id", *FIXED_REPORT_KEYS, *written):
        require(key in report["config"], path, f"config has no {key}")
    cases = report.get("cases")
    require(isinstance(cases, list) and cases, path, "no cases")
    for case in cases:
        check_case(case, path)
    require(len({c["id"] for c in cases}) == len(cases), path, "duplicate id")

    main, sub = group_members(cases)
    for key, groups in (("by_category", main), ("by_subgroup", sub)):
        require(report[key].keys() == groups.keys(), path,
                f"{key} does not have the groups of the sentences")
        for name, members in groups.items():
            check_summary(report[key][name], members, path, name)
    check_summary(report["summary"], cases, path, "summary")
    return report


def check_comparable(before, after, changed):
    """Spec section 16.2, and the policy version of section 16.5."""
    for key in changed:
        if key not in QUALITY.COMPATIBLE_KEYS or key in AXIS1.FIXED_KEYS:
            raise InputError(f"not a key that may differ: {key}")
    if before["policy_version"] != after["policy_version"]:
        raise InputError(f"policy_version differs: {before['policy_version']} and "
                         f"{after['policy_version']}")
    AXIS1.check_compatible(before, after, changed, "operation test")
    for key in changed:
        if QUALITY.compatible_value(AXIS1.config_value(after["config"], key),
                                    AXIS1.config_value(before["config"], key)):
            raise InputError(f"the key named with --changed-key did not change: {key}")
    for key in FIXED_REPORT_KEYS:
        if before["config"][key] != after["config"][key]:
            raise InputError(f"{key} differs")
    if before["deadlines"] != after["deadlines"]:
        raise InputError("deadlines differ")

    old = {c["id"]: c for c in before["cases"]}
    new = {c["id"]: c for c in after["cases"]}
    if old.keys() != new.keys():
        raise InputError(f"the sentences differ: {sorted(old.keys() ^ new.keys())[0]}")
    for case_id, case in old.items():
        for key in ("category", "subgroups", "expected", "reading"):
            if case[key] != new[case_id][key]:
                raise InputError(f"the sentences differ: {case_id}: {key}")
    return old, new


def judge(old, new):
    """The accidents and the change of one sentence (spec sections 16.5 and 16.6)."""
    accidents = []
    # Loss is measured after the change alone, so a sentence that failed before still counts.
    if new["status"] != "failed":
        if new["missing"]:
            accidents.append(MISSING)
        if new["duplicated"]:
            accidents.append(DUPLICATED)
    if old["status"] == "committed" and new["status"] == "unreachable":
        accidents.append(NEWLY_UNREACHABLE)

    # An unreachable sentence is worse than any committed one, and equal to another.
    def cost(case):
        if case["status"] == "unreachable":
            return (1, 0)
        return (0, case["corrections"]["total"])

    change = None
    if "failed" not in (old["status"], new["status"]):
        change = ("improved" if cost(new) < cost(old) else
                  "regressed" if cost(new) > cost(old) else "same")
    return accidents, change


def summarize(name, records, before, after):
    size = len(records)
    pending = sum(r["change"] is None for r in records)
    improved = sum(r["change"] == "improved" for r in records)
    regressed = sum(r["change"] == "regressed" for r in records)
    accidents = sum(bool(r["accidents"]) for r in records)
    rules = [1] if accidents else []
    # A failed sentence can turn out to be an improvement, so only an accident is final.
    if regressed - improved >= 2 and not pending:
        rules.append(2)
    return {"group": name, "n": size, "pending": pending, "improved": improved,
            "regressed": regressed, "accidents": accidents,
            "upper_bound": AXIS1.upper_bound(size), "rules": rules,
            "undecidable": size < AXIS1.MIN_GROUP_SIZE,
            # With no committed sentence on one side there are no corrections to compare.
            "no_committed": not (before["committed"] and after["committed"]),
            "before": before, "after": after}


def compare(before_path, after_path, changed=()):
    before, after = load_report(Path(before_path)), load_report(Path(after_path))
    old, new = check_comparable(before, after, changed)

    records = []
    for case_id, case in old.items():
        accidents, change = judge(case, new[case_id])
        records.append({"id": case_id, "main": case["category"][0], "sub": case["subgroups"],
                        "old": case, "new": new[case_id], "accidents": accidents,
                        "change": change})

    groups = [summarize(n, [r for r in records if r["main"] == n],
                        before["by_category"][n], after["by_category"][n])
              for n in sorted({r["main"] for r in records})]
    for name in AXIS1.SUBGROUPS:
        members = [r for r in records if name in r["sub"]]
        if members:
            groups.append(summarize(name, members, before["by_subgroup"][name],
                                    after["by_subgroup"][name]))

    losing = {g["group"] for g in groups if g["regressed"] - g["improved"] >= 1}
    listed = []
    for record in records:
        kinds = list(record["accidents"])
        member_of = [record["main"], *record["sub"]]
        if not kinds and record["change"] == "regressed" and losing.intersection(member_of):
            kinds = [AXIS1.REGRESSION]
        if kinds:
            listed.append({"id": record["id"], "groups": member_of, "kinds": kinds,
                           "before": side_of(record["old"]), "after": side_of(record["new"])})

    config = after["config"]
    return {
        "configuration": "モデルあり" if config["model_sha256"] else "モデルなし",
        "policy_version": after["policy_version"], "version": after["version"],
        "eval_dataset_sha256": config["eval_dataset_sha256"],
        "before_commit": before["config"]["build_id"], "after_commit": config["build_id"],
        "keys": {k: AXIS1.config_value(config, k) for k in QUALITY.COMPATIBLE_KEYS},
        "changed": {k: [AXIS1.config_value(before["config"], k),
                        AXIS1.config_value(config, k)] for k in changed},
        "answers": {k: [before["summary"][k], after["summary"][k]] for k in ANSWER_COUNTS},
        "failed_ids": {side: [c["id"] for c in report["cases"] if c["status"] == "failed"]
                       for side, report in (("before", before), ("after", after))},
        "unreachable": [before["summary"]["unreachable"], after["summary"]["unreachable"]],
        "groups": groups, "cases": listed,
        "pending_ids": [r["id"] for r in records if r["change"] is None],
        "rules": sorted({rule for g in groups for rule in g["rules"]}),
    }


def side_of(case):
    """What the list says of one side. The corrections of an unreachable sentence are partial."""
    return {"status": case["status"],
            "corrections": case["corrections"]["total"] if case["status"] == "committed" else None,
            "unreachable_reason": case.get("unreachable_reason")}


def arrow(before, after):
    return f"{before}→{after}"


def number(value, scale=1.0, digits=None):
    if value is None:
        return "—"
    return f"{value * scale:g}" if digits is None else f"{value * scale:.{digits}f}"


def accident_cell(group):
    if group["accidents"]:
        return str(group["accidents"])
    if group["pending"]:
        return "0（未確定）"
    return f"0（上限 {group['upper_bound'] * 100:.2f}%）"


def verdict_cell(group):
    text = "、".join(f"規則 {rule}" for rule in group["rules"])
    notes = []
    if group["pending"]:
        notes.append(f"保留（対にできない {group['pending']} 件）")
    if group["no_committed"]:
        notes.append("修正の数は判定不能（前か後に確定した文が無い）")
    if not text and not group["pending"]:
        text = "規則に当たらない"
    if group["undecidable"]:
        notes.append(f"判定不能（{AXIS1.MIN_GROUP_SIZE} 件未満）")
    return "。".join(([text] if text else []) + notes)


def operation_row(configuration, group):
    before, after = group["before"], group["after"]

    def compared(cell):
        return "判定不能" if group["no_committed"] else arrow(cell(before), cell(after))

    def total(side):
        corrections = sum(side["corrections"][k] for k in COUNTS)
        return f"{corrections} / {number(side['corrections_median'])}"

    return [configuration, f"`{group['group']}`", group["n"],
            compared(lambda s: s["unedited"]), compared(total),
            *(compared(lambda s, k=key: s["corrections"][k]) for key in COUNTS),
            arrow(before["unreachable"], after["unreachable"]), group["improved"],
            group["regressed"], accident_cell(group), verdict_cell(group)]


def time_row(configuration, group):
    before, after = group["before"], group["after"]

    def sentence(side):
        return (f"{number(side['sentence_ms_p50'], 0.001, 2)} / "
                f"{number(side['sentence_ms_p95'], 0.001, 2)}")

    return [configuration, f"`{group['group']}`", group["n"],
            arrow(sentence(before), sentence(after)),
            arrow(number(before["preedit_ms_p95"], digits=2),
                  number(after["preedit_ms_p95"], digits=2)),
            "未測定", arrow(before["missing"], after["missing"]),
            arrow(before["duplicated"], after["duplicated"])]


def table(header, rows):
    # The first two and the last columns of these tables are text, the rest are numbers.
    lines = ["| " + " | ".join(header) + " |", "|" + "---|" * len(header)]
    lines += ["| " + " | ".join(AXIS1.cell(v) for v in row) + " |" for row in rows]
    return lines


def side_cells(side):
    if side["status"] == "failed":
        return ["—", "失敗"]
    if side["status"] == "unreachable":
        return ["—", f"あり（{side['unreachable_reason']}）"]
    return [side["corrections"], "なし"]


def listed_ids(ids):
    return f"{len(ids)} 件" + ("（" + "、".join(f"`{i}`" for i in ids) + "）" if ids else "")


def markdown(report):
    keys = ", ".join(f"{k}={v}" for k, v in report["keys"].items())
    changed = ", ".join(f"{k}: {a} → {b}" for k, (a, b) in report["changed"].items()) or "なし"
    failed = report["failed_ids"]
    lines = [
        "## 変換品質の比較（軸 2）", "",
        f"- 前 `{report['before_commit']}`、後 `{report['after_commit']}`、"
        f"違ってよいキー: {changed}",
        f"- 互換キー（後）: version={report['version']}, {keys}",
        f"- 操作試験のデータの SHA-256: `{report['eval_dataset_sha256']}`",
        f"- 操作の方針の版: {report['policy_version']}",
        f"- 合計と中央値から除いた文: 失敗は前 {listed_ids(failed['before'])}、"
        f"後 {listed_ids(failed['after'])}。到達不能は{arrow(*report['unreachable'])} 件",
        "- 応答の件数（前→後）: " + "、".join(
            f"{k} {arrow(*v)}" for k, v in report["answers"].items()),
        "",
    ]
    if report["pending_ids"]:
        lines += [f"**判定は保留**: 前か後で失敗して対にできない文が "
                  f"{listed_ids(report['pending_ids'])}", ""]
    if report["rules"]:
        lines += ["**自動では採らない**: " +
                  "、".join(f"規則 {r}" for r in report["rules"]) + " に当たる", ""]
    elif not report["pending_ids"]:
        lines += ["規則 1・規則 2 に当たらない（軸 2）", ""]

    configuration = report["configuration"]
    lines += ["### 表 2（軸 2 の操作。セルは「前→後」）", ""]
    lines += table(["構成", "群", "文", "修正 0", "修正のキーの合計 / 中央値", "候補移動", "伸縮",
                    "部分確定", "削除", "打ち直し", "到達不能", "改善", "悪化", "事故", "判定"],
                   [operation_row(configuration, g) for g in report["groups"]])
    lines += ["", "### 表 3（時間と欠落・重複。セルは「前→後」）", ""]
    lines += table(["構成", "群", "文", "確定まで p50 / p95 (s)",
                    "TIP 内の打鍵から preedit まで p95 (ms)", "実アプリの表示 p95", "欠落", "重複"],
                   [time_row(configuration, g) for g in report["groups"]])
    lines += ["", "### 一覧", ""]
    if report["cases"]:
        lines += table(
            ["id", "群", "区分", "前の修正のキー", "前の到達不能", "後の修正のキー", "後の到達不能"],
            [[c["id"], ", ".join(c["groups"]), "、".join(c["kinds"]),
              *side_cells(c["before"]), *side_cells(c["after"])] for c in report["cases"]])
    else:
        lines.append("一覧に載せる文は無い。")
    return "\n".join(lines) + "\n"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path, help="--output of the build before the change")
    parser.add_argument("after", type=Path, help="--output of the build after the change")
    parser.add_argument("--changed-key", action="append", default=[],
                        help="compatibility key that is the change under comparison")
    parser.add_argument("--markdown", type=Path, help="default: standard output")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args(argv)
    try:
        report = compare(args.before, args.after, args.changed_key)
        text = markdown(report)
        if args.markdown:
            args.markdown.write_text(text, encoding="utf-8")
        else:
            sys.stdout.buffer.write(text.encode("utf-8"))
        if args.json:
            args.json.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n",
                                 encoding="utf-8")
    except (InputError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
