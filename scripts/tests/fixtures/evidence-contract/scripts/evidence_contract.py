#!/usr/bin/env python3
"""Check device verification evidence and derive the shareable form.

The contract (field meanings, status words, version rules) is
docs/evidence-contract.md; the shape is schemas/evidence/v<N>.schema.json. This
script enforces both with the standard library only.

  check FILE...            validate shareable evidence
  share LOCAL OUT          drop the `local` parts, validate, write OUT (never overwrites)
  comparable A B           tell whether two runs were taken under the same conditions

Findings name a rule and a position. They never print a value, an unknown key,
or a file path, because the input may hold exactly what must not leave the machine.

Exit status: 0 ok, 1 findings (nothing is written), 2 usage or unreadable input.
"""

from __future__ import annotations

import argparse
from datetime import datetime
import getpass
import json
from pathlib import Path
import re
import socket
import sys
import unicodedata


SCHEMA_DIR = Path(__file__).resolve().parents[1] / "schemas" / "evidence"
SUPPORTED_VERSIONS = (1,)
UNEXECUTED = {"not_run", "blocked"}
REASON_OPTIONAL = {"pass", "recorded"}
# Keywords the validator below implements. An unknown one is an error: silently
# skipping it would turn a tightened schema into a no-op.
KEYWORDS = {
    "$schema", "$defs", "$ref", "title", "description", "type", "const", "enum", "pattern",
    "minimum", "maximum", "minItems", "maxItems", "items", "required", "properties",
    "propertyNames", "additionalProperties", "maxProperties",
}
# A safety net for well-known credential prefixes that would fit an id pattern.
SECRET = re.compile(
    r"(?<![A-Za-z0-9])(gh[opsur]_|github_pat_|glpat-|lin_api_|lin_oauth_|sk-[A-Za-z0-9]"
    r"|sk_live_|xox[abprs]-|AKIA|ASIA|AIza|eyJ|hf_[A-Za-z0-9]{16})"
)
# "Not known" must be null, because two equal words would read as the same condition.
UNKNOWN_WORDS = {
    "na", "notavailable", "notknown", "null", "tbd", "unavailable", "undefined", "unspecified",
}

Finding = tuple[str, str]  # (rule, position)


class InputError(Exception):
    """The input cannot be read as evidence. The message is fixed text."""


def _is_type(value: object, name: str) -> bool:
    if name == "null":
        return value is None
    if name == "boolean":
        return isinstance(value, bool)
    if name == "integer":
        return isinstance(value, int) and not isinstance(value, bool)
    if name == "number":
        return isinstance(value, (int, float)) and not isinstance(value, bool)
    return isinstance(value, {"string": str, "array": list, "object": dict}[name])


class Validator:
    """The subset of JSON Schema 2020-12 that the evidence schemas use."""

    def __init__(self, schema: dict) -> None:
        self.root = schema
        self.findings: list[Finding] = []
        self.free: list[tuple[str, object]] = []  # values not limited to a closed set

    def run(self, value: object) -> None:
        self._visit(value, self.root, "")

    def _add(self, rule: str, at: str) -> None:
        self.findings.append((rule, at or "/"))

    def _visit(self, value: object, schema: dict, at: str) -> None:
        if "$ref" in schema:
            schema = self.root["$defs"][schema["$ref"].removeprefix("#/$defs/")]
        if schema.keys() - KEYWORDS:
            raise ValueError("schema uses a keyword this validator does not implement")
        if "const" in schema or "enum" in schema:
            allowed = schema["enum"] if "enum" in schema else [schema["const"]]
            if not any(type(value) is type(item) and value == item for item in allowed):
                self._add("enum", at)
            return
        types = schema["type"] if isinstance(schema["type"], list) else [schema["type"]]
        if not any(_is_type(value, name) for name in types):
            self._add("type", at)
            return
        if isinstance(value, dict):
            self._object(value, schema, at)
        elif isinstance(value, list):
            if not schema.get("minItems", 0) <= len(value) <= schema["maxItems"]:
                self._add("size", at)
            for index, item in enumerate(value):
                self._visit(item, schema["items"], f"{at}/{index}")
        elif isinstance(value, str):
            # fullmatch: `$` alone would accept a trailing newline. Every pattern
            # bounds the length, so only a short value reaches the later checks;
            # the deny list costs about the cube of the word count.
            if re.fullmatch(schema["pattern"], value) is None:
                self._add("pattern", at)
            else:
                self.free.append((at, value))
        elif _is_type(value, "number"):
            # Out of range (including infinity) is refused here, so only values
            # that are safe to convert reach the later checks.
            if schema["minimum"] <= value <= schema["maximum"]:
                self.free.append((at, value))
            else:
                self._add("range", at)

    def _object(self, value: dict, schema: dict, at: str) -> None:
        known = schema.get("properties", {})
        for key in schema.get("required", []):
            if key not in value:
                self._add("missing", f"{at}/{key}")
        if len(value) > schema.get("maxProperties", len(value)):
            self._add("size", at)
        for key, item in value.items():
            if key in known:
                self._visit(item, known[key], f"{at}/{key}")
            elif schema["additionalProperties"] is False:
                self._add("unknown_key", f"{at}/<unknown>")
            else:
                self._visit(key, schema["propertyNames"], f"{at}/<key>")
                self._visit(item, schema["additionalProperties"], f"{at}/<entry>")


