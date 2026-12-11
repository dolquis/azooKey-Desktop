#!/usr/bin/env python3
"""Advisory Codex adapter for the unmodified, vendored docs-lint hook.

Origin: dolquis/agent-ops. scripts/vendor-docs-governance.sh distributes this
file to product repos; do not edit it there (a repo-side edit is a silent fork).
Wiring stays repo-owned in .codex/hooks.json (matcher, commandWindows, timeout).
The configured timeout must exceed this adapter's internal budget:
TIMEOUT_SECONDS + 2 * GIT_TIMEOUT_SECONDS (50 + 5 + 5 = 60 s today). The wiring
runs before this file does: a command that cannot find the repository root or a
Python launcher never reaches the adapter, so no diagnostic comes from here.

Patch paths are relative to payload.cwd, not necessarily the repository root.
Shell/unified-exec hooks use the canonical name Bash; inspect dirty documents
after those calls without interpreting their command text. One vendored run
covers the repository, prioritizing AGENTS.md for its extra budget check.

Successful/irrelevant invocations are quiet. Adapter failures, including
unexpected exceptions, produce a short PostToolUse diagnostic without raw
stderr, payloads, or exception text, and still exit 0. Vendor reports are
reduced to counts and fixed labels, never forwarded verbatim. A report that also
carries an execution error keeps the counts and budget status it has and says
that part of the check did not run. The vendored hook still masks some internal checker failures
(a checker that times out or cannot start reads as a pass), so an empty response
is not proof of a passed check and must never populate a success cache.
"""

import json
import os
from pathlib import Path, PureWindowsPath
import re
import subprocess
import sys

VENDORED = Path(".claude/hooks/post-edit-docs-lint.py")
PATH_LINE = re.compile(r"^\*\*\* (?:(?:Add|Update|Delete) File|Move to): (.+?)\s*$",
                       re.MULTILINE)
WATCHED_SUFFIXES = (".md",)
WATCHED_NAMES = (".docs-lint.toml",)
# The vendored hook's worst case is 5 + 20 + 20 = 45 s (its GIT_TIMEOUT_SECONDS
# plus two checkers); the extra 5 s covers interpreter start-up.
TIMEOUT_SECONDS = 50
GIT_TIMEOUT_SECONDS = 5
EXECUTION_ERROR = re.compile(r"^(?:Traceback \(most recent call last\):|"
                             r"[\w.]+(?:Error|Exception):|error:|instruction-size: error)",
                             re.MULTILINE)
# The same instruction the vendored hook gives Claude; fixed text, not forwarded.
INSTRUCTION = "この編集が原因なら今直す。無関係な既存の指摘なら直さず報告する。"


def edited_paths(payload):
    tool_input = payload.get("tool_input") or {}
    if not isinstance(tool_input, dict):
        return []
    direct = tool_input.get("file_path")
    if isinstance(direct, str) and direct:
        return [direct]
    command = tool_input.get("command")
    if isinstance(command, list) and all(isinstance(part, str) for part in command):
        command = " ".join(command)
    return PATH_LINE.findall(command) if isinstance(command, str) else []


def watched(path):
    return path.name.endswith(WATCHED_SUFFIXES) or path.name in WATCHED_NAMES


def emit_context(message):
    json.dump({"hookSpecificOutput": {"hookEventName": "PostToolUse",
                                      "additionalContext": message}},
              sys.stdout, ensure_ascii=True)
    sys.stdout.write("\n")


def diagnostic(reason):
    # Reasons are fixed strings; never forward subprocess stderr/exception text.
    emit_context("docs-lint: 未検査（" + reason + "）。"
                 "編集は適用済み。文書検査を直接実行して確認してください。")
    return "unavailable"


def report_context(message):
    """The vendor merges checker stderr into its context: treat it as untrusted.

Only fixed checker labels and decimal counts leave this adapter. In particular,
paths, snippets, traceback text and exception messages must not be forwarded.
This is advisory reporting, not a claim that every checker completed. An
execution error alongside a checker result (a count or the budget status) keeps
those results ("partial"); without one it is the fixed "未検査" diagnostic, even
when a warning came with it.
"""
    failed = EXECUTION_ERROR.search(message)
    results = []
    for tier in ("DECISIVE", "HEURISTIC"):
        count = re.search(r"^=== " + tier + r": ([0-9]+) 件", message, re.MULTILINE)
        if count:
            results.append(tier + ": " + count[1] + " 件")
    # With a committed baseline the gate is the increase and the baseline left above
    # the counts (下げ忘れ), not the totals above.
    for section in ("ベースラインからの増加", "ベースラインの下げ忘れ"):
        count = re.search(r"^=== " + section + r" ([0-9]+) 件", message, re.MULTILINE)
        if count:
            results.append(section + ": " + count[1] + " 件")
    budget = re.search(r"^instruction-size: status=(warning|error) ", message, re.MULTILINE)
    if budget:
        results.append("AGENTS.md の予算: " + budget[1])
    if failed and not results:
        return diagnostic("検査スクリプトが実行エラーを報告")
    notes = results
    if re.search(r"^warning: .*tomllib", message, re.MULTILINE):
        notes.append(".docs-lint.toml を読めず既定の設定で検査（Python 3.11 以上で実行する）")
    elif re.search(r"^warning: ", message, re.MULTILINE):
        notes.append("docs-lint が警告を出力")
    if not notes:
        return diagnostic("検査結果の形式を確認できない")
    text = "文書検査の結果: " + " / ".join(notes) + "。"
    if failed:
        text += "一部の検査が実行エラーを報告したため、未検査の部分がある。"
    emit_context(text + INSTRUCTION
                 + "詳細と検査の完了は docs-lint / AGENTS.md 予算検査を直接実行して確認してください。")
    return "partial" if failed else "reported"


