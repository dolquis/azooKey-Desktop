#!/usr/bin/env python3
"""PostToolUse hook: run the docs governance checkers after a document edit.

docs-lint and the AGENTS.md budget checker are CI gates, so a regression found
at PR time costs a round trip. This hook runs the same checkers right after
Claude Code writes a Markdown file, so the finding lands next to the edit that
caused it.

It runs *ahead of* the CI gate, not instead of it. CI stays the canonical gate
for both clients. Codex PostToolUse uses the adapter under .codex/hooks/.

Never blocks: the edit has already been applied when a PostToolUse hook runs, and
every failure path here exits 0. Findings reach Claude through the documented
hookSpecificOutput.additionalContext field rather than a non-zero status, so a
checker that is absent, broken or slow degrades to silence instead of noise.

Written in Python, not shell: python3 is already required to run the checkers,
and emitting the JSON contract correctly matters more than matching the shell
hooks next to it.

agent-ops is the origin. Each repo carries a copy distributed by
scripts/vendor-docs-governance.sh; a repo-side edit is a silent fork, which
`scripts/vendor-docs-governance.sh --check` reports.
"""

import json
import os
import re
import subprocess
import sys

# docs-lint reads the whole repo in well under a second, so the match below only
# decides *whether* to run, not what to inspect. That is why it stays a blunt
# "any Markdown file" test instead of trying to reproduce docs-lint's prose
# roots, which .docs-lint.toml can redefine per repo. Over-triggering costs half
# a second; under-triggering silently drops the check this hook exists for.
WATCHED_SUFFIXES = (".md",)
WATCHED_NAMES = (".docs-lint.toml",)

LINT = "scripts/docs-lint.py"
BUDGET = "scripts/check_agent_instruction_size.py"
BASELINE = ".docs-lint-baseline.json"
# The worst case must stay shorter than the hook's own timeout in settings.json (60 s).
# The outer timer starts when the hook launches and the inner ones only when each
# subprocess does, so an equal sum lets the outer kill the hook before TimeoutExpired
# can be caught and exited 0. Up to three subprocesses run in sequence: the git
# baseline lookup and the two checkers, so the worst case is 5 + 20 + 20 = 45 s.
# docs-lint reads a whole repo in well under a second; 20 s is already generous.
# The Codex adapter's TIMEOUT_SECONDS must exceed this sum.
TIMEOUT_SECONDS = 20
GIT_TIMEOUT_SECONDS = 5
MAX_MESSAGE_CHARS = 2000
PREAMBLE = ("編集後の文書検査（.claude/hooks/post-edit-docs-lint.py）。"
            "この編集が原因なら今直す。無関係な既存の指摘なら直さず報告する。\n\n")
DETAILS = "\n\n詳細（先頭から）:\n"
TRUNCATED = "\n…（以降省略。全文は docs-lint を直接実行して確認する）"
SUMMARY = "要約:\n"
ENTRIES_OMITTED = "\n  …（ベースラインとの比較の明細ほか %d 件は省略）"
HEADERS_OMITTED = "\n…（要約の行ほか %d 行は省略）"
# Room kept after the summary lines and the baseline entries for the two omission
# lines, DETAILS and TRUNCATED, so that the whole message fits MAX_MESSAGE_CHARS.
SUMMARY_RESERVE = (len(ENTRIES_OMITTED % 99999) + len(HEADERS_OMITTED % 99999)
                   + len(DETAILS) + len(TRUNCATED))
# One summary line is cut to this length: a checker can print a single very long
# line (an exception message, for one). What the adapter reads sits at the start.
SUMMARY_LINE_CHARS = 200
# The lines a truncated message summarizes ahead of the details: the tier counts, the
# baseline headers, the budget result, checker warnings and execution errors. The
# Codex adapter reads its counts, and its EXECUTION_ERROR, from these same lines.
SUMMARY_LINE = re.compile(r"=== |instruction-size: |warning: |error:|"
                          r"Traceback \(most recent call last\):|[\w.]+(?:Error|Exception):")
# docs-lint --baseline fails on both: a count above the baseline (the increase) and a
# baseline left above the count (下げ忘れ). Their entries decide the CI verdict.
BASELINE_HEADERS = ("=== ベースラインからの増加", "=== ベースラインの下げ忘れ")


