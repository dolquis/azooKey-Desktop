"""Compare two quality evaluations per case (conversion-quality spec section 16, axis 1).

Each --run names one dataset and its before and after output (--output and --per-case of
azookey_bench --eval). Groups are summed over all runs; contrast pairs are formed inside one run.
The exit code is 0 whatever the verdict (section 16 does not fail CI) and 2 for unusable input.
"""

import argparse
import hashlib
import importlib.util
import json
import math
from pathlib import Path
import sys
import unicodedata


_SPEC = importlib.util.spec_from_file_location(
    "quality_bench", Path(__file__).with_name("run-quality-bench.py"))
QUALITY = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(QUALITY)

SUBGROUPS = ("digit", "latin", "symbol", "long", "katakana")
# The same data and the same learning state on both sides (spec section 16.2), and the same
# selection of cases.
FIXED_KEYS = ("eval_dataset_sha256", "eval_source", "category_filter", "learning_state",
              "typo_learning")
MIN_GROUP_SIZE = 20
LONG_READING = 20
NEW_OVERCORRECTION = "新規の誤補正"
REPRO_REGRESSION = "再現例の悪化"
PAIR_SKEW = "対例の片寄り"
ACCIDENTS = (NEW_OVERCORRECTION, REPRO_REGRESSION, PAIR_SKEW)
REGRESSION = "悪化"


class InputError(ValueError):
    pass


def read_jsonl(path):
    rows = {}
    try:
        lines = path.read_text(encoding="utf-8").split("\n")
        for number, line in enumerate(lines, 1):
            if not line.strip():
                continue
            row = json.loads(line, object_pairs_hook=QUALITY.unique_object,
                             parse_constant=QUALITY.reject_constant)
            if not isinstance(row, dict) or not isinstance(row.get("id"), str):
                raise InputError(f"{path}:{number}: not an object with an id")
            if row["id"] in rows:
                raise InputError(f"{path}:{number}: duplicate id: {row['id']}")
            rows[row["id"]] = row
    except InputError:
        raise
    except (OSError, UnicodeError, ValueError) as error:
        raise InputError(f"{path}: {error}") from error
    return rows


def dataset_sha256(path):
    """The eval_dataset_sha256 of spec section 14.1."""
    absolute = path.resolve()
    for root in absolute.parents:
        if root.name == "data" and root.parent.name == "bench":
            prefix = absolute.relative_to(root).as_posix().encode("utf-8") + b"\0"
            content = absolute.read_bytes().replace(b"\r\n", b"\n")
            return hashlib.sha256(prefix + content).hexdigest()
    raise InputError(f"{path}: evaluation data must be located under bench/data")


def is_typo(case):
    return "input" not in case


def answer(case):
    return case["expected_surface" if is_typo(case) else "expected"]


def reading(case):
    return case["observed_reading" if is_typo(case) else "input"]


def is_clean(case):
    """A typo case without a typo_type, which azookey_bench leaves out of top1 and CER."""
    return is_typo(case) and case.get("typo_type") is None


def accepted(case):
    # azookey_bench does not read acceptable for the typo cases.
    return {answer(case)} if is_typo(case) else {answer(case), *case.get("acceptable", ())}


def is_symbol(char):
    category = unicodedata.category(char)
    if category.startswith("S"):
        return True
    return category.startswith("P") and category not in ("Ps", "Pe") and char not in "、。，．・"


def subgroups(case):
    surface = answer(case)
    found = []
    if any("0" <= c <= "9" or "０" <= c <= "９" for c in surface):
        found.append("digit")
    if any("A" <= c <= "Z" or "a" <= c <= "z" or "Ａ" <= c <= "Ｚ" or "ａ" <= c <= "ｚ"
           for c in surface):
        found.append("latin")
    if any(is_symbol(c) for c in surface):
        found.append("symbol")
    if len(reading(case)) >= LONG_READING:
        found.append("long")
    if any("ァ" <= c <= "ヺ" for c in surface):
        found.append("katakana")
    return found


def contrast_sets(cases):
    """Cases with the same input and two or more different answers (spec section 16.3)."""
    keyed = {}
    for case_id, case in cases.items():
        key = case.get("raw_keys") if is_typo(case) else case["input"]
        if key:
            keyed.setdefault((is_typo(case), key), []).append(case_id)
    return [ids for ids in keyed.values() if len({answer(cases[i]) for i in ids}) > 1]