def dirty_documents(root):
    """Include staged/unstaged deletions, renames, and non-ignored new docs."""
    paths = set()
    for args in (["diff", "--name-only", "-z", "HEAD", "--", "*.md", ".docs-lint.toml"],
                 ["ls-files", "--others", "--exclude-standard", "-z", "--",
                  "*.md", ".docs-lint.toml"]):
        done = subprocess.run(["git", "-c", "core.fsmonitor=false", *args], cwd=root,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              timeout=GIT_TIMEOUT_SECONDS)
        if done.returncode != 0:
            raise OSError("document status unavailable")
        paths.update(os.fsdecode(path) for path in done.stdout.split(b"\0") if path)
    return paths


def run_hook(payload, root=None):
    root = (Path(root) if root is not None else Path(__file__).resolve().parents[2]).resolve()
    cwd = payload.get("cwd")
    if cwd is not None and (not isinstance(cwd, str) or not cwd):
        return diagnostic("作業ディレクトリが不正")
    try:
        cwd = Path(cwd) if cwd else Path.cwd()
    except OSError:
        return diagnostic("作業ディレクトリを取得できない")
    if not cwd.is_absolute():
        return diagnostic("作業ディレクトリが絶対パスではない")
    try:
        if payload.get("tool_name") == "Bash":
            paths = dirty_documents(root)
            path_base = root
        else:
            paths = edited_paths(payload)
            path_base = cwd
        selected = set()
        for name in paths:
            if "\x00" in name:
                continue
            path = Path(name.replace("\\", "/"))
            # A Windows absolute path must not become a relative name on POSIX.
            if PureWindowsPath(name).is_absolute() and not path.is_absolute():
                continue
            path = (path if path.is_absolute() else path_base / path).resolve()
            if path.is_relative_to(root) and watched(path):
                selected.add(path)
    # RuntimeError: resolve() meeting a symlink loop on Python 3.10-3.12.
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError):
        return diagnostic("編集対象を確認できない")
    if not selected:
        return "skipped"

    vendored = root / VENDORED
    required = [vendored, root / "scripts/docs-lint.py"]
    agents = root / "AGENTS.md"
    if agents in selected:
        required.append(root / "scripts/check_agent_instruction_size.py")
    if any(not path.is_file() for path in required):
        return diagnostic("必要なhookまたは検査スクリプトがない")
    path = agents if agents in selected else sorted(selected)[0]
    synthesized = json.dumps({"hook_event_name": "PostToolUse", "tool_name": "Edit",
                              "tool_input": {"file_path": str(path)}, "cwd": str(root)})
    env = dict(os.environ, CLAUDE_PROJECT_DIR=str(root), PYTHONIOENCODING="utf-8")
    try:
        done = subprocess.run([sys.executable, "-B", "-X", "utf8", str(vendored)],
                              input=synthesized.encode("utf-8"), cwd=root, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              timeout=TIMEOUT_SECONDS)
    except subprocess.TimeoutExpired:
        return diagnostic("hookがタイムアウト")
    except (OSError, subprocess.SubprocessError):
        return diagnostic("hookを実行できない")
    if done.returncode != 0:
        return diagnostic("hookが異常終了")
    if done.stderr.strip():
        return diagnostic("hookが標準エラーを出力")
    out = done.stdout.decode("utf-8", "replace").strip()
    if out:
        try:
            report = json.loads(out)
            specific = report["hookSpecificOutput"]
            if specific["hookEventName"] != "PostToolUse":
                raise ValueError("unexpected hook event")
            message = specific["additionalContext"]
            if not isinstance(message, str):
                raise ValueError("invalid message")
        except (ValueError, TypeError, KeyError):
            return diagnostic("hookの応答形式が不正")
        return report_context(message)
    return "completed"


def main():
    try:
        try:
            # Hook transport is UTF-8 even when the Windows console uses CP932.
            raw = getattr(sys.stdin, "buffer", sys.stdin).read()
            payload = json.loads(raw.decode("utf-8") if isinstance(raw, bytes) else raw)
        # RecursionError: deeply nested JSON.
        except (ValueError, OSError, RecursionError):
            diagnostic("hook入力を読み取れない")
            return 0
        if not isinstance(payload, dict):
            diagnostic("hook入力の形式が不正")
            return 0
        run_hook(payload)
    except Exception:  # Advisory hook: answer and exit 0, without the exception text.
        diagnostic("adapterが予期しない例外で停止")
    return 0


if __name__ == "__main__":
    sys.exit(main())