def load_schema(version: int) -> dict:
    return json.loads((SCHEMA_DIR / f"v{version}.schema.json").read_text(encoding="utf-8"))


def _reject_constant(_: str) -> None:
    raise ValueError


def _unique(pairs: list[tuple[str, object]]) -> dict:
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError
    return result


def load(path: Path) -> dict:
    """Read one JSON object. Duplicate keys and NaN / Infinity are refused."""
    try:
        document = json.loads(
            path.read_text(encoding="utf-8"),
            object_pairs_hook=_unique,
            parse_constant=_reject_constant,
        )
    except (OSError, ValueError, RecursionError):
        raise InputError("input is not readable JSON") from None
    if not isinstance(document, dict):
        raise InputError("input is not a JSON object")
    return document


def _met(value: object, expected: dict) -> bool:
    target = expected["value"]
    if value is None or isinstance(value, bool) != isinstance(target, bool):
        return False
    return {"eq": value == target, "le": value <= target, "ge": value >= target}[expected["op"]]


def _parse_time(text: str) -> datetime:
    return datetime.strptime(text, "%Y-%m-%dT%H:%M:%SZ" if "T" in text else "%Y-%m-%d")


def _run_rules(doc: dict) -> list[Finding]:
    found: list[Finding] = []
    source, gate = doc["source"], doc["human_gate"]
    if source["commit"] is None and source["version"] is None:
        found.append(("source_unidentified", "/source"))
    if (gate["status"] == "pending") != bool(gate["gates"]):
        found.append(("gate_ids_mismatch", "/human_gate"))
    if doc["environment"]["class"] == "gate_candidate" and gate["status"] != "pending":
        found.append(("gate_must_be_pending", "/human_gate/status"))

    start, end = doc["started_at"], doc["ended_at"]
    if start is None and end is None:
        found.append(("time_missing", "/started_at"))
    try:
        for text in (start, end):
            if text is not None:
                _parse_time(text)
        # A date has no time of day, so mixed precision is ordered by date only.
        if start and end and end[: len(start)] < start[: len(end)]:
            found.append(("time_order", "/ended_at"))
    except ValueError:
        found.append(("time_invalid", "/started_at"))
    return found


def _case_rules(doc: dict) -> list[Finding]:
    found: list[Finding] = []
    evidence_ids = [item["id"] for item in doc["evidence"]]
    if len(set(evidence_ids)) != len(evidence_ids):
        found.append(("duplicate_id", "/evidence"))
    case_ids = [case["id"] for case in doc["cases"]]
    if len(set(case_ids)) != len(case_ids):
        found.append(("duplicate_id", "/cases"))

    for index, case in enumerate(doc["cases"]):
        at, status, observations = f"/cases/{index}", case["status"], case["observations"]
        expected = [item for item in observations if item["expected"] is not None]
        if case["reason"] is None and status not in REASON_OPTIONAL:
            found.append(("reason_missing", f"{at}/reason"))
        if status in UNEXECUTED and (observations or case["attempts"]):
            found.append(("unexecuted_has_result", at))
        if status not in UNEXECUTED and case["attempts"] == 0:
            found.append(("executed_without_attempt", f"{at}/attempts"))
        if status == "pass" and not all(_met(i["value"], i["expected"]) for i in expected):
            found.append(("pass_contradicts_expected", at))
        if status == "recorded" and (expected or not observations):
            found.append(("recorded_needs_plain_observation", at))
        if not set(case["evidence"]) <= set(evidence_ids):
            found.append(("unknown_evidence", f"{at}/evidence"))
    return found