def upper_bound(size):
    """One-sided 95% upper bound of a rate that was observed zero times in size cases."""
    return 1.0 - 0.05 ** (1.0 / size)


def config_value(config, key):
    return config.get(key, QUALITY.COMPATIBLE_KEY_DEFAULTS.get(key))


def check_compatible(before, after, changed, dataset):
    if before.get("version") != after.get("version") or before.get("version") is None:
        raise InputError(f"{dataset}: version differs or is missing")
    for key in QUALITY.COMPATIBLE_KEYS:
        old, new = config_value(before["config"], key), config_value(after["config"], key)
        if old is None or new is None:
            raise InputError(f"{dataset}: compatibility key is missing: {key}")
        if key not in changed and not QUALITY.compatible_value(new, old):
            raise InputError(f"{dataset}: compatibility key differs: {key} "
                             f"(name it with --changed-key if it is the change under comparison)")
    if bool(before["config"]["model_sha256"]) != bool(after["config"]["model_sha256"]):
        raise InputError(f"{dataset}: with and without a model belong to separate tables")


def load_cases(dataset, category_filter):
    cases = read_jsonl(dataset)
    for case_id, case in cases.items():
        required = ("observed_reading", "expected_surface") if is_typo(case) else ("expected",)
        if not case.get("category") or any(key not in case for key in required):
            raise InputError(f"{dataset}: incomplete case: {case_id}")
    if category_filter != "all":
        cases = {i: c for i, c in cases.items() if category_filter in c["category"]}
    if not cases:
        raise InputError(f"{dataset}: no selected cases")
    return cases


def load_rows(path, cases):
    rows = read_jsonl(path)
    for case_id, row in rows.items():
        if case_id not in cases:
            raise InputError(f"{path}: case is not in the dataset: {case_id}")
        if (row.get("expected") != answer(cases[case_id]) or type(row.get("rank")) is not int
                or not isinstance(row.get("top1"), str)
                or not isinstance(row.get("candidates"), list)
                or type(row.get("cer")) not in (int, float)
                or is_typo(cases[case_id]) and type(row.get("typo_corrected")) is not bool):
            raise InputError(f"{path}: row does not match the dataset: {case_id}")
    return rows


def check_summary(result, rows, cases, path):
    """Reject a per-case file that is not from the same evaluation as its --output file."""
    # With missing rows the summary cannot be recomputed.
    if len(rows) != len(cases):
        return
    summary = result.get("summary") if isinstance(result.get("summary"), dict) else {}
    counted = [i for i, case in cases.items() if not is_clean(case)]
    clean = [i for i, case in cases.items() if is_clean(case)]
    expected = {}
    if counted:
        expected["top1_accuracy"] = sum(rows[i]["rank"] == 1 for i in counted) / len(counted)
        length = sum(len(answer(cases[i])) for i in counted)
        if length:
            expected["cer"] = sum(
                round(rows[i]["cer"] * len(answer(cases[i]))) for i in counted) / length
    if clean:
        expected["typo_false_positive_rate"] = (
            sum(rows[i]["typo_corrected"] for i in clean) / len(clean))
    for key, value in expected.items():
        found = summary.get(key)
        if type(found) not in (int, float):
            raise InputError(f"{path}: the result has no summary.{key}")
        if not math.isclose(value, found, abs_tol=1e-9):
            raise InputError(f"{path}: the per-case rows do not match the result ({key})")


