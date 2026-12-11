# agent-ops から配布したファイル

このファイルは `dolquis/agent-ops` の `scripts/vendor-docs-governance.sh` が配布のたびに書き直す。手で編集しない。
表のファイルはこの repo で直接編集しない。変更は origin で行い、配布し直す。
sha256 は CR を除いた内容のハッシュで、`--check` が古い版のままの写しと repo で編集した写しを見分けるのに使う。

origin revision: `76e65460af81e75211f764585f225cdea7017185`

| 配布先 | origin | sha256 |
|---|---|---|
| `scripts/docs-lint.py` | `scripts/docs-lint.py` | `2b25d3ce71e30717a1090208ec9f6390861a26c2f4b8c11708b3e66251bc2666` |
| `scripts/check_agent_instruction_size.py` | `scripts/check_agent_instruction_size.py` | `f4f0c0012e50434efc192dc0416bf610d45c892cf01e7fe374fc321fe51388c0` |
| `scripts/tests/test_agent_instruction_size.py` | `scripts/tests/test_agent_instruction_size.py` | `69f7f8fd8e9fc14b881b9859ca670f38ddb773c514268660f40442d182c132db` |
| `.claude/hooks/post-edit-docs-lint.py` | `.claude/hooks/post-edit-docs-lint.py` | `e5778e9d6afbb1b7530c8b06f21e544b7c4572f14e21092c5fb6a392601eba33` |
| `.claude/hooks/git-push-guard.py` | `.claude/hooks/git-push-guard.py` | `3cffb83eca84b06268e65c4f8e4eb0c89ad158904a174dd41966516712cc507b` |
| `scripts/tests/test_git_push_guard.py` | `scripts/tests/test_git_push_guard.py` | `c3740e5b6b95d4cdb78b243a9f00911a6c179ebcf059f2ebaadd2f62b44f758f` |
| `.claude/hooks/agent-readonly-guard.py` | `.claude/hooks/agent-readonly-guard.py` | `a17cca0578393fba1c9d0730dd28c1828c6e1ec71b92fc88eac1f7e2327e6fa6` |
| `scripts/tests/test_agent_readonly_guard.py` | `scripts/tests/test_agent_readonly_guard.py` | `8a80811290cdde08d85a8d377a1b67bd54f3ecc91ac40fa732a473b4afc5f7f7` |
| `.codex/hooks/post-edit-docs-lint.py` | `.codex/hooks/post-edit-docs-lint.py` | `a6f5b5826807d1c95ef364bc982c4a8433b1609439b3eb3d18d8dbd1bf48712b` |
| `scripts/tests/test_codex_docs_lint_hook.py` | `scripts/tests/test_codex_docs_lint_hook.py` | `273096793566428699d4f2b2b5bfc8de6e1885823f9c87e74874d32fb73509f4` |
| `.claude/hooks/subagent-snapshot.py` | `.claude/hooks/subagent-snapshot.py` | `7397f491125a752b0d2d61af105bdd1c6ec4057904bfc19bce4deeed35d4283f` |
| `scripts/tests/test_subagent_snapshot.py` | `scripts/tests/test_subagent_snapshot.py` | `cd5388c55142111a29e576ea4993b0b5e55168c4695e5cb33a83632c574670c9` |
| `scripts/check_agent_definitions.py` | `scripts/check_agent_definitions.py` | `b87d9d2957e2264d11d2bbc0338d8a135a5c34c5b92247db12467886e5994f53` |
| `scripts/tests/test_check_agent_definitions.py` | `scripts/tests/test_check_agent_definitions.py` | `5891d52a8d9b678c1402c1f40002a7968f476290f510a1d346d4f58ee068217f` |
| `.claude/agents/diff-auditor.md` | `templates/claude-agents-diff-auditor.md` | `81b6a04d7ac73badbd36f262bab565521a9ecd079d7a3749de2d8eea706fac69` |
| `.codex/agents/diff-auditor.toml` | `templates/codex-agents-diff-auditor.toml` | `ba9a04b7666ebdf79d1e84405f80876fc371cda6b8ead341cc2b958334b6d812` |