def edited_path(payload):
    for container, key in (("tool_input", "file_path"),
                           ("tool_use_result", "filePath"),
                           ("tool_response", "filePath")):
        value = (payload.get(container) or {})
        if isinstance(value, dict) and value.get(key):
            return str(value[key])
    return ""


def run(root, args):
    """Return (ok, output). A checker that cannot run counts as ok: this hook
    reports documents, not a broken toolchain."""
    # The output is read back as UTF-8, so ask the checkers for it: Windows Python 3.14
    # and older would otherwise write the pipe in the ANSI code page.
    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    try:
        done = subprocess.run([sys.executable] + args, cwd=root, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              timeout=TIMEOUT_SECONDS)
    except (OSError, subprocess.SubprocessError):
        return True, ""
    return done.returncode == 0, done.stdout.decode("utf-8", "replace")


def baseline_is_tracked(root):
    """True when the repo commits its baseline, which is what its CI reads.

    Presence on disk is not the test: a baseline someone wrote locally with
    --write-baseline can be .gitignore'd (Codex-Router does exactly that), and CI
    then runs the strict mode instead. Keying off the untracked file would make the
    hook disagree with CI in both directions -- reporting HEURISTIC growth CI does
    not gate on, and hiding a new DECISIVE finding that fits under a stale count.
    Anything that goes wrong here (no git, no repo, git missing) falls back to the
    strict mode, which is the stricter of the two.
    """
    try:
        done = subprocess.run(["git", "ls-files", "--error-unmatch", "--", BASELINE],
                              cwd=root, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, timeout=GIT_TIMEOUT_SECONDS)
    except (OSError, subprocess.SubprocessError):
        return False
    return done.returncode == 0


def summary_lines(text):
    """Return (headers, baseline entries) of the checker output.

    docs-lint prints the baseline comparison (the increase and the baseline left
    above the counts) after the whole report, so a plain cut drops the sections
    that decide the CI verdict. The entries are kept apart so that a long list
    cannot push the headers out.
    """
    headers, entries, in_baseline = [], [], False
    for line in text.splitlines():
        if SUMMARY_LINE.match(line):
            headers.append(line)
            in_baseline = line.startswith(BASELINE_HEADERS)
        elif in_baseline and line.startswith("  "):
            entries.append(line)
        else:
            in_baseline = False
    return headers, entries


def clip(line):
    """Cut one summary line to SUMMARY_LINE_CHARS."""
    if len(line) <= SUMMARY_LINE_CHARS:
        return line
    return line[:SUMMARY_LINE_CHARS - 1] + "…"


def summary_rank(line):
    """The order in which summary lines claim the room: the tier counts, the budget
    result, execution errors, then warnings."""
    if line.startswith("=== "):
        return 0
    if line.startswith("instruction-size: "):
        return 1
    return 3 if line.startswith("warning: ") else 2


def compose(notes):
    """Join the notes; past MAX_MESSAGE_CHARS, keep a summary and cut the rest.

    Each summary line is cut to SUMMARY_LINE_CHARS. The summary lines claim the room
    in the order of summary_rank and are shown in their output order. The baseline
    entries take the room left after them, and the details from the top take
    whatever room remains. Omitted lines are counted, and the whole message stays
    within MAX_MESSAGE_CHARS.
    """
    body = "\n\n".join(notes)
    message = PREAMBLE + body
    if len(message) <= MAX_MESSAGE_CHARS:
        return message
    headers, entries = summary_lines(body)
    headers = [clip(line) for line in headers]
    room = MAX_MESSAGE_CHARS - len(PREAMBLE) - len(SUMMARY) - SUMMARY_RESERVE
    kept = []
    for index in sorted(range(len(headers)), key=lambda i: summary_rank(headers[i])):
        if len(headers[index]) + 1 > room:
            break
        kept.append(index)
        room -= len(headers[index]) + 1
    lines = [headers[index] for index in sorted(kept)]
    shown = 0
    for entry in map(clip, entries):
        if len(entry) + 1 > room:
            break
        lines.append(entry)
        room -= len(entry) + 1
        shown += 1
    head = PREAMBLE + SUMMARY + "\n".join(lines)
    if shown < len(entries):
        head += ENTRIES_OMITTED % (len(entries) - shown)
    if len(kept) < len(headers):
        head += HEADERS_OMITTED % (len(headers) - len(kept))
    head += DETAILS
    room = max(MAX_MESSAGE_CHARS - len(head) - len(TRUNCATED), 0)
    return head + body[:room] + TRUNCATED