def compare_run(before_path, before_rows, after_path, after_rows, dataset, changed, repro_ids):
    try:
        before, after = QUALITY.read_result(before_path), QUALITY.read_result(after_path)
        if not all(isinstance(r, dict) and isinstance(r.get("config"), dict)
                   for r in (before, after)):
            raise InputError(f"{dataset}: a result has no config")
    except (OSError, UnicodeError, ValueError) as error:
        raise InputError(f"{dataset}: {error}") from error
    check_compatible(before, after, changed, dataset)
    try:
        digest = dataset_sha256(dataset)
    except OSError as error:
        raise InputError(f"{dataset}: {error}") from error
    if before["config"]["eval_dataset_sha256"] != digest:
        raise InputError(f"{dataset}: the results were not taken from this dataset (sha256)")
    cases = load_cases(dataset, before["config"]["category_filter"])
    old_rows, new_rows = load_rows(before_rows, cases), load_rows(after_rows, cases)

    check_summary(before, old_rows, cases, before_rows)
    check_summary(after, new_rows, cases, after_rows)

    records = {}
    for case_id, case in cases.items():
        old, new = old_rows.get(case_id), new_rows.get(case_id)
        record = {"id": case_id, "main": case["category"][0], "sub": subgroups(case),
                  "typo": is_typo(case), "length": len(answer(case)), "old": old, "new": new,
                  "paired": old is not None and new is not None, "kinds": [],
                  "unsettled": False}
        if record["paired"]:
            # rank is 1 exactly when top1 is in the accepted set (spec section 8.1).
            record["before"], record["after"] = old["rank"] == 1, new["rank"] == 1
            if record["before"] and not record["after"]:
                if record["main"] == "typo_clean":
                    record["kinds"].append(NEW_OVERCORRECTION)
                if case_id in repro_ids:
                    record["kinds"].append(REPRO_REGRESSION)
        records[case_id] = record

    for ids in contrast_sets(cases):
        members = [records[i] for i in ids]
        # Without the partner's rows the set cannot be told apart from a skew.
        if not all(m["paired"] for m in members):
            for member in members:
                member["unsettled"] = member["paired"]
            continue
        if not all(m["before"] for m in members):
            continue
        for member in members:
            if not member["after"] and any(
                    member["new"]["top1"] in accepted(cases[other])
                    for other in ids if other != member["id"]):
                member["kinds"].append(PAIR_SKEW)

    return records, {"dataset": dataset.name, "eval_dataset_sha256": digest,
                     "before_commit": before["config"].get("build_id"),
                     "after_commit": after["config"].get("build_id"),
                     "model": bool(after["config"]["model_sha256"]),
                     "keys": {k: config_value(after["config"], k) for k in QUALITY.COMPATIBLE_KEYS},
                     "changed": {k: [config_value(before["config"], k),
                                     config_value(after["config"], k)] for k in changed},
                     "version": after["version"]}


def cer(records, side):
    """Micro average over the plain conversion cases (spec sections 6.1.2 and 16.4)."""
    plain = [r for r in records if not r["typo"]]
    length = sum(r["length"] for r in plain)
    if not length:
        return None
    return sum(round(r[side]["cer"] * r["length"]) for r in plain) / length


def summarize(name, records):
    size = len(records)
    paired = [r for r in records if r["paired"]]
    counts = {"both_correct": 0, "improved": 0, "regressed": 0, "both_wrong": 0}
    for record in paired:
        key = {(True, True): "both_correct", (False, True): "improved",
               (True, False): "regressed", (False, False): "both_wrong"}
        counts[key[record["before"], record["after"]]] += 1
    pending = size - len(paired)
    accidents = {kind: sum(kind in r["kinds"] for r in records) for kind in ACCIDENTS}
    net_loss = counts["regressed"] - counts["improved"]
    rules = []
    if any(accidents.values()):
        rules.append(1)
    # A missing row can turn out to be an improvement, so only an accident is final.
    if net_loss >= 2 and not pending:
        rules.append(2)
    group = {"group": name, "n": size, "pending": pending,
             "unsettled": sum(r["unsettled"] for r in records), **counts,
             "net": counts["improved"] - counts["regressed"], "accidents": accidents,
             "upper_bound": upper_bound(size), "rules": rules,
             "undecidable": size < MIN_GROUP_SIZE,
             "empty_candidates_before": sum(not r["old"]["candidates"] for r in paired),
             "empty_candidates_after": sum(not r["new"]["candidates"] for r in paired),
             "before_top1": None, "after_top1": None, "before_cer": None, "after_cer": None}
    # A rate over the paired cases alone would not be the rate of the group.
    if not pending:
        group["before_top1"] = (counts["both_correct"] + counts["regressed"]) / size
        group["after_top1"] = (counts["both_correct"] + counts["improved"]) / size
        group["before_cer"], group["after_cer"] = cer(records, "old"), cer(records, "new")
    return group


