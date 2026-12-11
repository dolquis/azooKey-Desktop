#!/usr/bin/env python3
"""Regression tests for the Codex docs-lint adapter (origin: dolquis/agent-ops)."""

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.dont_write_bytecode = True
REPO = Path(__file__).resolve().parents[2]
HOOK = REPO / ".codex/hooks/post-edit-docs-lint.py"
SPEC = importlib.util.spec_from_file_location("codex_docs_hook", HOOK)
hook = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(hook)
VENDOR_SPEC = importlib.util.spec_from_file_location("claude_docs_hook", REPO / hook.VENDORED)
vendor = importlib.util.module_from_spec(VENDOR_SPEC)
VENDOR_SPEC.loader.exec_module(vendor)
# The Claude Code settings timeout for the vendored hook (README「編集時の docs-lint フック」).
CLAUDE_SETTINGS_TIMEOUT = 60
# The adapter budget that the README and the vendor guidance tell .codex/hooks.json to exceed.
CODEX_DOCUMENTED_BUDGET = 60
TOML_WARNING = ("warning: .docs-lint.toml found but tomllib needs Python 3.11+; using "
                "defaults. Rename it to .docs-lint.json to configure on an older interpreter.")


def checker(message="", exit_code=0, stderr=""):
    """Source of a synthetic checker that logs its call and prints fixed output."""
    return ("import sys\nfrom pathlib import Path\n"
            "with Path('calls.txt').open('a', encoding='utf-8') as s:\n"
            "    s.write(Path(sys.argv[0]).name + '\\n')\n"
            "sys.stdout.write(" + repr(message) + ")\n"
            "sys.stderr.write(" + repr(stderr) + ")\n"
            "raise SystemExit(" + repr(exit_code) + ")\n")


class DocsHookTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        for name in (hook.VENDORED, Path("scripts/docs-lint.py"),
                     Path("scripts/check_agent_instruction_size.py")):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("", encoding="utf-8")
        (self.root / "docs").mkdir()

    def payload(self, *paths, cwd=None, tool="apply_patch"):
        return {"cwd": str(cwd or self.root), "tool_name": tool,
                "tool_input": {"command": "\n".join(
                    "*** Update File: " + path for path in paths)}}

    def invoke(self, payload, result=None, error=None):
        result = result or subprocess.CompletedProcess([], 0, b"", b"")
        output = io.StringIO()
        with patch.object(hook.subprocess, "run", return_value=result,
                          side_effect=error) as run, contextlib.redirect_stdout(output):
            state = hook.run_hook(payload, self.root)
        return state, output.getvalue(), run

    def test_subdirectory_cwd_resolves_patch_from_cwd_but_runs_at_root(self):
        state, output, run = self.invoke(self.payload("guide.md", cwd=self.root / "docs"))
        self.assertEqual((state, output), ("completed", ""))
        self.assertEqual(run.call_args.kwargs["cwd"], self.root)
        forwarded = json.loads(run.call_args.kwargs["input"])
        self.assertEqual(forwarded["tool_input"]["file_path"], str(self.root / "docs/guide.md"))
        self.assertEqual(run.call_args.kwargs["env"]["CLAUDE_PROJECT_DIR"], str(self.root))

    def test_root_is_derived_from_adapter_location(self):
        output = io.StringIO()
        adapter = self.root / ".codex/hooks/post-edit-docs-lint.py"
        with patch.object(hook, "__file__", str(adapter)), \
                patch.object(hook.subprocess, "run", return_value=
                             subprocess.CompletedProcess([], 0, b"", b"")) as run, \
                contextlib.redirect_stdout(output):
            hook.run_hook(self.payload("guide.md", cwd=self.root / "docs"))
        self.assertEqual(run.call_args.kwargs["cwd"], self.root)

    def test_multiple_docs_run_once_and_prioritize_agents_budget(self):
        state, output, run = self.invoke(self.payload("README.md", "AGENTS.md", "docs/a.md"))
        self.assertEqual((state, output, run.call_count), ("completed", "", 1))
        self.assertEqual(json.loads(run.call_args.kwargs["input"])["tool_input"]["file_path"],
                         str(self.root / "AGENTS.md"))

    def test_non_docs_and_outside_paths_are_quiet(self):
        for name in ("core/main.cpp", "../outside.md", str(self.root.parent / "other.md")):
            with self.subTest(name=name):
                state, output, run = self.invoke(self.payload(name))
                self.assertEqual((state, output), ("skipped", ""))
                run.assert_not_called()

    def test_delete_move_and_windows_separator_paths(self):
        payload = self.payload()
        payload["tool_input"]["command"] = (
            "*** Delete File: docs/old.md\n*** Update File: source.txt\n"
            "*** Move to: docs\\new.md\n")
        state, _, run = self.invoke(payload)
        self.assertEqual((state, run.call_count), ("completed", 1))

    def test_direct_file_path_and_malformed_input(self):
        for value in (None, [], {"file_path": 42}, {"command": [42]}):
            payload = self.payload()
            payload["tool_input"] = value
            self.assertEqual(self.invoke(payload)[:2], ("skipped", ""))
        payload["tool_input"] = {"file_path": "README.md"}
        self.assertEqual(self.invoke(payload)[0], "completed")

    def test_missing_dependencies_are_unavailable(self):
        for name in (hook.VENDORED, Path("scripts/docs-lint.py"),
                     Path("scripts/check_agent_instruction_size.py")):
            with self.subTest(name=name):
                (self.root / name).unlink()
                state, output, run = self.invoke(self.payload("AGENTS.md"))
                self.assertEqual(state, "unavailable")
                self.assertIn("未検査", json.loads(output)["hookSpecificOutput"]["additionalContext"])
                run.assert_not_called()
                (self.root / name).write_text("", encoding="utf-8")

    def test_failures_do_not_expose_exception_stdout_or_stderr(self):
        secret = "private-canary-do-not-forward"
        cases = [({"error": OSError(secret)}, "実行できない"),
                 ({"error": subprocess.TimeoutExpired(secret, 1)}, "タイムアウト"),
                 ({"result": subprocess.CompletedProcess([], 1, secret.encode(), b"")}, "異常終了"),
                 ({"result": subprocess.CompletedProcess([], 0, b"", secret.encode())}, "標準エラー")]
        for kwargs, expected in cases:
            with self.subTest(expected=expected):
                state, output, _ = self.invoke(self.payload("README.md"), **kwargs)
                self.assertEqual(state, "unavailable")
                self.assertIn(expected, json.loads(output)["hookSpecificOutput"]["additionalContext"])
                self.assertNotIn(secret, output)
                self.assertEqual(json.loads(output)["hookSpecificOutput"]["hookEventName"],
                                 "PostToolUse")

    def test_valid_findings_forward_only_fixed_labels_and_counts(self):
        report = {"hookSpecificOutput": {"hookEventName": "PostToolUse",
                                         "additionalContext":
                                         "=== DECISIVE: 2 件（指摘）===\n"
                                         "private-canary filename / snippet\n"
                                         "=== HEURISTIC: 3 件（指摘）==="},
                  "unrelated": "not-forwarded"}
        state, output, _ = self.invoke(self.payload("README.md"),
            subprocess.CompletedProcess([], 0, json.dumps(report).encode(), b""))
        self.assertEqual(state, "reported")
        context = json.loads(output)["hookSpecificOutput"]["additionalContext"]
        self.assertIn("DECISIVE: 2", context)
        self.assertIn("HEURISTIC: 3", context)
        self.assertNotIn("private-canary", output)
        self.assertNotIn("not-forwarded", output)

    def test_checker_traceback_wrapped_by_vendor_is_fixed_diagnostic(self):
        for message in ("Traceback (most recent call last):\nprivate-canary\nValueError: secret",
                        "error: private-canary",
                        "instruction-size: error path=private-canary reason=secret",
                        "unknown-output private-canary"):
            report = {"hookSpecificOutput": {"hookEventName": "PostToolUse",
                                             "additionalContext": message}}
            state, output, _ = self.invoke(self.payload("README.md"),
                subprocess.CompletedProcess([], 0, json.dumps(report).encode(), b""))
            self.assertEqual(state, "unavailable")
            self.assertNotIn("private-canary", output)

    def test_budget_finding_keeps_status_without_path(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            state = hook.report_context("instruction-size: status=warning path=private-canary bytes=123")
        self.assertEqual(state, "reported")
        self.assertIn("warning", output.getvalue())
        self.assertNotIn("private-canary", output.getvalue())

    def test_ascii_console_real_process_handles_diagnostics_and_unicode_findings(self):
        adapter = self.root / ".codex/hooks/post-edit-docs-lint.py"
        adapter.parent.mkdir(parents=True)
        adapter.write_bytes(HOOK.read_bytes())
        report = {"hookSpecificOutput": {"hookEventName": "PostToolUse",
                                         "additionalContext": "=== DECISIVE: 1 件\n秘密😀"}}
        (self.root / hook.VENDORED).write_text(
            "print(" + repr(json.dumps(report)) + ")\n", encoding="utf-8")
        unicode_cwd = self.root / "日本語"
        unicode_cwd.mkdir()
        payload = json.dumps(self.payload("README.md", cwd=unicode_cwd),
                             ensure_ascii=False).encode("utf-8")
        for encoding in ("ascii", "cp932"):
            for raw in (b"null", payload):
                done = subprocess.run([sys.executable, "-B", str(adapter)], input=raw,
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                      env=dict(os.environ, PYTHONIOENCODING=encoding), check=False)
                self.assertEqual((done.returncode, done.stderr), (0, b""))
                context = json.loads(done.stdout.decode("ascii"))["hookSpecificOutput"]["additionalContext"]
                self.assertIn("未検査" if raw == b"null" else "DECISIVE: 1", context)
                self.assertNotIn("秘密", context)

    def test_cp932_stdin_preserves_literal_utf8_japanese_cwd(self):
        payload = self.payload("README.md", cwd=Path("C:/review/日本語"))
        raw = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        with io.TextIOWrapper(io.BytesIO(raw), encoding="cp932") as stream, \
                patch.object(sys, "stdin", stream), patch.object(hook, "run_hook") as run:
            self.assertEqual(hook.main(), 0)
        run.assert_called_once_with(payload)

    def test_real_vendor_wrapped_checker_stderr_does_not_escape_adapter(self):
        adapter = self.root / ".codex/hooks/post-edit-docs-lint.py"
        adapter.parent.mkdir(parents=True)
        adapter.write_bytes(HOOK.read_bytes())
        (self.root / hook.VENDORED).write_bytes((REPO / hook.VENDORED).read_bytes())
        (self.root / "scripts/docs-lint.py").write_text(
            "import sys\nprint('Traceback (most recent call last):', file=sys.stderr)\n"
            "print('ValueError: private-checker-canary', file=sys.stderr)\nsys.exit(1)\n",
            encoding="utf-8")
        done = subprocess.run([sys.executable, "-B", str(adapter)],
                              input=json.dumps(self.payload("README.md")).encode("ascii"),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
        self.assertEqual((done.returncode, done.stderr), (0, b""))
        self.assertNotIn(b"private-checker-canary", done.stdout)
        context = json.loads(done.stdout)["hookSpecificOutput"]["additionalContext"]
        self.assertIn("実行エラー", context)

    def test_invalid_vendor_response_is_not_forwarded(self):
        for raw in (b"private-canary", b"[]", b"null", b'{"hookSpecificOutput":null}'):
            state, output, _ = self.invoke(self.payload("README.md"),
                subprocess.CompletedProcess([], 0, raw, b""))
            self.assertEqual(state, "unavailable")
            self.assertNotIn("private-canary", output)

    def test_shell_uses_dirty_paths_without_interpreting_command(self):
        with patch.object(hook, "dirty_documents", return_value={"docs/new.md"}) as dirty:
            payload = self.payload(tool="Bash")
            payload["tool_input"]["command"] = "opaque shell command"
            state, _, run = self.invoke(payload)
        self.assertEqual((state, run.call_count), ("completed", 1))
        dirty.assert_called_once_with(self.root)

    def test_clean_shell_is_quiet_and_status_failure_is_diagnostic(self):
        with patch.object(hook, "dirty_documents", return_value=set()):
            state, output, run = self.invoke(self.payload(tool="Bash"))
        self.assertEqual((state, output, run.call_count), ("skipped", "", 0))
        with patch.object(hook, "dirty_documents", side_effect=OSError("private-canary")):
            state, output, _ = self.invoke(self.payload(tool="Bash"))
        self.assertEqual(state, "unavailable")
        self.assertNotIn("private-canary", output)

    def test_invalid_payload_is_advisory_and_diagnostic(self):
        # Deep nesting makes json.loads raise RecursionError, not ValueError.
        for raw, reason in (("broken", "読み取れない"), ("null", "形式が不正"),
                            ("[]", "形式が不正"), ("[" * 200000, "読み取れない")):
            with self.subTest(raw=raw[:10]):
                output = io.StringIO()
                with patch.object(sys, "stdin", io.StringIO(raw)), contextlib.redirect_stdout(output):
                    self.assertEqual(hook.main(), 0)
                context = json.loads(output.getvalue())["hookSpecificOutput"]["additionalContext"]
                self.assertIn("未検査", context)
                self.assertIn(reason, context)

    def test_real_git_detects_modified_deleted_and_untracked_docs(self):
        def git(*args):
            subprocess.run(["git", "-c", "core.fsmonitor=false", *args], cwd=self.root,
                           check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        git("init", "-q")
        (self.root / "docs/tracked.md").write_text("before", encoding="utf-8")
        (self.root / "docs/deleted.md").write_text("before", encoding="utf-8")
        git("add", "docs")
        git("-c", "user.name=Hook test", "-c", "user.email=hook@example.invalid",
            "-c", "commit.gpgsign=false", "commit", "-qm", "fixture")
        (self.root / "docs/tracked.md").write_text("after", encoding="utf-8")
        (self.root / "docs/deleted.md").unlink()
        (self.root / "docs/new.md").write_text("new", encoding="utf-8")
        self.assertEqual(hook.dirty_documents(self.root),
                         {"docs/tracked.md", "docs/deleted.md", "docs/new.md"})

    def test_windows_absolute_and_nul_paths_are_ignored(self):
        for name in ("C:/elsewhere/x.md", "C:\\elsewhere\\x.md", "docs/a\x00.md"):
            with self.subTest(name=name):
                state, output, run = self.invoke(self.payload(name))
                self.assertEqual((state, output), ("skipped", ""))
                run.assert_not_called()

    def test_vendor_is_started_with_utf8_and_no_bytecode(self):
        _, _, run = self.invoke(self.payload("README.md"))
        argv = run.call_args.args[0]
        self.assertEqual(argv[1:4], ["-B", "-X", "utf8"])

    def _real_run(self, root, cwd, payload_path, lint=None, budget=None):
        """Run the real adapter over the real vendored hook and synthetic checkers."""
        adapter = root / ".codex/hooks/post-edit-docs-lint.py"
        adapter.parent.mkdir(parents=True, exist_ok=True)
        adapter.write_bytes(HOOK.read_bytes())
        (root / hook.VENDORED).write_bytes((REPO / hook.VENDORED).read_bytes())
        for name, source in (("docs-lint.py", lint or checker("synthetic lint finding\n", 1)),
                             ("check_agent_instruction_size.py",
                              budget or checker("synthetic budget\n", 1))):
            (root / "scripts" / name).write_text(source, encoding="utf-8")
        payload = {"cwd": str(cwd), "tool_name": "apply_patch",
                   "tool_input": {"command": "*** Update File: " + payload_path}}
        return subprocess.run([sys.executable, "-B", str(adapter)], cwd=cwd,
                              input=json.dumps(payload, ensure_ascii=False).encode("utf-8"),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
                              timeout=90)

    def _context(self, done):
        self.assertEqual((done.returncode, done.stderr), (0, b""))
        return json.loads(done.stdout)["hookSpecificOutput"]["additionalContext"]

    def _calls(self, root=None):
        return ((root or self.root) / "calls.txt").read_text(encoding="utf-8").split()

    # --- DEV-2261 (1): long reports keep their counts and the budget status.

    def test_long_report_keeps_counts_budget_and_increase_through_truncation(self):
        findings = "".join("  docs/private-canary-%02d.md:1  壊れた参照 %s\n" % (i, "x" * 40)
                           for i in range(60))
        lint = checker("\n=== DECISIVE: 60 件（処置対象）===\n" + findings
                       + "\n=== HEURISTIC: 3 件（過検出前提）===\n   3  docs/a.md\n"
                       + "\n=== ベースラインからの増加 2 件 ===\n  link: docs/a.md が 0 → 1 件に増えた\n"
                       + "  link: docs/b.md が 0 → 1 件に増えた\n", 1)
        budget = checker("instruction-size: status=error path=AGENTS.md bytes=20000\n", 1)
        context = self._context(self._real_run(self.root, self.root, "AGENTS.md", lint, budget))
        for expected in ("DECISIVE: 60 件", "HEURISTIC: 3 件", "ベースラインからの増加: 2 件",
                         "AGENTS.md の予算: error"):
            self.assertIn(expected, context)
        self.assertNotIn("private-canary", context)

    def test_vendor_truncation_puts_summary_before_details(self):
        long_out = ("=== DECISIVE: 60 件 ===\n" + "  docs/x.md:1  finding\n" * 400
                    + "=== HEURISTIC: 3 件 ===\n=== ベースラインからの増加 1 件 ===\n"
                    + "  link: docs/x.md が 0 → 1 件に増えた\n")
        budget_out = "instruction-size: status=warning path=AGENTS.md bytes=13000\n"
        (self.root / "AGENTS.md").write_text("", encoding="utf-8")
        outputs = iter([(False, long_out), (True, budget_out)])
        stdin = io.StringIO(json.dumps({"tool_input": {"file_path": str(self.root / "AGENTS.md")},
                                        "cwd": str(self.root)}))
        output = io.StringIO()
        with patch.dict(os.environ, {"CLAUDE_PROJECT_DIR": str(self.root)}), \
                patch.object(vendor, "baseline_is_tracked", return_value=True), \
                patch.object(vendor, "run", side_effect=lambda root, args: next(outputs)), \
                patch.object(sys, "stdin", stdin), contextlib.redirect_stdout(output):
            self.assertEqual(vendor.main(), 0)
        message = json.loads(output.getvalue())["hookSpecificOutput"]["additionalContext"]
        self.assertLessEqual(len(message), vendor.MAX_MESSAGE_CHARS)
        self.assertIn("この編集が原因なら今直す", message)
        head = message[:message.index("  docs/x.md:1  finding")]
        for line in ("=== DECISIVE: 60 件", "=== HEURISTIC: 3 件", "=== ベースラインからの増加 1 件",
                     "  link: docs/x.md が 0 → 1 件に増えた", "instruction-size: status=warning"):
            self.assertIn(line, head)

    def test_short_vendor_report_is_not_summarized(self):
        self.assertEqual(vendor.compose(["docs-lint が指摘を報告した:\n=== DECISIVE: 1 件 ==="]),
                         vendor.PREAMBLE + "docs-lint が指摘を報告した:\n=== DECISIVE: 1 件 ===")

    def test_vendor_summary_keeps_execution_error_lines(self):
        lint = ("docs-lint が指摘を報告した（--baseline .docs-lint-baseline.json）:\n"
                "=== DECISIVE: 60 件 ===\n" + "  docs/x.md:1  finding\n" * 200
                + "Traceback (most recent call last):\nValueError: boom\nerror: baseline not found")
        budget = "AGENTS.md の予算検査:\ninstruction-size: error path=AGENTS.md reason=missing"
        message = vendor.compose([lint, budget])
        head = message[:message.index("  docs/x.md:1  finding")]
        for line in ("=== DECISIVE: 60 件", "Traceback (most recent call last):", "ValueError: boom",
                     "error: baseline not found", "instruction-size: error path=AGENTS.md"):
            self.assertIn(line, head)

    def test_vendor_summary_fits_the_limit_with_many_increase_entries(self):
        entries = "".join("  link: docs/p%03d.md が 0 → 1 件に増えた\n" % i for i in range(200))
        message = vendor.compose(["docs-lint が指摘を報告した（--baseline .docs-lint-baseline.json）:\n"
                                  "=== DECISIVE: 200 件 ===\n=== HEURISTIC: 0 件 ===\n"
                                  "=== ベースラインからの増加 200 件 ===\n" + entries])
        self.assertLessEqual(len(message), vendor.MAX_MESSAGE_CHARS)
        summary = message[:message.index("詳細（先頭から）")]
        for text in ("=== DECISIVE: 200 件", "=== HEURISTIC: 0 件", "=== ベースラインからの増加 200 件",
                     "docs/p000.md", "ほか"):
            self.assertIn(text, summary)

    def test_vendor_summary_keeps_stale_baseline_entries_without_blocking(self):
        stale = ("=== ベースラインの下げ忘れ 1 件 ===\n  link: docs/y.md が 2 → 1 件に減った\n"
                 "  --write-baseline .docs-lint-baseline.json で現在の件数に下げる\n")
        (self.root / "README.md").write_text("", encoding="utf-8")
        stdin = io.StringIO(json.dumps({"tool_input": {"file_path": str(self.root / "README.md")},
                                        "cwd": str(self.root)}))
        output = io.StringIO()
        with patch.dict(os.environ, {"CLAUDE_PROJECT_DIR": str(self.root)}), \
                patch.object(vendor, "baseline_is_tracked", return_value=True), \
                patch.object(vendor, "run", return_value=(
                    False, "=== DECISIVE: 60 件 ===\n" + "  docs/x.md:1  finding\n" * 200 + stale)), \
                patch.object(sys, "stdin", stdin), contextlib.redirect_stdout(output):
            self.assertEqual(vendor.main(), 0)
        report = json.loads(output.getvalue())
        # Advisory only: no "decision" key, so the stale baseline does not block.
        self.assertEqual(list(report), ["hookSpecificOutput"])
        message = report["hookSpecificOutput"]["additionalContext"]
        summary = message[:message.index("詳細（先頭から）")]
        for text in ("=== DECISIVE: 60 件", "=== ベースラインの下げ忘れ 1 件",
                     "  link: docs/y.md が 2 → 1 件に減った"):
            self.assertIn(text, summary)

    def test_real_stale_baseline_is_reported_without_blocking(self):
        lint = checker("\n=== DECISIVE: 0 件 ===\n\n=== HEURISTIC: 1 件 ===\n"
                       "\n=== ベースラインの下げ忘れ 1 件 ===\n"
                       "  link: docs/private-canary.md が 2 → 1 件に減った\n"
                       "  --write-baseline .docs-lint-baseline.json で現在の件数に下げる\n", 1)
        context = self._context(self._real_run(self.root, self.root, "README.md", lint))
        self.assertIn("ベースラインの下げ忘れ: 1 件", context)
        self.assertNotIn("private-canary", context)

    def test_vendor_summary_fits_the_limit_with_many_or_long_summary_lines(self):
        budget = "AGENTS.md の予算検査:\ninstruction-size: status=warning path=AGENTS.md bytes=13000"
        # The warnings come first in the output; the counts and the budget still take the room.
        for name, lint, kept in (
                ("80 warnings", "docs-lint が指摘を報告した（--strict decisive）:\n"
                 + "".join("warning: %03d %s\n" % (i, "w" * 30) for i in range(80))
                 + "=== DECISIVE: 1 件 ===\n=== HEURISTIC: 0 件 ===", "ほか"),
                ("long traceback line", "docs-lint が指摘を報告した（--strict decisive）:\n"
                 "Traceback (most recent call last):\nValueError: " + "x" * 3000
                 + "\n=== DECISIVE: 1 件 ===\n=== HEURISTIC: 0 件 ===", "ValueError: xxx")):
            with self.subTest(name):
                message = vendor.compose([lint, budget])
                self.assertLessEqual(len(message), vendor.MAX_MESSAGE_CHARS)
                summary = message[:message.index("詳細（先頭から）")]
                for text in ("=== DECISIVE: 1 件", "=== HEURISTIC: 0 件",
                             "instruction-size: status=warning", kept):
                    self.assertIn(text, summary)

    def test_real_long_report_with_budget_execution_error_is_partial(self):
        findings = "".join("  docs/private-canary-%02d.md:1  壊れた参照 %s\n" % (i, "x" * 40)
                           for i in range(60))
        lint = checker("\n=== DECISIVE: 60 件（処置対象）===\n" + findings
                       + "\n=== HEURISTIC: 0 件 ===\n", 1)
        budget = checker("instruction-size: error path=AGENTS.md reason=private-canary\n", 2)
        context = self._context(self._real_run(self.root, self.root, "AGENTS.md", lint, budget))
        self.assertIn("DECISIVE: 60 件", context)
        self.assertIn("実行エラー", context)
        self.assertNotIn("private-canary", context)

    # --- DEV-2261 (2): properties the distribution test did not pin.

    def test_add_delete_and_move_targets_are_forwarded_separately(self):
        for command, expected in (("*** Add File: docs/new.md", "docs/new.md"),
                                  ("*** Delete File: docs/old.md", "docs/old.md"),
                                  ("*** Update File: source.txt\n*** Move to: docs\\moved.md",
                                   "docs/moved.md")):
            with self.subTest(command=command):
                payload = self.payload()
                payload["tool_input"]["command"] = command
                state, _, run = self.invoke(payload)
                self.assertEqual((state, run.call_count), ("completed", 1))
                self.assertEqual(json.loads(run.call_args.kwargs["input"])["tool_input"]["file_path"],
                                 str(self.root / expected))

    def test_direct_relative_file_path_resolves_from_subdirectory_cwd(self):
        payload = {"cwd": str(self.root / "docs"), "tool_name": "Edit",
                   "tool_input": {"file_path": "guide.md"}}
        state, _, run = self.invoke(payload)
        self.assertEqual(state, "completed")
        self.assertEqual(json.loads(run.call_args.kwargs["input"])["tool_input"]["file_path"],
                         str(self.root / "docs/guide.md"))

    def test_docs_lint_config_and_japanese_names_trigger(self):
        for name in (".docs-lint.toml", "docs/設計メモ.md"):
            with self.subTest(name=name):
                state, _, run = self.invoke(self.payload(name))
                self.assertEqual((state, run.call_count), ("completed", 1))
                forwarded = json.loads(run.call_args.kwargs["input"])["tool_input"]["file_path"]
                self.assertEqual(forwarded, str(self.root / name))

    def test_real_run_with_japanese_document_name(self):
        done = self._real_run(self.root, self.root / "docs", "設計メモ.md")
        self.assertIn("未検査", self._context(done))
        self.assertEqual(self._calls(), ["docs-lint.py"])

    def test_missing_non_string_and_relative_cwd(self):
        with patch.object(hook.Path, "cwd", return_value=self.root / "docs"):
            payload = self.payload("guide.md")
            del payload["cwd"]
            state, _, run = self.invoke(payload)
        self.assertEqual(state, "completed")
        self.assertEqual(json.loads(run.call_args.kwargs["input"])["tool_input"]["file_path"],
                         str(self.root / "docs/guide.md"))
        for cwd, reason in ((42, "不正"), (["docs"], "不正"), ("docs", "絶対パスではない")):
            with self.subTest(cwd=cwd):
                payload = self.payload("guide.md")
                payload["cwd"] = cwd
                state, output, run = self.invoke(payload)
                self.assertEqual(state, "unavailable")
                self.assertIn(reason, json.loads(output)["hookSpecificOutput"]["additionalContext"])
                run.assert_not_called()

    def test_non_dict_tool_input_values_are_quiet(self):
        for value in ("README.md", 42, ["README.md"], True):
            with self.subTest(value=value):
                payload = self.payload()
                payload["tool_input"] = value
                state, output, run = self.invoke(payload)
                self.assertEqual((state, output), ("skipped", ""))
                run.assert_not_called()

    def test_real_vendor_success_is_quiet(self):
        done = self._real_run(self.root, self.root, "AGENTS.md", checker("=== DECISIVE: 0 件\n"),
                              checker("instruction-size: status=ok path=AGENTS.md\n"))
        self.assertEqual((done.returncode, done.stdout, done.stderr), (0, b"", b""))
        self.assertEqual(self._calls(), ["docs-lint.py", "check_agent_instruction_size.py"])

    # --- DEV-2261 (3): the time limits fit inside the configured timeouts.

    def test_time_limits_fit_inside_configured_timeouts(self):
        vendor_worst = vendor.GIT_TIMEOUT_SECONDS + 2 * vendor.TIMEOUT_SECONDS
        self.assertLess(vendor_worst, CLAUDE_SETTINGS_TIMEOUT)
        self.assertGreater(hook.TIMEOUT_SECONDS, vendor_worst)
        self.assertLessEqual(hook.TIMEOUT_SECONDS + 2 * hook.GIT_TIMEOUT_SECONDS,
                             CODEX_DOCUMENTED_BUDGET)
        with patch.object(vendor.subprocess, "run", return_value=
                          subprocess.CompletedProcess([], 0, b"")) as run:
            vendor.baseline_is_tracked(str(self.root))
            self.assertEqual(run.call_args.kwargs["timeout"], vendor.GIT_TIMEOUT_SECONDS)
            vendor.run(str(self.root), [vendor.LINT])
            self.assertEqual(run.call_args.kwargs["timeout"], vendor.TIMEOUT_SECONDS)
        _, _, run = self.invoke(self.payload("README.md"))
        self.assertEqual(run.call_args.kwargs["timeout"], hook.TIMEOUT_SECONDS)
        _, _, run = self.invoke({"cwd": str(self.root), "tool_name": "Bash",
                                 "tool_input": {"command": "ls"}})
        self.assertEqual({call.kwargs["timeout"] for call in run.call_args_list},
                         {hook.GIT_TIMEOUT_SECONDS})

    # --- DEV-1151: the settings start the hook without a shell (exec form).

    def test_settings_start_the_hook_in_exec_form(self):
        template = REPO / "templates/claude-settings.json"
        if not template.is_file():
            self.skipTest("templates/claude-settings.json exists only in the origin")
        # The origin's own settings carry the same line as the template it distributes.
        for path in (template, REPO / ".claude/settings.json"):
            with self.subTest(path=str(path.relative_to(REPO))):
                settings = json.loads(path.read_text(encoding="utf-8"))
                entries = [item for group in settings["hooks"]["PostToolUse"]
                           for item in group["hooks"]
                           if "post-edit-docs-lint.py" in json.dumps(item)]
                self.assertEqual(len(entries), 1)
                self.assertEqual(entries[0]["command"], "python3")
                self.assertEqual(entries[0]["args"],
                                 ["${CLAUDE_PROJECT_DIR}/" + hook.VENDORED.as_posix()])
                # test_time_limits_fit_inside_configured_timeouts compares against this.
                self.assertEqual(entries[0]["timeout"], CLAUDE_SETTINGS_TIMEOUT)

    # --- DEV-2261 (4): unexpected exceptions still answer with a diagnostic and exit 0.

    def test_path_resolution_runtime_error_is_diagnostic(self):
        # Python 3.10-3.12 raise RuntimeError when resolve() meets a symlink loop.
        real_resolve = hook.Path.resolve

        def resolve(path, *args, **kwargs):
            if path.name == "README.md":
                raise RuntimeError("private-canary loop")
            return real_resolve(path, *args, **kwargs)
        with patch.object(hook.Path, "resolve", resolve):
            state, output, run = self.invoke(self.payload("README.md"))
        self.assertEqual(state, "unavailable")
        self.assertIn("編集対象を確認できない",
                      json.loads(output)["hookSpecificOutput"]["additionalContext"])
        self.assertNotIn("private-canary", output)
        run.assert_not_called()

    def test_real_symlink_loop_never_raises(self):
        try:
            os.symlink("loop-b.md", self.root / "loop-a.md")
            os.symlink("loop-a.md", self.root / "loop-b.md")
        except (OSError, NotImplementedError):
            self.skipTest("symlinks are not available here")
        state, output, run = self.invoke(self.payload("loop-a.md"))
        if sys.version_info < (3, 13):
            # resolve() raises RuntimeError on the loop; the adapter answers instead.
            self.assertEqual(state, "unavailable")
            self.assertIn("編集対象を確認できない",
                          json.loads(output)["hookSpecificOutput"]["additionalContext"])
            run.assert_not_called()
        else:
            # 3.13 and later resolve the loop without raising, so the edit is checked.
            self.assertEqual((state, output, run.call_count), ("completed", "", 1))
        self.assertNotIn("Symlink loop", output)

    def test_unavailable_process_cwd_is_diagnostic(self):
        payload = self.payload("README.md")
        del payload["cwd"]
        with patch.object(hook.Path, "cwd", side_effect=FileNotFoundError("private-canary")):
            state, output, run = self.invoke(payload)
        self.assertEqual(state, "unavailable")
        self.assertIn("作業ディレクトリ", json.loads(output)["hookSpecificOutput"]["additionalContext"])
        self.assertNotIn("private-canary", output)
        run.assert_not_called()

    def test_unexpected_exception_in_main_is_diagnostic_and_exit_zero(self):
        output = io.StringIO()
        with patch.object(sys, "stdin", io.StringIO(json.dumps(self.payload("README.md")))), \
                patch.object(hook, "run_hook", side_effect=KeyError("private-canary")), \
                contextlib.redirect_stdout(output):
            self.assertEqual(hook.main(), 0)
        self.assertIn("未検査", json.loads(output.getvalue())["hookSpecificOutput"]["additionalContext"])
        self.assertNotIn("private-canary", output.getvalue())

    def test_vendor_unexpected_input_shape_exits_zero_quietly(self):
        # A non-string cwd without CLAUDE_PROJECT_DIR used to escape as AttributeError.
        stdin = io.StringIO(json.dumps({"tool_input": {"file_path": "a.md"}, "cwd": 5}))
        output = io.StringIO()
        with patch.dict(os.environ), patch.object(sys, "stdin", stdin), \
                contextlib.redirect_stdout(output):
            os.environ.pop("CLAUDE_PROJECT_DIR", None)
            self.assertEqual(vendor.main(), 0)
        self.assertEqual(output.getvalue(), "")

    # --- DEV-2261 (5): an execution error keeps the counts that were found.

    def test_execution_error_keeps_counts_and_marks_partial(self):
        for message in ("=== DECISIVE: 0 件\n=== HEURISTIC: 4 件\n"
                        "instruction-size: error path=private-canary reason=secret",
                        "=== DECISIVE: 2 件\nerror: private-canary"):
            with self.subTest(message=message):
                output = io.StringIO()
                with contextlib.redirect_stdout(output):
                    state = hook.report_context(message)
                context = json.loads(output.getvalue())["hookSpecificOutput"]["additionalContext"]
                self.assertEqual(state, "partial")
                self.assertIn("DECISIVE:", context)
                self.assertIn("実行エラー", context)
                self.assertNotIn("private-canary", context)

    def test_execution_error_without_a_result_is_diagnostic_even_with_a_warning(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            state = hook.report_context(TOML_WARNING + "\nTraceback (most recent call last):\n"
                                        "ValueError: private-canary")
        self.assertEqual(state, "unavailable")
        self.assertIn("未検査", json.loads(output.getvalue())["hookSpecificOutput"]["additionalContext"])
        self.assertNotIn("private-canary", output.getvalue())
        with contextlib.redirect_stdout(io.StringIO()):
            # The budget status is a result of a checker that completed.
            self.assertEqual(hook.report_context("instruction-size: status=warning path=x\n"
                                                 "error: baseline not found"), "partial")

    def test_real_deleted_agents_keeps_lint_counts(self):
        lint = checker("\n=== DECISIVE: 1 件（処置対象）===\n  README.md:3  壊れた参照\n"
                       "\n=== HEURISTIC: 0 件 ===\n", 1)
        budget = checker("instruction-size: error path=AGENTS.md reason=private-canary\n", 2)
        context = self._context(self._real_run(self.root, self.root, "AGENTS.md", lint, budget))
        self.assertIn("DECISIVE: 1 件", context)
        self.assertIn("実行エラー", context)
        self.assertNotIn("private-canary", context)

    # --- DEV-2261 (6): falling back to the default settings is visible.

    def test_real_toml_fallback_warning_is_visible_even_when_lint_passes(self):
        lint = checker("\n=== DECISIVE: 0 件 ===\n\n=== HEURISTIC: 0 件 ===\n", 0,
                       TOML_WARNING + "\n")
        context = self._context(self._real_run(self.root, self.root, "README.md", lint))
        self.assertIn(".docs-lint.toml を読めず既定の設定で検査", context)

    def test_vendor_reports_checker_warning_when_lint_passes(self):
        (self.root / "README.md").write_text("", encoding="utf-8")
        stdin = io.StringIO(json.dumps({"tool_input": {"file_path": str(self.root / "README.md")},
                                        "cwd": str(self.root)}))
        output = io.StringIO()
        with patch.dict(os.environ, {"CLAUDE_PROJECT_DIR": str(self.root)}), \
                patch.object(vendor, "baseline_is_tracked", return_value=False), \
                patch.object(vendor, "run", return_value=(True, TOML_WARNING + "\n=== DECISIVE: 0 件")), \
                patch.object(sys, "stdin", stdin), contextlib.redirect_stdout(output):
            self.assertEqual(vendor.main(), 0)
        message = json.loads(output.getvalue())["hookSpecificOutput"]["additionalContext"]
        self.assertIn(TOML_WARNING, message)

    # --- Windows Python 3.14 and older default the pipes to the ANSI code page.

    def test_vendor_reads_and_writes_utf8_under_a_legacy_pipe_encoding(self):
        (self.root / hook.VENDORED).write_bytes((REPO / hook.VENDORED).read_bytes())
        (self.root / "scripts/docs-lint.py").write_text(
            checker("=== DECISIVE: 1 件 ===\n  docs/日本語.md:1  壊れた参照\n", 1), encoding="utf-8")
        payload = {"tool_input": {"file_path": str(self.root / "docs/日本語.md"),
                                  "content": "# 見出し\n本文の段落。\n"}, "cwd": str(self.root)}
        # cp932 stands in for the ANSI code page on every platform.
        env = dict(os.environ, CLAUDE_PROJECT_DIR=str(self.root), PYTHONIOENCODING="cp932",
                   PYTHONUTF8="0")
        done = subprocess.run([sys.executable, "-B", str(self.root / hook.VENDORED)],
                              cwd=self.root, env=env,
                              input=json.dumps(payload, ensure_ascii=False).encode("utf-8"),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
                              timeout=90)
        self.assertEqual((done.returncode, done.stderr), (0, b""))
        message = json.loads(done.stdout.decode("utf-8"))["hookSpecificOutput"]["additionalContext"]
        self.assertIn("docs/日本語.md:1  壊れた参照", message)
        self.assertEqual(self._calls(), ["docs-lint.py"])

    def test_other_checker_warning_gets_generic_label(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            state = hook.report_context("warning: private-canary\n=== DECISIVE: 0 件")
        self.assertEqual(state, "reported")
        self.assertIn("docs-lint が警告を出力",
                      json.loads(output.getvalue())["hookSpecificOutput"]["additionalContext"])
        self.assertNotIn("private-canary", output.getvalue())

    # --- DEV-2261 (7): the response keeps the instruction for handling findings.

    def test_report_carries_fix_or_report_instruction(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            hook.report_context("=== DECISIVE: 1 件")
        context = json.loads(output.getvalue())["hookSpecificOutput"]["additionalContext"]
        self.assertIn("この編集が原因なら今直す。無関係な既存の指摘なら直さず報告する。", context)

    def test_real_run_from_subdirectory_cwd(self):
        done = self._real_run(self.root, self.root / "docs", "../AGENTS.md")
        self.assertEqual((done.returncode, done.stderr), (0, b""))
        self.assertEqual((self.root / "calls.txt").read_text(encoding="utf-8").split(),
                         ["docs-lint.py", "check_agent_instruction_size.py"])

    def test_real_run_in_linked_worktree_with_git_file(self):
        (self.root / ".git").write_text("gitdir: nonexistent-synthetic-dir\n", encoding="utf-8")
        done = self._real_run(self.root, self.root / "docs", "guide.md")
        self.assertEqual((done.returncode, done.stderr), (0, b""))
        self.assertEqual((self.root / "calls.txt").read_text(encoding="utf-8").split(),
                         ["docs-lint.py"])

    def test_real_run_in_root_with_spaces_japanese_and_quotes(self):
        root = self.root / "work tree 日本 & quoted's"
        for name in (hook.VENDORED, Path("scripts/docs-lint.py"),
                     Path("scripts/check_agent_instruction_size.py")):
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text("", encoding="utf-8")
        (root / "docs").mkdir(exist_ok=True)
        done = self._real_run(root, root / "docs", "guide.md")
        self.assertEqual((done.returncode, done.stderr), (0, b""))
        self.assertEqual((root / "calls.txt").read_text(encoding="utf-8").split(),
                         ["docs-lint.py"])


if __name__ == "__main__":
    unittest.main()