def _chunks(text: str) -> list[str]:
    return re.findall(r"[^\W_]+", unicodedata.normalize("NFKC", text).casefold())


def _is_digits(text: str) -> bool:
    return re.fullmatch(r"[0-9]+", text) is not None


def _spellings(chunks: list[str]) -> set[str]:
    """Keys under which one identifier is looked up, however its parts are joined.

    With a letter in it, separators are ignored (AB-01, ab_01, ab01). Without one
    they stay, or every date would match a run of digits.
    """
    joined = "".join(chunks)
    if not _is_digits(joined):
        return {joined}
    keys = {"-".join(chunks)}
    if len(chunks) == 1 and _significant(joined):
        keys.add(joined.lstrip("0"))
    return keys


def _significant(digits: str) -> bool:
    # One or two digits (a day, a month, a serial) say nothing about an
    # identifier, and matching them would refuse ordinary counts.
    return len(digits.lstrip("0")) >= 3


class DenyList:
    def __init__(self, terms: list[str]) -> None:
        self.keys: set[str] = set()
        self.numbers: set[str] = set()
        for term in terms:
            chunks = _chunks(term)
            if not chunks:
                raise InputError("deny list has an entry without letters or digits")
            self.keys |= _spellings(chunks)
            joined = "".join(chunks)
            if _is_digits(joined) and _significant(joined):
                self.numbers.add(joined.lstrip("0"))

    def matches(self, value: object) -> bool:
        if isinstance(value, str):
            chunks = _chunks(value)
            return any(
                _spellings(chunks[start:end]) & self.keys
                for start in range(len(chunks))
                for end in range(start + 1, len(chunks) + 1)
            )
        # An all-digit identifier turned into a number: sign, leading zeros, and
        # a fraction do not hide it.
        return str(abs(int(value))) in self.numbers


def _is_unknown_word(value: str) -> bool:
    chunks = _chunks(value)
    return "unknown" in chunks or "".join(chunks) in UNKNOWN_WORDS


def _stated_unknown(doc: dict) -> list[Finding]:
    environment = doc["environment"]
    places = [("/environment/machine_ref", environment["machine_ref"])]
    for group in ("tools", "conditions"):
        places += [(f"/environment/{group}/<entry>", v) for v in environment[group].values()]
    return [
        ("unknown_must_be_null", at)
        for at, value in places
        if isinstance(value, str) and _is_unknown_word(value)
    ]


def check(doc: dict, deny: list[str] | None = None) -> list[Finding]:
    """Findings for one shareable document; an empty list means it may be shared."""
    version = doc.get("schema_version")
    if type(version) is not int or version not in SUPPORTED_VERSIONS:
        return [("unsupported_version", "/schema_version")]
    validator = Validator(load_schema(version))
    validator.run(doc)
    found = list(validator.findings)
    denied = DenyList(deny or [])
    for at, value in validator.free:
        # A time is checked to be a real one; a list with a date folder would
        # otherwise refuse every document of that day.
        if at not in ("/started_at", "/ended_at") and denied.matches(value):
            found.append(("denied_value", at))
        if isinstance(value, str) and SECRET.search(value):
            found.append(("secret_like", at))
    if not validator.findings:
        found += _run_rules(doc) + _case_rules(doc) + _stated_unknown(doc)
    return found


def to_shareable(local: dict) -> dict:
    """Drop `local` from the three places it may appear. Anything else unknown, and
    a `local` that is not an object, is left in, so that check() refuses it instead
    of losing it silently."""

    def without(item: object) -> object:
        if isinstance(item, dict) and isinstance(item.get("local"), dict):
            return {key: value for key, value in item.items() if key != "local"}
        return item

    shared = without(local)
    assert isinstance(shared, dict)
    for key in ("cases", "evidence"):
        if isinstance(shared.get(key), list):
            shared[key] = [without(item) for item in shared[key]]
    return shared