def compare(runs, changed=(), repro_ids=()):
    """runs: (before_result, before_per_case, after_result, after_per_case, dataset) paths."""
    for key in changed:
        if key not in QUALITY.COMPATIBLE_KEYS or key in FIXED_KEYS:
            raise InputError(f"not a key that may differ: {key}")
    repro_ids = set(repro_ids)
    records, metadata = {}, []
    for run in runs:
        found, info = compare_run(*(Path(p) for p in run), changed, repro_ids)
        duplicated = records.keys() & found.keys()
        if duplicated:
            raise InputError(f"id appears in two datasets: {sorted(duplicated)[0]}")
        records.update(found)
        metadata.append(info)
    # Otherwise a run with the sides swapped counts its regressions as improvements.
    for key in changed:
        old, new = metadata[0]["changed"][key]
        if not all(QUALITY.compatible_value(info["changed"][key][0], old)
                   and QUALITY.compatible_value(info["changed"][key][1], new)
                   for info in metadata):
            raise InputError(f"runs differ in the before and after of {key}")
        if QUALITY.compatible_value(new, old):
            raise InputError(f"the key named with --changed-key did not change: {key}")
    if len({(info["model"], info["keys"]["model_sha256"]) for info in metadata}) != 1:
        raise InputError("runs with different models belong to separate tables")
    for side in ("before_commit", "after_commit"):
        if len({info[side] for info in metadata}) != 1:
            raise InputError(f"runs differ in {side}")
    unknown = repro_ids - records.keys()
    if unknown:
        raise InputError(f"unknown reproduction id: {sorted(unknown)[0]}")

    ordered = list(records.values())
    names = sorted({r["main"] for r in ordered})
    groups = [summarize(n, [r for r in ordered if r["main"] == n]) for n in names]
    for name in SUBGROUPS:
        members = [r for r in ordered if name in r["sub"]]
        if members:
            groups.append(summarize(name, members))

    losing = {g["group"] for g in groups if g["regressed"] - g["improved"] >= 1}
    listed = []
    for record in ordered:
        kinds = list(record["kinds"])
        member_of = [record["main"], *record["sub"]]
        if (record["paired"] and record["before"] and not record["after"]
                and not kinds and losing.intersection(member_of)):
            kinds = [REGRESSION]
        if kinds:
            listed.append({"id": record["id"], "groups": member_of, "kinds": kinds,
                           "before_top1": record["old"]["top1"],
                           "after_top1": record["new"]["top1"]})
    pending = [r["id"] for r in ordered if not r["paired"]]
    clean = [r for r in ordered if r["main"] == "typo_clean"]
    overcorrected = [r for r in clean if NEW_OVERCORRECTION in r["kinds"]]
    return {"configuration": "モデルあり" if metadata[0]["model"] else "モデルなし",
            "runs": metadata, "repro_ids": sorted(repro_ids), "groups": groups,
            "cases": listed, "pending_ids": pending,
            "new_overcorrection": {
                "count": len(overcorrected), "denominator": len(clean),
                "typo_corrected": sum(bool(r["new"].get("typo_corrected"))
                                      for r in overcorrected)},
            "rules": sorted({rule for g in groups for rule in g["rules"]})}


def cell(value):
    return str(value).replace("\\", "\\\\").replace("|", "\\|").replace("\n", " ").replace("\r", " ")


def percent(value):
    return "—" if value is None else f"{value * 100:.1f}"


def accident_cell(group):
    found = [f"{kind} {count}" for kind, count in group["accidents"].items() if count]
    if found:
        return "、".join(found)
    if group["pending"] or group["unsettled"]:
        return "0（未確定）"
    return f"0（上限 {group['upper_bound'] * 100:.2f}%）"


def verdict_cell(group):
    text = "、".join(f"規則 {rule}" for rule in group["rules"])
    notes = []
    if group["pending"]:
        notes.append(f"保留（対にできない {group['pending']} 件）")
    elif group["unsettled"]:
        notes.append(f"保留（対例の相手が対にできない {group['unsettled']} 件）")
    elif not text:
        text = "規則に当たらない"
    if group["undecidable"]:
        notes.append(f"判定不能（{MIN_GROUP_SIZE} 件未満）")
    return "。".join(([text] if text else []) + notes)