def main():
    # Every failure path exits 0 (see the module docstring), including an input this
    # hook did not expect, such as a non-string cwd.
    try:
        return check()
    except Exception:
        return 0


def check():
    # Claude Code talks UTF-8 over the pipes. Windows Python 3.14 and older default
    # them to the ANSI code page, which rejects or garbles Japanese names and text
    # (a rejected payload would end this hook silently below).
    for stream in (sys.stdin, sys.stdout):
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure:
            reconfigure(encoding="utf-8")
    try:
        payload = json.load(sys.stdin)
    except (ValueError, OSError):
        return 0
    if not isinstance(payload, dict):
        return 0

    path = edited_path(payload)
    if not path:
        return 0

    root = os.environ.get("CLAUDE_PROJECT_DIR") or payload.get("cwd") or os.getcwd()
    # On Windows the tool reports a native path while the hook may run under Git
    # Bash. Compare both sides with one separator so the containment test below
    # does not quietly reject every edit there.
    path = path.replace("\\", "/")
    root = os.path.abspath(root.replace("\\", "/"))
    if not os.path.isabs(path):
        path = os.path.join(root, path)
    path = os.path.abspath(path)

    # On Windows a path on another drive or UNC share has no relative form and relpath
    # raises. That is the "outside this repo" case, which this hook ignores, so it must
    # not surface as a hook failure.
    try:
        rel = os.path.relpath(path, root).replace(os.sep, "/")
    except ValueError:
        return 0
    if rel.startswith("../"):
        return 0
    if not (rel.endswith(WATCHED_SUFFIXES) or os.path.basename(rel) in WATCHED_NAMES):
        return 0
    if not os.path.exists(os.path.join(root, LINT)):
        return 0

    notes = []

    # A repo that commits its baseline gates on the increase and on a baseline left
    # above the counts, which is the same verdict its CI job reaches. Either one is
    # reported here without blocking, like any other finding. A repo without a committed one has nothing frozen,
    # so fall back to the DECISIVE tier only: HEURISTIC is over-detection by
    # construction, and a repo carrying a standing pile of it would see the same
    # irrelevant list after every Markdown edit. The origin's CI requires zero of
    # both tiers, so there the hook is the looser of the two by design.
    if baseline_is_tracked(root):
        lint_args = [LINT, "--baseline", BASELINE]
    else:
        lint_args = [LINT, "--strict", "decisive"]
    ok, out = run(root, lint_args)
    if not ok:
        notes.append("docs-lint が指摘を報告した（%s）:\n%s"
                     % (" ".join(lint_args[1:]), out.strip()))
    else:
        # A pass can still hide a degraded run: without tomllib (Python 3.10 and
        # older) docs-lint warns and checks with its defaults instead of the repo's
        # .docs-lint.toml. Its warnings go to stderr, which run() merges here.
        warnings = [line for line in out.splitlines() if line.startswith("warning: ")]
        if warnings:
            notes.append("docs-lint は通ったが、警告を出した:\n%s" % "\n".join(warnings))

    # The budget checker measures the root AGENTS.md only, so run it for that
    # file. Exit 0 covers both ok and the over-target warning; the warning is
    # worth surfacing here because CI only annotates it.
    if rel == "AGENTS.md" and os.path.exists(os.path.join(root, BUDGET)):
        ok, out = run(root, [BUDGET])
        if not ok or "status=ok" not in out:
            notes.append("AGENTS.md の予算検査:\n%s" % out.strip())

    if not notes:
        return 0

    json.dump({"hookSpecificOutput": {"hookEventName": "PostToolUse",
                                      "additionalContext": compose(notes)}}, sys.stdout,
              ensure_ascii=False)
    sys.stdout.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
