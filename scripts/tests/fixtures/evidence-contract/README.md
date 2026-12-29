# 証跡 JSON の契約の写し（試験専用）

`dolquis/agent-ops` の検査器と schema を、変更せずに写したものである。`scripts/tests/vm-batch-evidence.Tests.ps1` だけが使い、配布するスクリプトは参照しない（`docs/vm-batch-runner-design.md` §8.4）。

| ファイル | 出所（`dolquis/agent-ops`） | 最後に変わった commit |
|---|---|---|
| `scripts/evidence_contract.py` | 同じパス | `1e8183d7aec4c7456bfda0e46ae4826b10a6916a` |
| `schemas/evidence/v1.schema.json` | 同じパス | `ac65d3e632a6e9ab3a9c960dada86b73e7b20bc8` |

取得元は `origin/main` の `a120cb1b7abfd71c23f62611f2bda788bc46d7c4` である。契約の本文（`docs/evidence-contract.md`）の参照版は、同じ commit のものである。

agent-ops にはリポジトリのライセンス文書が無い。所有者はこの repo と同じであり、ファイル内の表記は足しも削りもしていない。

この写しは直接編集しない。契約を直すときは agent-ops で直し、写し直して `scripts/vm-batch-evidence.ps1` の固定値（LF にそろえた内容の SHA-256）を同じ PR で更新する。