def markdown(report):
    lines = ["## 変換品質の比較（軸 1）", ""]
    for run in report["runs"]:
        keys = ", ".join(f"{k}={v}" for k, v in run["keys"].items())
        changed = ", ".join(f"{k}: {a} → {b}" for k, (a, b) in run["changed"].items()) or "なし"
        lines += [f"- `{run['dataset']}`: 前 `{run['before_commit']}`、後 `{run['after_commit']}`、"
                  f"違ってよいキー: {changed}",
                  f"  - 互換キー（後）: version={run['version']}, {keys}"]
    repro = "、".join(f"`{i}`" for i in report["repro_ids"]) or "なし"
    lines += [f"- 再現例: {repro}",
              "- 軸 2（操作試験の SHA-256、方針の版、表 2、表 3）: この道具の対象外", ""]
    if report["pending_ids"]:
        lines += [f"**判定は保留**: 前か後の per-case に行が無いケースが "
                  f"{len(report['pending_ids'])} 件（"
                  + "、".join(f"`{i}`" for i in report["pending_ids"]) + "）", ""]
    if report["rules"]:
        lines += ["**自動では採らない**: " +
                  "、".join(f"規則 {r}" for r in report["rules"]) + " に当たる", ""]
    elif not report["pending_ids"]:
        lines += ["規則 1・規則 2 に当たらない（軸 1）", ""]
    lines += ["| 構成 | 群 | 件数 | 前 top1 (%) | 後 top1 (%) | 差 (pp) | 両方正解 | 改善 | 悪化 "
              "| 両方不正解 | 純増 | 前 CER | 後 CER | 事故 | 判定 |",
              "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---|"]
    for g in report["groups"]:
        delta = ("—" if g["before_top1"] is None
                 else f"{(g['after_top1'] - g['before_top1']) * 100:+.1f}")
        cers = ["—" if g[k] is None else f"{g[k]:.3f}" for k in ("before_cer", "after_cer")]
        values = [report["configuration"], f"`{g['group']}`", g["n"], percent(g["before_top1"]),
                  percent(g["after_top1"]), delta, g["both_correct"], g["improved"],
                  g["regressed"], g["both_wrong"], f"{g['net']:+d}" if g["net"] else 0, *cers,
                  accident_cell(g), verdict_cell(g)]
        lines.append("| " + " | ".join(str(v) for v in values) + " |")
    over = report["new_overcorrection"]
    lines.append("")
    if over["denominator"]:
        lines.append(f"- 新規の誤補正: {over['count']} / {over['denominator']} 件"
                     f"（うち後の top1 が補正の候補 {over['typo_corrected']} 件）")
    empty = [f"`{g['group']}` {g['empty_candidates_before']}→{g['empty_candidates_after']}"
             for g in report["groups"]
             if g["empty_candidates_before"] or g["empty_candidates_after"]]
    lines.append("- 候補 0 件（前→後）: " + ("、".join(empty) or "なし"))
    lines.append("")
    if report["cases"]:
        lines += ["| id | 群 | 区分 | 前 top1 | 後 top1 |", "|---|---|---|---|---|"]
        lines += ["| " + " | ".join(cell(v) for v in (
            c["id"], ", ".join(c["groups"]), "、".join(c["kinds"]),
            c["before_top1"], c["after_top1"])) + " |" for c in report["cases"]]
    else:
        lines.append("一覧に載せるケースは無い。")
    return "\n".join(lines) + "\n"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, fromfile_prefix_chars="@")
    parser.add_argument("--run", nargs=5, action="append", required=True, type=Path,
                        metavar=("BEFORE", "BEFORE_PER_CASE", "AFTER", "AFTER_PER_CASE",
                                 "DATASET"))
    parser.add_argument("--changed-key", action="append", default=[],
                        help="compatibility key that is the change under comparison")
    parser.add_argument("--repro-id", action="append", default=[],
                        help="id of a reproduction case, fixed before the evaluation")
    parser.add_argument("--markdown", type=Path, help="default: standard output")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args(argv)
    try:
        report = compare(args.run, args.changed_key, args.repro_id)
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