def differences(a: dict, b: dict) -> list[str]:
    """Condition names that stop two runs from being compared.

    Null means "not known", so it never counts as equal, even to another null.
    """
    names = [] if a["repo"] == b["repo"] else ["repo"]
    env_a, env_b = a["environment"], b["environment"]
    for key in ("class", "host", "machine_ref", "os"):
        if env_a[key] is None or env_a[key] != env_b[key]:
            names.append(f"environment.{key}")
    for group in ("tools", "conditions"):
        for key in sorted(env_a[group].keys() | env_b[group].keys()):
            value, other = env_a[group].get(key), env_b[group].get(key)
            same_kind = isinstance(value, bool) == isinstance(other, bool)
            if value is None or not same_kind or value != other:
                names.append(f"environment.{group}.{key}")
    return names


class Parser(argparse.ArgumentParser):
    def error(self, message: str) -> None:  # type: ignore[override]
        # argparse would echo the offending argument, which may be a path.
        self.exit(2, "error: invalid arguments; see --help\n")


def _deny_terms(paths: list[Path]) -> list[str]:
    terms: list[str] = []
    for path in paths:
        try:
            # utf-8-sig: a BOM would otherwise become part of the first entry.
            lines = path.read_text(encoding="utf-8-sig").splitlines()
        except (OSError, ValueError):
            raise InputError("deny file is not readable") from None
        found = [line.strip() for line in lines if line.strip()]
        if not found:
            raise InputError("deny file is empty")
        terms += found
    return terms


def _machine_terms() -> list[str]:
    try:
        host = socket.gethostname()
        names = [host, host.split(".")[0], getpass.getuser()]
    except (OSError, KeyError, ImportError):
        raise InputError("host or user name is not available") from None
    return [name for name in names if len(name) >= 3]


def _report(findings: list[Finding]) -> int:
    for rule, at in findings:
        print(f"{rule} {at}")
    return 1 if findings else 0


def _write_new(path: Path, data: bytes) -> None:
    """Create `path`. An existing file is untouched; a partial one is removed."""
    try:
        stream = path.open("xb")
    except OSError:
        raise InputError("output already exists or cannot be created") from None
    try:
        with stream:
            stream.write(data)
    except BaseException as error:
        try:
            path.unlink()
        except OSError:
            raise InputError("output is incomplete and could not be removed") from None
        if isinstance(error, OSError):
            raise InputError("output cannot be written") from None
        raise


def run(args: argparse.Namespace) -> int:
    deny = _deny_terms(args.deny_file)
    if not deny:
        print("note: no deny list; identifiers that fit a pattern are not detected")
    if args.command == "comparable":
        a, b = load(args.a), load(args.b)
        if check(a, deny) or check(b, deny):
            raise InputError("both inputs must pass `check` first")
        names = differences(a, b)
        print("\n".join(f"differs {name}" for name in names) or "comparable")
        return 1 if names else 0

    if args.command == "check":
        status = 0
        for number, path in enumerate(args.files, 1):
            findings = check(load(path), deny)
            print(f"file {number}: {'refused' if findings else 'ok'}")
            status |= _report(findings)
        return status

    shared = to_shareable(load(args.local))
    if _report(check(shared, deny + _machine_terms())):
        return 1
    text = json.dumps(shared, ensure_ascii=False, indent=2) + "\n"
    _write_new(args.out, text.encode("utf-8"))
    print("ok")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = Parser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    commands = parser.add_subparsers(dest="command", required=True)
    command = commands.add_parser("check")
    command.add_argument("files", nargs="+", type=Path)
    command = commands.add_parser("share")
    command.add_argument("local", type=Path)
    command.add_argument("out", type=Path)
    command = commands.add_parser("comparable")
    command.add_argument("a", type=Path)
    command.add_argument("b", type=Path)
    for command in commands.choices.values():
        command.add_argument(
            "--deny-file", type=Path, action="append", default=[],
            help="local file of identifiers that must not appear, one per line; repeatable",
        )
    try:
        return run(parser.parse_args(argv))
    except InputError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    except Exception:  # the message or traceback could quote the input
        print("error: unexpected failure; nothing is confirmed", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
