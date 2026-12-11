#!/usr/bin/env python3
"""Static checks for repository documentation drift (read-only).

This script is the canonical implementation of the checks that the
`doc-governance` shared skill teaches, and the single source of truth for the
status vocabulary — `--print-words` emits it, so no document has to restate it
(a hand-copied word list is exactly the kind of un-invalidated cache these
checks exist to catch).

Each product repo vendors this file into `scripts/docs-lint.py` and keeps only
its repo-specific settings in `.docs-lint.toml`. It runs with no config at all.
Edit it in agent-ops and re-vendor; a repo-side edit is a silent fork, which
`vendor-docs-governance.sh --check` reports.

Findings come in two tiers, and the split is the point:

  DECISIVE    A hit is a real finding: something references a file, section,
              document or skill that does not exist, or a heading asserts a
              state the repo does not track in docs. Safe to gate CI on.
  HEURISTIC   Text-shaped guesses about prose. Over-detection is expected by
              design; a human decides. Never gate on these, and never print
              them line-by-line unless asked — a check that cries wolf stops
              being read, and that is how the useful half dies too.

Checks:

  link           broken relative link / image target, or a      DECISIVE
                 `#fragment` naming no heading or anchor
  path           a back-quoted repo path in prose that does     DECISIVE
                 not exist (and is not .gitignore'd)
  section        `<file>.md §N.M` pointing at no such heading,  DECISIVE
                 and in prose a `§` continuing it (`§3、§4`) or
                 after a name that is one document's file name
  index          governed doc missing from the docs index       DECISIVE
  mirror         .claude/skills vs .agents/skills divergence    DECISIVE
  heading-state  a heading asserting progress or a snapshot, or  DECISIVE
                 carrying decision provenance, a revision mark
                 or a date
  line-ref       line-numbered code refs, measured test counts  DECISIVE
  config         .docs-lint.toml naming paths that do not exist DECISIVE
                 or two update_allowance keys for one log
  dead-allow     a lint:allow, or a lint:allow-file outside the DECISIVE
                 frozen records, suppressing nothing
  decisions      with [decisions] set: a decision log missing   DECISIVE
                 from its index, a `## Update` past the frozen
                 allowance or an allowance left above the log,
                 a spec in `## Updated Specs` missing or not
                 naming the log back
  status         status vocabulary in prose                     HEURISTIC
  frontmatter    a front matter status / updated_at /           HEURISTIC
                 last_updated key
  allow-file     a lint:allow-file naming a DECISIVE category,  HEURISTIC
                 outside the frozen records

Why headings get a stricter rule than the paragraphs under them: prose can
legitimately record state — a dated decision, a rationale that quotes how
things stood — so a line carrying a date reads as a past record and is left
alone. A heading cannot do that. It is the document's skeleton, it is what a
reader skims, and it has no room for the date stamp that would make the claim
honest. So the dated-line exemption deliberately does not apply to headings:
"## 進捗（2026-06-09 時点）" is wrong the day after it is written, and no
reader can tell.

Usage:
  scripts/docs-lint.py [--root DIR] [--category C ...] [--verbose]
  scripts/docs-lint.py --strict [decisive|all]      # exit 1 on that tier
  scripts/docs-lint.py --baseline .docs-lint-baseline.json   # exit 1 on growth,
                                                  # or on a count left above today's
  scripts/docs-lint.py --write-baseline .docs-lint-baseline.json
  scripts/docs-lint.py --print-words                # the status vocabulary
  scripts/docs-lint.py --print-version              # content hash, for drift checks

Escape hatches — every exemption shrinks what a check means, so prefer fixing:
  <!-- lint:allow <category>[,...] -->       exempts that line (or the next one)
  <!-- lint:allow-file <category>[,...] -->  exempts the file (put it near the
                                             top, naming only the categories
                                             the file actually hits)
An allow that stops suppressing anything is reported as `dead-allow`, so the
escape hatches clean themselves up instead of accumulating. A file-wide allow
is for the HEURISTIC categories: one naming a DECISIVE category is reported as
`allow-file`, because it would hide every later broken reference in the file
along with the one it was written for.
"""
from __future__ import annotations

import argparse
import fnmatch
import hashlib
import html
import json
import os
import re
import subprocess
import sys
import unicodedata
from collections import defaultdict
from dataclasses import dataclass, field
from datetime import date
from urllib.parse import unquote

VENDORED_FROM = "dolquis/agent-ops:scripts/docs-lint.py"

CONFIG_NAMES = (".docs-lint.toml", ".docs-lint.json")

DECISIVE = ("link", "path", "section", "index", "mirror", "heading-state",
            "line-ref", "config", "dead-allow", "decisions")
HEURISTIC = ("status", "frontmatter", "allow-file")
ALL_CATEGORIES = DECISIVE + HEURISTIC

# Fallback only: the file list normally comes from `git ls-files`, so .gitignore
# already excludes dependency and build trees and no repo has to enumerate them.
FALLBACK_EXCLUDE = [
    ".git", "node_modules", ".venv", "venv", "__pycache__", "target", "dist",
    "build", ".build", ".next", "vendor", "third_party", "coverage", "Pods",
]

# Files and directories governed by the prose checks (status / heading-state /
# line-ref / frontmatter / path). Link, section and mirror run over the whole
# repo instead: a reference to something that does not exist is worth catching
# wherever it is. `path` is the exception among the reference checks because a
# back-quoted path is only a claim about *this* repo in its own docs; shared
# skills and templates quote the paths of the repos they are vendored into.
DEFAULT_PROSE_ROOTS = [
    "README.md", "README.ja.md", "AGENTS.md", "CLAUDE.md", "ROADMAP.md",
    "docs", "plans",
]

# Genres that are past records by construction. Exempting them by genre beats
# making every repo enumerate its own files, and beats sprinkling `lint:allow`
# through documents nobody should be editing any more.
DEFAULT_PROSE_EXEMPT = [
    "**/archive/**", "**/decisions/**", "**/decisions.md", "**/DECISION_LOG.md",
    "**/decision-log.md", "**/linear-conventions.md", "**/CHANGELOG.md",
]
# `linear-conventions.md` is exempt only up to its first `## 13.` heading:
# §1–§12 are the shared core, edited in agent-ops alone, while §13 holds the
# repo's own values and is read like any other living document.
LINEAR_CONVENTIONS_EXEMPT = "**/linear-conventions.md"
LINEAR_CONVENTIONS_DELTA_RE = re.compile(r"## 13\.")

DEFAULT_LINE_REF_EXTENSIONS = [
    "c", "cc", "cpp", "cs", "go", "h", "hpp", "js", "jsx", "kt", "m", "mm",
    "php", "ps1", "py", "rb", "rs", "sh", "swift", "ts", "tsx",
]

# --- status vocabulary (this script is the only place it is defined) ---------
# Strong words assert a current state on their own; a reader has no way to tell
# when they stopped being true.
STATUS_WORDS_STRONG = [
    "現状", "現時点", "実装済み", "未実装", "対応済み", "着手済み", "着手前",
    "完了済み", "完了している", "完了しました", "残作業", "残課題", "未検証",
    "暫定", "TODO", "FIXME",
]
# Weak words have common legitimate uses ("現行の開発対象は Windows 版"), so on
# their own they are noise. They become a finding next to an Issue or PR
# reference, because that combination is the signature of a document mirroring
# the tracker — which is the duplication the conventions forbid.
STATUS_WORDS_WEAK = [
    "現行", "当面", "未定", "未確定", "完了後", "既知の未確定",
    "待ち）", "待ちである",
]

# --- heading-state -----------------------------------------------------------
# A heading may not assert progress. Bare 完了 is excluded when it introduces a
# *definition* (完了条件 / 完了基準 / DoD), which is what a roadmap heading
# should contain. `DONE` is matched case-sensitively so "Definition of Done"
# and "Done criteria" — both definitions — stay clear.
HEADING_PROGRESS_RE = re.compile(
    r"[✅✔☑🟢🟩]"
    r"|実装済み|対応済み|完了済み|着手済み|導入済み|移行済み|廃止済み"
    r"|未実装|未着手|未対応"
    r"|着手中|実装中|作業中|調査中|検討中|一部着手|保留中"
    r"|完了(?!条件|基準|要件|定義|判定|後|時|の)"
    r"|\bDONE\b|\bWIP\b|\bTBD\b"
)
HEADING_SNAPSHOT_RE = re.compile(
    r"\d{4}-\d{2}-\d{2}\s*時点|as of\s+\d{4}-\d{2}-\d{2}", re.I)
# 「進捗管理」「進捗反映」 name a practice, which a heading may introduce;
# a bare 「進捗」 names the present.
HEADING_CURRENT_RE = re.compile(r"現状|現況|概況|進捗(?!管理|反映|報告|の管理)")
# Decision provenance — when and where something was settled — belongs to the
# decision log; a heading that names it keeps reporting it after the decision
# moves. Only the annotation form counts: 確定 inside brackets, 確定済み /
# 確定済, or 確定 after an Issue / date. A bare 確定 is left alone because it
# also names definitions and domain terms (確定条件, 部分確定, 係数の確定, the
# IME's 確定 key). After an ID joined by で, 確定 counts unless it opens a
# compound. Joined by a space or a colon, it counts only where the heading (or
# a trailing comment such as lint:allow), a bracket or a separator ends it: a
# particle after it names the IME term (REQ-01 確定と学習, FR-05 確定の取り消し). ・ enumerates terms (変換・確定)
# on either side of 確定, so it separates nothing. A bare Issue number is not
# matched either: requirement IDs share its shape.
HEADING_DATE_PATTERN = (
    r"(?<![\d-])(?:19|20)\d{2}-(?:0[1-9]|1[0-2])(?:-\d{2})?(?![\d-])")
HEADING_ID_OR_DATE_PATTERN = (
    r"(?:(?<![A-Za-z0-9])[A-Z]{2,5}-\d{1,6}|" + HEADING_DATE_PATTERN + ")")
HEADING_DECIDED_RE = re.compile(
    r"確定済み?"
    r"|[（(\[［【][^（）()\[\]［］【】]*?(?<!部分)(?<!の)(?<!・)確定(?:済み?|版)?\s*"
    r"(?:[/／、,:：\s][^（）()\[\]［］【】]*)?[）)\]］】]"
    r"|" + HEADING_ID_OR_DATE_PATTERN + r"\s*で\s*"
    r"確定(?:済み?|版)?(?![\u3005\u4e00-\u9fff\u30a0-\u30ff])"
    r"|" + HEADING_ID_OR_DATE_PATTERN + r"\s*[:：]?\s*確定(?:済み?|版)?"
    r"(?=\s*(?:$|<!--|[）)\]］】/／、,:：]))")
# （新規）（改訂） mark a change against an earlier version of the document —
# a changelog entry living in the skeleton. 改訂履歴 / 新規作成 name sections
# and stay clear because the word has to stand alone between brackets or
# slashes. ・ is not a separator here: 新規・既存 enumerates a domain pair.
# The brackets are the same set as for 確定 above; 改定 is 改訂's variant.
HEADING_REVISION_RE = re.compile(
    r"[（(\[［【/／]\s*(新規|改訂|改定)\s*(?=[）)\]］】/／:：])")
# A year-month or full date in a heading stamps it with a point in time. The
# year is 1900–2099, so a code such as 0001-01 is not read as a date.
HEADING_DATE_RE = re.compile(HEADING_DATE_PATTERN)
# What makes a line an ATX heading: a run of at most six # and then a space or
# the end of the line. `#45 は…` is a paragraph.
HEADING_LINE_RE = re.compile(r"#{1,6}(?:[ \t]|$)")
# A link destination is not displayed, so a date in it stamps nothing.
LINK_DESTINATION_RE = re.compile(r"\]\([^)]*\)")
DATE_RE = re.compile(r"(\d{4})-(\d{2})-(\d{2})")

# --- frontmatter -------------------------------------------------------------
# Front matter keys that record a document's state or freshness. Whatever the
# value — even status: living — the key invites an update nobody makes, and the
# tracker and git already hold both. `version`, `date`, `created_at` and
# `reviewed_at` are left out: identity or a fixed past event, not a state.
FRONTMATTER_STATE_KEYS = ("status", "updated_at", "last_updated")
FRONTMATTER_KEY_RE = re.compile(r"^([\"']?)([A-Za-z_][\w-]*)\1[ \t]*:")

# A date makes a prose line a record of a past fact, which §7.2 permits.
# Deliberately dates only: `#\d+` appears too freely in repo docs to carry that
# meaning, and an issue reference means the opposite (see ISSUE_REF_RE).
DATED_RECORD_RE = re.compile(r"\d{4}-\d{2}-\d{2}")
ISSUE_REF_RE = re.compile(r"\b[A-Z]{2,5}-\d{1,6}\b|#\d{1,6}\b|/(?:issues|pull)/\d+")

# Decision logs are frozen: a `## Update` beyond the allowance a repo froze in
# its config is a decision edited in place. `## Updated Specs` lists the specs a
# decision changed, and each of them must name the log back.
UPDATE_HEADING_RE = re.compile(r"^##[ \t]+Update\b")
UPDATED_SPECS_RE = re.compile(r"^##[ \t]+Updated Specs[ \t]*$")
H1_OR_H2_RE = re.compile(r"^#{1,2}(?:[ \t]|$)")

COUNT_RE = re.compile(r"\d+\s*件中\s*\d+|全\s*\d+\s*(?:種|個|件)")
# Any indentation, not CommonMark's 0-3 spaces: a fence nested in a list item is
# indented further and is still code, so a `# comment` inside it is no heading.
FENCE_RE = re.compile(r"^[ \t]*(`{3,}|~{3,})")
ALLOW_RE = re.compile(r"<!--\s*lint:allow\s+([\w,\s-]+?)\s*-->")
ALLOW_FILE_RE = re.compile(r"<!--\s*lint:allow-file\s+([\w,\s-]+?)\s*-->")
MD_LINK_RE = re.compile(r"!?\[[^\]]*\]\(([^)\s]+)\)")
SECTION_REF_RE = re.compile(
    r"([A-Za-z0-9_./-]+\.md)[`\)\]]*\s*(?:の\s*)?§\s*"
    r"([0-9]+(?:[.-][0-9]+)*|[A-Z]+-?[0-9]+(?:-[0-9]+)*)")
HEADING_NUM_RE = re.compile(r"^#+\s*(?:§\s*)?([0-9]+(?:[.-][0-9]+)*)[.．\s:：]")
HEADING_TAG_RE = re.compile(r"^#+\s*(?:§\s*)?([A-Z]+-?[0-9]+(?:-[A-Z0-9]+)*)\b")
# A numbered bold list item (`- **6.4.7 名前**`) is how some specs number units
# too small for a heading. Two or more parts only: `**1 件**` is no section.
BOLD_ITEM_NUM_RE = re.compile(
    r"^\s*(?:[-*+]|\d+[.)])\s+\*\*§?\s*([0-9]+(?:[.-][0-9]+)+)(?=[.．\s:：（(）)、，,*])")
# Every `§N`, for the references SECTION_REF_RE does not see on its own.
SECTION_SIGN_RE = re.compile(r"§\s*([0-9]+(?:[.-][0-9]+)*|[A-Z]+-?[0-9]+(?:-[0-9]+)*)")
# The text before a `§` ends in `<file>.md`: SECTION_REF_RE's own reference.
SECTION_MD_BEFORE_RE = re.compile(r"([A-Za-z0-9_./-]+\.md)[`\)\]]*\s*(?:の\s*)?$")
# The text before a `§` ends in a name (`S3`, `文書04`, `app-profile-spec`,
# `RQ-008 設計書の`): a candidate for a document's file name without `.md`.
# Not the number of a `§` just before (`§3 §4`) nor a list marker (`1. §3`):
# the name may not follow `§` or end in `.`. A `§` and a space before the
# name (`§ 1 の §2`) is _section_head's to rule out.
SECTION_NAME_BEFORE_RE = re.compile(
    r"(?<![A-Za-z0-9_./§-])([A-Za-z0-9](?:[A-Za-z0-9_./-]*[A-Za-z0-9_])?)`?"
    r"(?:\s*(?:spec|設計書|仕様書|文書))?\s*(?:の\s*)?$")
# What joins one `§` to the next in a list or range (`§3、§4.2`, `§4/§5.2`,
# `§2.8〜§2.11`), optionally after a short parenthetical (`§3（概要）、§4`).
SECTION_JOINER_RE = re.compile(
    r"(?:\s*[（(][^（）()]{0,40}[）)])?\s*(?:[、,，/／・〜~～]|と|および|及び|または|又は)\s*")
# A code span in prose; `path` reads the ones naming a repo path.
CODE_SPAN_RE = re.compile(r"(?<!`)`([^`\n]+)`(?!`)")
# Spans that are commands, placeholders, globs or elisions, not path claims.
PATH_NOT_A_CLAIM_RE = re.compile(r"[\s<>{}$%*?\\|\"'(…]|\.\.\.|://")
# A trailing `:12`, `:12-20` or `#anchor` locates within the file.
PATH_LOCATOR_RE = re.compile(r"(?::\d+(?:[-:,]\d+)*|#.*)$")
# Anchor collection for `#fragment` links. Deliberately loose: a heading missed
# here turns a correct link into a DECISIVE finding, while an extra anchor can
# only hide a broken one. So headings inside quotes and list items count too.
ATX_HEADING_RE = re.compile(
    r"^[ \t]*(?:>[ \t]*)*(?:(?:[-*+]|\d{1,9}[.)])[ \t]+)?#{1,6}(?:[ \t]+(.*?))?[ \t]*$")
SETEXT_UNDERLINE_RE = re.compile(r"^ {0,3}(?:=+|-+)[ \t]*$")
HTML_ANCHOR_RE = re.compile(r"<[A-Za-z][^>]*?\s(?:id|name)\s*=\s*[\"']([^\"']+)[\"']")
# Only real tags and autolinks: `A <-> B` and `x < y > z` are text on GitHub.
HTML_TAG_RE = re.compile(r"<[A-Za-z/!?][^>]*>")
AUTOLINK_RE = re.compile(r"<([A-Za-z][A-Za-z0-9+.-]{1,31}:[^\s<>]*|[^\s<>@]+@[^\s<>]+)>")
# `_x_` / `__x__` is emphasis only at word edges (GFM); snake_case stays literal.
UNDERSCORE_EMPHASIS_RE = re.compile(r"(?<![^\W_])(__?)(?=\S)(.+?)(?<=\S)\1(?![^\W_])")
# Symbols github-slugger keeps because Unicode counts them Alphabetic: circled
# and squared Latin letters (Other_Alphabetic, general category So).
ALPHABETIC_SYMBOLS = ((0x24B6, 0x24E9), (0x1F130, 0x1F149), (0x1F150, 0x1F169),
                      (0x1F170, 0x1F189))


def posix(path: str) -> str:
    """Repo-relative paths stay `/`-separated (os.sep is `\\` on Windows)."""
    return path.replace(os.sep, "/")


@dataclass
class Finding:
    category: str
    file: str
    line: int
    message: str

    @property
    def tier(self) -> str:
        return "decisive" if self.category in DECISIVE else "heuristic"


@dataclass
class Config:
    root: str
    path: str = ""
    configured: set = field(default_factory=set)
    prose_roots: list = field(default_factory=lambda: list(DEFAULT_PROSE_ROOTS))
    prose_exempt: list = field(default_factory=lambda: list(DEFAULT_PROSE_EXEMPT))
    remove_words: list = field(default_factory=list)
    line_ref_extensions: list = field(default_factory=lambda: list(DEFAULT_LINE_REF_EXTENSIONS))
    index_file: str = ""
    index_covers: list = field(default_factory=list)
    mirror_claude_only: list = field(default_factory=list)
    mirror_allow_single_tree: bool = False
    heading_state_grace_days: int = 0
    extra_text_files: list = field(default_factory=list)
    fallback_exclude: list = field(default_factory=lambda: list(FALLBACK_EXCLUDE))
    decisions_dir: str = ""
    decisions_index: str = ""
    decisions_update_allowance: dict = field(default_factory=dict)


def load_config(root: str) -> Config:
    """Read `.docs-lint.toml` (or `.docs-lint.json`) if present.

    Every field has a working default, so a repo adopts the checks first and
    tunes them once it has seen its own baseline. Note what is *not*
    configurable: the status vocabulary can be narrowed (`remove_words`) but not
    extended. Per-repo word lists would drift into nine private dialects of the
    same rule; new vocabulary belongs here, once, for everyone.
    """
    cfg = Config(root=root)
    data: dict = {}
    for name in CONFIG_NAMES:
        path = os.path.join(root, name)
        if not os.path.exists(path):
            continue
        cfg.path = name
        if name.endswith(".toml"):
            try:
                import tomllib
            except ModuleNotFoundError:
                sys.stderr.write(
                    "warning: %s found but tomllib needs Python 3.11+; using "
                    "defaults. Rename it to .docs-lint.json to configure on an "
                    "older interpreter.\n" % name)
                cfg.path = ""
                break
            with open(path, "rb") as handle:
                data = tomllib.load(handle)
        else:
            with open(path, encoding="utf-8") as handle:
                data = json.load(handle)
        break

    scan = data.get("scan", {})
    if "prose_roots" in scan:
        cfg.configured.add("scan.prose_roots")
    cfg.prose_roots = scan.get("prose_roots", cfg.prose_roots)
    cfg.extra_text_files = scan.get("extra_text_files", [])
    cfg.fallback_exclude = sorted(set(cfg.fallback_exclude) | set(scan.get("exclude", [])))

    status = data.get("status", {})
    cfg.prose_exempt = sorted(set(cfg.prose_exempt) | set(status.get("exempt", [])))
    cfg.remove_words = status.get("remove_words", [])

    cfg.heading_state_grace_days = data.get("heading_state", {}).get("grace_days", 0)
    cfg.line_ref_extensions = data.get("line_ref", {}).get(
        "extensions", cfg.line_ref_extensions)

    index = data.get("index", {})
    cfg.index_file = index.get("file", "")
    cfg.index_covers = index.get("covers", [])
    mirror = data.get("mirror", {})
    cfg.mirror_claude_only = mirror.get("claude_only", [])
    cfg.mirror_allow_single_tree = mirror.get("allow_single_tree", False)
    decisions = data.get("decisions", {})
    if decisions.get("dir"):
        cfg.decisions_dir = posix(os.path.normpath(decisions["dir"]))
    if decisions.get("index") or cfg.decisions_dir:
        cfg.decisions_index = posix(os.path.normpath(
            decisions.get("index") or cfg.decisions_dir + "/README.md"))
    cfg.decisions_update_allowance = decisions.get("update_allowance", {})
    return cfg


def find_root(start: str) -> str:
    """Walk up for a config file, else the git root, else the starting dir."""
    current = os.path.abspath(start)
    while True:
        for name in CONFIG_NAMES + (".git",):
            if os.path.exists(os.path.join(current, name)):
                return current
        parent = os.path.dirname(current)
        if parent == current:
            return os.path.abspath(start)
        current = parent


def git_markdown_files(root: str) -> list:
    """Tracked and untracked-but-not-ignored Markdown, straight from git.

    Using git means .gitignore already answers "is this our file", so no repo
    has to hand-maintain a list of dependency directories to skip — a list that
    would itself go stale the first time a toolchain changed.
    """
    try:
        out = subprocess.run(
            ["git", "-C", root, "ls-files", "--cached", "--others",
             "--exclude-standard", "-z", "*.md"],
            capture_output=True, check=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return []
    return sorted(p for p in out.stdout.decode("utf-8", "replace").split("\0") if p)


def git_top_directories(root: str):
    """Top-level directories holding a tracked or untracked-but-not-ignored file.

    None outside git: without the file list a back-quoted path cannot be told
    apart from a word with a slash in it, so `path` does not guess.
    """
    try:
        out = subprocess.run(
            ["git", "-C", root, "ls-files", "--cached", "--others",
             "--exclude-standard", "-z"],
            capture_output=True, check=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    return {p.split("/", 1)[0]
            for p in out.stdout.decode("utf-8", "replace").split("\0") if "/" in p}


def _check_ignore(root: str, queries: list):
    """The queries the repo's .gitignore files cover, or None when git fails.

    Only .gitignore counts. The global excludes file and .git/info/exclude
    differ from one machine to the next, so a path they hide would pass
    locally and be reported in CI. An empty `core.excludesFile` switches the
    global file off (the XDG default included); a match from info/exclude is
    dropped by its source.

    Read through `--verbose` so the matching pattern can be vetted too: a
    blank line of a CRLF .gitignore (a Windows checkout) matches every path
    ending in `/` there, and a `!negation` is listed although it un-ignores.
    """
    try:
        done = subprocess.run(
            ["git", "-C", root, "-c", "core.excludesFile=", "check-ignore",
             "--no-index", "--verbose", "--stdin", "-z"],
            input="\0".join(queries).encode("utf-8"), capture_output=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    # Exit 1 only means nothing matched; anything else is git failing.
    if done.returncode not in (0, 1):
        return None
    # -z -v: source, line number, pattern, path, each NUL-terminated.
    fields = done.stdout.decode("utf-8", "replace").split("\0")
    return {fields[i + 3] for i in range(0, len(fields) - 3, 4)
            if os.path.basename(fields[i]) == ".gitignore"
            and fields[i + 2].strip() and not fields[i + 2].startswith("!")}


def git_ignored(root: str, paths: list) -> set:
    """The paths .gitignore covers, asked of git in one batch.

    A missing directory written without its slash (`out/build`) matches a
    directory-only `out/build/` pattern only when asked as `out/build/`, so both
    spellings are asked. A probe file below the path would not do: `.*` in a
    .gitignore matches any dot-named probe and would hide every missing path.
    Git rejects the whole batch over one bad path (one beyond a symlink), so a
    rejected batch is asked again path by path.
    """
    queries = sorted({q for p in paths for q in (p, p.rstrip("/") + "/")})
    if not queries:
        return set()
    hits = _check_ignore(root, queries)
    if hits is None:
        hits = set()
        for query in queries:
            one = _check_ignore(root, [query])
            if one is None:
                sys.stderr.write("warning: git check-ignore failed on %s; "
                                 "treated as not ignored\n" % query)
            else:
                hits |= one
    return {p for p in paths if p in hits or p.rstrip("/") + "/" in hits}


def walk_markdown_files(root: str, exclude: list) -> list:
    excluded = set(exclude)
    out = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in excluded]
        rel_dir = os.path.relpath(dirpath, root)
        rel_dir = "" if rel_dir == "." else rel_dir + "/"
        for name in filenames:
            if name.endswith(".md"):
                out.append(posix(os.path.normpath(rel_dir + name)))
    return sorted(out)


class Linter:
    def __init__(self, cfg: Config):
        self.cfg = cfg
        self.findings: list = []
        self._lines: dict = {}
        self._fenced: dict = {}
        # (file, line0, category) actually suppressed by an allow comment.
        self._allow_used: set = set()
        # (file, category) actually suppressed by a lint:allow-file.
        self._allow_file_used: set = set()
        self._allow_seen: set = set()
        # Two things `git ls-files` does that would otherwise corrupt the run:
        #
        # `--cached` still lists a tracked file deleted from the worktree whose
        # deletion is not staged yet — a normal state midway through removing a
        # document. Reading it would abort the whole run.
        #
        # During an unresolved merge it lists a conflicted file once per stage,
        # so every finding in that file would be counted two or three times and
        # `--baseline` would report growth that does not exist.
        #
        # Both are handled once, here, rather than guarded at each of the
        # half-dozen places that open a file. `dict.fromkeys` keeps the order.
        self.md_files = list(dict.fromkeys(
            f for f in (git_markdown_files(cfg.root)
                        or walk_markdown_files(cfg.root, cfg.fallback_exclude))
            if os.path.exists(os.path.join(cfg.root, f))))
        self.prose_files = [f for f in self.md_files if self.is_prose(f)]
        self.prose_files += [f for f in dict.fromkeys(cfg.extra_text_files)
                             if os.path.exists(os.path.join(cfg.root, f))
                             and f not in self.md_files]
        self._md_set = set(self.md_files)
        self._anchors: dict = {}
        self._prose_start: dict = {}
        # Categories asked for but not checked (path outside git): their allow
        # comments suppress nothing in this run and are not dead for it.
        self._unchecked: set = set()

    # -- infrastructure -------------------------------------------------------

    def add(self, category: str, file: str, line: int, message: str) -> None:
        self.findings.append(Finding(category, file, line, message))

    def fenced(self, relpath: str) -> set:
        """Line indices inside ``` or ~~~ fences, fence lines included.

        A fence closes only on the same character at least as long as the
        opener, with nothing after it, so a ```` block can quote a ``` one and
        a ```js line inside a block is content, not its end.

        Documentation *about* these checks quotes the allow comments as
        examples. Without this the tool reads its own manual as a pile of
        suppressions — and then reports them as dead. Prose in backticks is
        skipped for the same reason.
        """
        if relpath not in self._fenced:
            out, opener = set(), None
            for i, line in enumerate(self.lines(relpath)):
                match = FENCE_RE.match(line)
                if match:
                    delim, rest = match.group(1), line[match.end():]
                    if opener is None:
                        # A backtick fence's info string holds no backtick
                        # (CommonMark), so "```ls``` を実行する" is inline code.
                        if not (delim[0] == "`" and "`" in rest):
                            opener = delim
                            out.add(i)
                        continue
                    if (delim[0] == opener[0] and len(delim) >= len(opener)
                            and not rest.strip()):
                        opener = None
                        out.add(i)
                        continue
                if opener is not None:
                    out.add(i)
            self._fenced[relpath] = out
        return self._fenced[relpath]

    @staticmethod
    def _in_code_span(line: str, pos: int) -> bool:
        return line.count("`", 0, pos) % 2 == 1

    def _real_allow(self, relpath: str, idx0: int):
        """The allow comment on this line, if it is a real one."""
        if idx0 in self.fenced(relpath):
            return None
        line = self.lines(relpath)[idx0]
        match = ALLOW_RE.search(line)
        if not match or self._in_code_span(line, match.start()):
            return None
        return match

    def lines(self, relpath: str) -> list:
        if relpath not in self._lines:
            with open(os.path.join(self.cfg.root, relpath),
                      encoding="utf-8", errors="replace") as handle:
                self._lines[relpath] = handle.readlines()
        return self._lines[relpath]

    def is_prose(self, relpath: str) -> bool:
        return any(relpath == root or relpath.startswith(root.rstrip("/") + "/")
                   for root in self.cfg.prose_roots)

    def is_prose_exempt(self, relpath: str) -> bool:
        return any(fnmatch.fnmatch(relpath, pat) for pat in self.cfg.prose_exempt)

    def prose_start(self, relpath: str):
        """First line index the prose checks read, or None for a whole exempt file.

        Only `linear-conventions.md` is exempt in part: up to its first
        `## 13.` heading outside a fence, or wholly when it has none or another
        exemption (an archive) also covers it. Whether a file needs an index
        entry is still `is_prose_exempt`'s to say.
        """
        if relpath not in self._prose_start:
            start = 0
            if self.is_prose_exempt(relpath):
                start = None
                if not any(fnmatch.fnmatch(relpath, pat) for pat in self.cfg.prose_exempt
                           if pat != LINEAR_CONVENTIONS_EXEMPT):
                    fenced = self.fenced(relpath)
                    start = next((i for i, line in enumerate(self.lines(relpath))
                                  if i not in fenced
                                  and LINEAR_CONVENTIONS_DELTA_RE.match(line)), None)
            self._prose_start[relpath] = start
        return self._prose_start[relpath]

    def _allow_file_comments(self, relpath: str):
        """(line index, categories) of each real allow-file in the first 20 lines."""
        fenced = self.fenced(relpath)
        for i, line in enumerate(self.lines(relpath)[:20]):
            match = ALLOW_FILE_RE.search(line)
            if match and i not in fenced and not self._in_code_span(line, match.start()):
                yield i, [c.strip() for c in match.group(1).split(",")]

    def file_allows(self, relpath: str) -> set:
        return {c for _, cats in self._allow_file_comments(relpath) for c in cats}

    def exempt(self, relpath: str, idx0: int, category: str, file_allows: set) -> bool:
        """True when an allow comment covers this finding, recording the use."""
        if category in file_allows:
            self._allow_file_used.add((relpath, category))
            return True
        for i in (idx0, idx0 - 1):
            if not 0 <= i < len(self.lines(relpath)):
                continue
            match = self._real_allow(relpath, i)
            if match and category in {c.strip() for c in match.group(1).split(",")}:
                self._allow_used.add((relpath, i, category))
                return True
        return False

    # -- checks ---------------------------------------------------------------

    def check_config(self) -> None:
        """A setting naming a path that no longer exists silently stops working."""
        if not self.cfg.path:
            return
        # Only settings the config file actually names are checked. The
        # defaults deliberately list paths many repos do not have (no AGENTS.md,
        # no plans/); reporting those would make the check noise on day one.
        checks = [("index.file", [self.cfg.index_file] if self.cfg.index_file else []),
                  ("index.covers", self.cfg.index_covers),
                  ("scan.prose_roots", self.cfg.prose_roots
                   if "scan.prose_roots" in self.cfg.configured else []),
                  ("scan.extra_text_files", self.cfg.extra_text_files),
                  ("decisions.dir", [self.cfg.decisions_dir]),
                  ("decisions.index", [self.cfg.decisions_index])]
        for key, values in checks:
            for value in values:
                if value and not os.path.exists(os.path.join(self.cfg.root, value)):
                    self.add("config", self.cfg.path, 1,
                             "設定 %s が存在しないパスを指している: %s" % (key, value))
        if self.cfg.decisions_dir and os.path.isfile(
                os.path.join(self.cfg.root, self.cfg.decisions_dir)):
            self.add("config", self.cfg.path, 1,
                     "設定 decisions.dir がディレクトリでない: %s" % self.cfg.decisions_dir)
        skills_dir = os.path.join(self.cfg.root, ".claude/skills")
        for name in self.cfg.mirror_claude_only:
            if not os.path.isdir(os.path.join(skills_dir, name)):
                self.add("config", self.cfg.path, 1,
                         "設定 mirror.claude_only が存在しないスキルを指している: %s" % name)
        allowance = self.cfg.decisions_update_allowance
        if not isinstance(allowance, dict):
            self.add("config", self.cfg.path, 1,
                     "設定 decisions.update_allowance がログごとの表でない")
            return
        if not self.cfg.decisions_dir:
            for key, value in (("index", self.cfg.decisions_index),
                               ("update_allowance", allowance)):
                if value:
                    self.add("config", self.cfg.path, 1,
                             "設定 decisions.dir が無いので decisions.%s が効かない" % key)
            return
        logs = set(self._decision_logs())
        for log, keys in sorted(self._allowance_keys(allowance).items()):
            if len(keys) > 1:
                self.add("config", self.cfg.path, 1,
                         "設定 decisions.update_allowance の %s が同じログ %s を指している"
                         % ("、".join(keys), log))
        for key, value in sorted(allowance.items()):
            if not _is_count(value):
                self.add("config", self.cfg.path, 1,
                         "設定 decisions.update_allowance の値が 0 以上の整数でない: %s" % key)
            elif posix(os.path.normpath(os.path.join(self.cfg.decisions_dir, key))) not in logs:
                self.add("config", self.cfg.path, 1,
                         "設定 decisions.update_allowance が存在しないログを指している: %s" % key)

    def check_links(self) -> None:
        for relpath in self.md_files + self.cfg.extra_text_files:
            if not os.path.exists(os.path.join(self.cfg.root, relpath)):
                continue
            allows = self.file_allows(relpath)
            fenced = self.fenced(relpath)
            for i, line in enumerate(self.lines(relpath)):
                # Documentation that *shows* Markdown — a fenced sample, an
                # inline `[label](path.md)` — is not linking anywhere, and
                # Markdown does not render it as a link either. Treating the
                # example as live would put a DECISIVE finding on a document
                # that is correct, which is the fastest way to lose a gate.
                if i in fenced:
                    continue
                for match in MD_LINK_RE.finditer(line):
                    if self._in_code_span(line, match.start()):
                        continue
                    target = match.group(1)
                    if target.startswith(("http://", "https://", "mailto:", "tel:", "<", "//")):
                        continue
                    path, _, fragment = target.partition("#")
                    anchor_file = relpath
                    if path:
                        resolved = _resolve_link(relpath, path)
                        if (_leaves_repo(resolved)
                                or not os.path.exists(os.path.join(self.cfg.root, resolved))):
                            if not self.exempt(relpath, i, "link", allows):
                                self.add("link", relpath, i + 1, "リンク切れ: %s" % target)
                            continue
                        anchor_file = posix(resolved)
                    if not self._fragment_missing(relpath, i, anchor_file, fragment):
                        continue
                    if self.exempt(relpath, i, "link", allows):
                        continue
                    self.add("link", relpath, i + 1,
                             "リンク先に見出し・アンカーが無い: %s" % target)

    def _fragment_missing(self, source: str, idx0: int, anchor_file: str,
                          fragment: str) -> bool:
        """True when `#fragment` names nothing in a Markdown file of this repo.

        Only what can be judged offline is judged: URLs, non-Markdown targets
        (a code file's `#L10` is line-ref's business), directories and paths
        leaving the repo are left alone. So are fragments written in frozen
        records — they cite headings as they stood, and the section check
        already declines to make anyone rewrite history for that.
        """
        if not fragment or anchor_file not in self._md_set:
            return False
        start = self.prose_start(source)
        if start is None or idx0 < start:
            return False
        wanted = unquote(fragment).lower()
        if wanted.startswith("user-content-"):
            wanted = wanted[len("user-content-"):]
        # HTML resolves `#top` to the top of the page when nothing is named so.
        return wanted != "top" and wanted not in self.anchors(anchor_file)

    def anchors(self, relpath: str) -> set:
        """Lower-cased fragments a Markdown file answers to on GitHub.

        Heading slugs follow github-slugger, duplicates numbered `-1`, `-2` in
        document order, plus explicit `id=` / `name=` attributes on HTML tags.
        Headings in fences and front matter are not headings.
        """
        if relpath not in self._anchors:
            lines = self.lines(relpath)
            fenced = self.fenced(relpath)
            skip = set(fenced) | front_matter_lines(lines)
            found: set = set()
            occurrences: dict = {}
            for i, line in enumerate(lines):
                if i in skip:
                    continue
                found.update(m.group(1).lower() for m in HTML_ANCHOR_RE.finditer(line))
                match = ATX_HEADING_RE.match(line)
                if match:
                    found.update(heading_slugs(match.group(1) or "", occurrences))
                elif (line.strip() and i + 1 < len(lines) and i + 1 not in skip
                      and SETEXT_UNDERLINE_RE.match(lines[i + 1])):
                    found.update(heading_slugs(line.strip(), occurrences))
            self._anchors[relpath] = found
        return self._anchors[relpath]

    def _headings(self) -> dict:
        """Section numbers and tags each Markdown file answers to.

        A `# 1. step` inside a shell sample or front matter is no heading, so it
        must not make a reference to a missing §1 look resolved.
        """
        heads: dict = {}
        for relpath in self.md_files:
            nums: set = set()
            lines = self.lines(relpath)
            skip = self.fenced(relpath) | front_matter_lines(lines)
            for i, line in enumerate(lines):
                if i in skip:
                    continue
                match = HEADING_NUM_RE.match(line) or BOLD_ITEM_NUM_RE.match(line)
                if match:
                    nums.add(match.group(1).replace("-", "."))
                match = HEADING_TAG_RE.match(line)
                if match:
                    nums.add(match.group(1))
            heads[relpath] = nums
        return heads

    @staticmethod
    def _section_exists(normalized: str, headings: set) -> bool:
        if normalized in headings:
            return True
        # A tag reference may name a *group*: "§P0" is satisfied by P0-1 … P0-5,
        # and "§P0-x" with a placeholder suffix reduces to the same reference.
        return any(h.startswith(normalized + "-") for h in headings)

    @staticmethod
    def _normalize_section(section: str) -> str:
        return section if re.match(r"^[A-Z]", section) else section.replace("-", ".")

    def _section_candidates(self, relpath: str, target: str) -> list:
        """Where `<target> §N` written in relpath may point, in order."""
        dir_roots = [r for r in self.cfg.prose_roots if not r.endswith(".md")]
        return [
            target,
            posix(os.path.normpath(os.path.join(os.path.dirname(relpath), target))),
        ] + [posix(os.path.normpath(os.path.join(root, os.path.basename(target))))
             for root in dir_roots]

    def _document_stems(self) -> dict:
        """Lower-cased file name without `.md` → the Markdown files bearing it.

        Skill trees are left out: they are vendored copies, and the `.claude` and
        `.agents` twins would make every skill document's name ambiguous.
        """
        stems: dict = defaultdict(list)
        for relpath in self.md_files:
            if relpath.startswith((".claude/", ".agents/")):
                continue
            stems[os.path.splitext(os.path.basename(relpath))[0].lower()].append(relpath)
        return stems

    @staticmethod
    def _infer_document(name: str, stems: dict):
        """The one document a bare name like `S3` or `app-profile` can mean.

        The name must be a file's whole stem or its leading part up to a `-`,
        `_` or `.` (`04` for `04-data-model.md`). Two candidates mean nothing:
        guessing between them would put a DECISIVE finding on a guess.
        """
        wanted = name.lower()
        hits = {f for stem, files in stems.items()
                if stem == wanted or (stem.startswith(wanted)
                                      and stem[len(wanted):len(wanted) + 1] in ("-", "_", "."))
                for f in files}
        return hits.pop() if len(hits) == 1 else None

    def check_sections(self) -> None:
        heads = self._headings()
        for relpath in self.md_files:
            allows = self.file_allows(relpath)
            fenced = self.fenced(relpath)
            for i, line in enumerate(self.lines(relpath)):
                if i in fenced:
                    continue
                for match in SECTION_REF_RE.finditer(line):
                    target, section = match.group(1), match.group(2)
                    normalized = self._normalize_section(section)
                    candidates = self._section_candidates(relpath, target)
                    if self.exempt(relpath, i, "section", allows):
                        continue
                    matched = next((c for c in candidates if c in heads), None)
                    if matched is None:
                        # Really a link check: a document nobody can open is
                        # worth reporting even from a frozen record.
                        if not any(os.path.exists(os.path.join(self.cfg.root, c))
                                   for c in candidates):
                            self.add("section", relpath, i + 1,
                                     "§ 参照先ファイルが存在しない: %s" % target)
                        continue
                    start = self.prose_start(relpath)
                    if start is None or i < start:
                        # Frozen records cite the living docs as they stood.
                        # Their section numbers are expected to drift, and
                        # editing them would rewrite history.
                        continue
                    if not self._section_exists(normalized, heads[matched]):
                        self.add("section", relpath, i + 1,
                                 "未解決の § 参照: %s §%s" % (target, section))
        self._check_implied_sections(heads)

    def _section_head(self, relpath: str, before: str, heads: dict, stems: dict) -> tuple:
        """(document, how, name as written) for a `§` that starts a reference."""
        named = SECTION_MD_BEFORE_RE.search(before)
        if named:
            candidates = self._section_candidates(relpath, named.group(1))
            return (next((c for c in candidates if c in heads), None), "explicit",
                    named.group(1))
        named = SECTION_NAME_BEFORE_RE.search(before)
        if named and not before[:named.start(1)].rstrip().endswith("§"):
            return self._infer_document(named.group(1), stems), "inferred", named.group(1)
        return None, None, ""

    def _check_implied_sections(self, heads: dict) -> None:
        """`§` references whose document is implied rather than written out.

        Two shapes, each resolved to exactly one document or not checked at all:
        a `§` continuing a list or range (`foo.md §3、§4`, `§2.8〜§2.11`) takes
        the document of the `§` before it, and a `§` after a name that is one
        document's file name without `.md` (`S3 §7.2`, `文書04 §13`) takes that
        document. A chain whose first `§` names no document stays unchecked.

        A bare `§N` naming no document is not read as this document's own
        section: in the product repos such a `§` mostly cited another document
        named a line or a paragraph earlier, so the guess would be wrong far
        more often than right.

        Only prose Markdown is read, as for `path`: shared skills and templates
        are vendored into product repos that cannot edit them, and frozen
        records are skipped as in the explicit check.
        """
        stems = self._document_stems()
        for relpath in self.prose_files:
            start = self.prose_start(relpath)
            if not relpath.endswith(".md") or start is None:
                continue
            lines = self.lines(relpath)
            allows = self.file_allows(relpath)
            skip = self.fenced(relpath) | front_matter_lines(lines) | set(range(start))
            for i, line in enumerate(lines):
                if i in skip or "§" not in line:
                    continue
                chain = None  # (document or None, end of the previous §)
                for match in SECTION_SIGN_RE.finditer(line):
                    if self._in_code_span(line, match.start()):
                        chain = None
                        continue
                    if chain and SECTION_JOINER_RE.fullmatch(line[chain[1]:match.start()]):
                        document, how, name = chain[0], "continued", ""
                    else:
                        document, how, name = self._section_head(
                            relpath, line[:match.start()], heads, stems)
                    chain = (document, match.end())
                    # An explicit `<file>.md §N` is the loop above's to report.
                    if document is None or how == "explicit":
                        continue
                    section = match.group(1)
                    if self._section_exists(self._normalize_section(section),
                                            heads[document]):
                        continue
                    if self.exempt(relpath, i, "section", allows):
                        continue
                    if how == "inferred":
                        message = "未解決の § 参照: %s §%s（%s を指すと推定）" % (
                            name, section, document)
                    else:
                        message = "未解決の § 参照: %s §%s（前の § から引き継いだ文書）" % (
                            document, section)
                    self.add("section", relpath, i + 1, message)

    def check_paths(self) -> None:
        """A back-quoted path in prose that names nothing in this repo.

        A code span counts as a path claim only when it starts with one of the
        repo's top-level directories (`scripts/foo.py`, `docs/spec/`), so a word
        with a slash in it (`and/or`, `owner/repo`) is never read as one, and a
        span holding a space, glob, placeholder, call or URL is a command or a
        pattern, not a claim. `file::symbol`, `file:12` and `file#anchor` are
        checked up to the file, and a path climbing with `..` is not judged.
        What .gitignore covers (build output, local state) may be absent; a
        file that does not exist yet takes `lint:allow path`.
        """
        tops = git_top_directories(self.cfg.root)
        if tops is None:
            sys.stderr.write("warning: not a git work tree or git failed; "
                             "path was not checked\n")
            self._unchecked.add("path")
            return
        missing = []  # (file, line index, span as written, path)
        for relpath in self.prose_files:
            start = self.prose_start(relpath)
            if not relpath.endswith(".md") or start is None:
                continue
            lines = self.lines(relpath)
            skip = self.fenced(relpath) | front_matter_lines(lines) | set(range(start))
            for i, line in enumerate(lines):
                if i in skip or "`" not in line:
                    continue
                for match in CODE_SPAN_RE.finditer(line):
                    written = match.group(1).strip()
                    if PATH_NOT_A_CLAIM_RE.search(written):
                        continue
                    path = PATH_LOCATOR_RE.sub("", written.split("::", 1)[0])
                    parts = path.split("/")
                    if len(parts) < 2 or parts[0] not in tops or ".." in parts:
                        continue
                    if not os.path.exists(os.path.join(self.cfg.root, path)):
                        missing.append((relpath, i, written, path))
        ignored = git_ignored(self.cfg.root, sorted({m[3] for m in missing}))
        for relpath, i, written, path in missing:
            if path in ignored or self.exempt(relpath, i, "path",
                                              self.file_allows(relpath)):
                continue
            self.add("path", relpath, i + 1, "存在しないパス: %s" % written)

    def check_index(self) -> None:
        """Every governed document must appear in the repo's docs index.

        An index that quietly falls behind is worse than none, because readers
        trust it to be the map. Repos with no index file skip this check.

        Covered directories are walked to any depth, and a document counts as
        indexed when the index names its path — relative to the index file
        (`design/x.md`) or to the repo (`docs/design/x.md`) — or links to a
        directory that contains it (`[design/](design/)`), which hands that
        subtree to the reader as one row. A bare file name would let every
        `README.md` pass on any mention.
        """
        index_file = self.cfg.index_file
        if not index_file:
            default = "docs/README.md"
            if os.path.exists(os.path.join(self.cfg.root, default)):
                index_file = default
        if not index_file or not os.path.exists(os.path.join(self.cfg.root, index_file)):
            return
        covers = self.cfg.index_covers or [
            r for r in self.cfg.prose_roots if not r.endswith(".md")]
        prefixes = [posix(os.path.normpath(c)) for c in covers]
        index_dir = os.path.dirname(index_file) or "."
        index_text = "".join(self.lines(index_file))
        rows = self._index_directory_rows(index_file, index_dir, prefixes)
        for rel in self.md_files:
            if not any(p == "." or rel.startswith(p + "/") for p in prefixes):
                continue
            if rel == index_file or self.is_prose_exempt(rel):
                continue
            if (_names_file(index_text, posix(os.path.relpath(rel, index_dir)))
                    or _names_file(index_text, rel)):
                continue
            if any(rel.startswith(d + "/") for d in rows):
                continue
            self.add("index", index_file, 1, "未索引: %s" % rel)

    def _index_directory_rows(self, index_file: str, index_dir: str,
                              prefixes: list) -> set:
        """Repo paths of the covered directories the index links to.

        Only a real link counts, so a sample in a fence or a code span does
        not. The link must land strictly below some covered directory, and not
        on the index's own directory or one of its parents (`./`, `../`):
        those would vouch for every document and switch the check off.
        """
        own = posix(os.path.normpath(index_dir))
        fenced = self.fenced(index_file)
        rows: set = set()
        for i, line in enumerate(self.lines(index_file)):
            if i in fenced:
                continue
            for match in MD_LINK_RE.finditer(line):
                if match.group(0).startswith("!") or self._in_code_span(line, match.start()):
                    continue
                target = match.group(1)
                if target.startswith(("http://", "https://", "mailto:", "tel:", "<", "//")):
                    continue
                path = target.partition("#")[0]
                if not path:
                    continue
                d = posix(_resolve_link(index_file, path))
                if d == "." or _leaves_repo(d):
                    continue
                if d == own or own.startswith(d + "/"):
                    continue
                if any(p == "." or d.startswith(p + "/") for p in prefixes):
                    rows.add(d)
        return rows

    def check_mirror(self) -> None:
        """`.claude/skills/` and `.agents/skills/` must carry the same guidance.

        Frontmatter may differ per harness; the body may not. A skill that tells
        Claude one thing and Codex another is a fork nobody declared.
        """
        claude_dir = os.path.join(self.cfg.root, ".claude/skills")
        agents_dir = os.path.join(self.cfg.root, ".agents/skills")
        has_claude, has_agents = os.path.isdir(claude_dir), os.path.isdir(agents_dir)
        if not (has_claude or has_agents):
            return
        if not (has_claude and has_agents):
            # Exactly one tree exists. Staying silent here would hide the very
            # state this check is for — a repo that adopted the skills for one
            # harness only. One finding for the missing root, not one per
            # skill: the fix is a single vendoring run, and N copies of the
            # same instruction would drown the rest of the report.
            if self.cfg.mirror_allow_single_tree:
                return
            missing = ".agents/skills" if has_claude else ".claude/skills"
            present = ".claude/skills" if has_claude else ".agents/skills"
            self.add("mirror", missing, 1,
                     "%s があるのに %s が無い（vendor-shared-skills.sh で配る。"
                     "片側だけで運用するなら mirror.allow_single_tree = true）"
                     % (present, missing))
            return
        claude_names = {n for n in os.listdir(claude_dir)
                        if os.path.isdir(os.path.join(claude_dir, n))}
        agents_names = {n for n in os.listdir(agents_dir)
                        if os.path.isdir(os.path.join(agents_dir, n))}
        claude_only = set(self.cfg.mirror_claude_only)
        for name in sorted(claude_names ^ agents_names):
            if name in claude_only:
                continue
            if name in claude_names:
                self.add("mirror", ".claude/skills/%s" % name, 1,
                         ".agents 側にスキルディレクトリが無い"
                         "（Claude 専用なら mirror.claude_only に登録する）")
            else:
                self.add("mirror", ".agents/skills/%s" % name, 1,
                         ".claude 側にスキルディレクトリが無い")
        for name in sorted(claude_names & agents_names):
            self._compare_skill_trees(name, os.path.join(claude_dir, name),
                                      os.path.join(agents_dir, name))

    def _compare_skill_trees(self, name: str, cdir: str, adir: str) -> None:
        cskill, askill = os.path.join(cdir, "SKILL.md"), os.path.join(adir, "SKILL.md")
        if os.path.exists(cskill) != os.path.exists(askill):
            # The harness without SKILL.md cannot load the skill at all.
            self.add("mirror", ".claude/skills/%s/SKILL.md" % name, 1,
                     "片方のツリーにのみ存在（%s 側に無い）"
                     % (".agents" if os.path.exists(cskill) else ".claude"))
        elif os.path.exists(cskill):
            if strip_frontmatter(read_text(cskill)) != strip_frontmatter(read_text(askill)):
                self.add("mirror", ".claude/skills/%s/SKILL.md" % name, 1,
                         "本文が .agents 側と不一致: %s" % name)
        for sub in ("references", "assets", "scripts"):
            csub, asub = os.path.join(cdir, sub), os.path.join(adir, sub)
            if not (os.path.isdir(csub) or os.path.isdir(asub)):
                continue
            cfiles = set(os.listdir(csub)) if os.path.isdir(csub) else set()
            afiles = set(os.listdir(asub)) if os.path.isdir(asub) else set()
            for fname in sorted(cfiles | afiles):
                cpath, apath = os.path.join(csub, fname), os.path.join(asub, fname)
                rel = ".claude/skills/%s/%s/%s" % (name, sub, fname)
                if os.path.isfile(cpath) != os.path.isfile(apath):
                    self.add("mirror", rel, 1, "片方のツリーにのみ存在")
                elif os.path.isfile(cpath) and read_text(cpath) != read_text(apath):
                    self.add("mirror", rel, 1, "本文が .agents 側と不一致")

    def check_heading_state(self) -> None:
        today = date.today()
        for relpath in self.prose_files:
            start = self.prose_start(relpath)
            if start is None:
                continue
            allows = self.file_allows(relpath)
            lines = self.lines(relpath)
            # A `#` line in front matter is a YAML comment, not a heading.
            skip = self.fenced(relpath) | front_matter_lines(lines) | set(range(start))
            for i, line in enumerate(lines):
                stripped = line.lstrip()
                if i in skip or not HEADING_LINE_RE.match(stripped):
                    continue
                reason = self._heading_state_reason(stripped, today)
                if reason and not self.exempt(relpath, i, "heading-state", allows):
                    self.add("heading-state", relpath, i + 1, reason)

    def _heading_state_reason(self, heading: str, today: date) -> str:
        snapshot = HEADING_SNAPSHOT_RE.search(heading)
        if snapshot:
            age = heading_age_days(heading, today)
            if age is None or age >= self.cfg.heading_state_grace_days:
                suffix = "（%d 日経過）" % age if age is not None else ""
                return "見出しが日付つきの現状スナップショット%s: 「%s」" % (
                    suffix, snapshot.group(0))
        current = HEADING_CURRENT_RE.search(heading)
        if current:
            return "見出しが現在の状態を名乗っている: 「%s」" % current.group(0)
        progress = HEADING_PROGRESS_RE.search(heading)
        if progress:
            return "見出しが進捗・完了を主張している: 「%s」" % progress.group(0)
        decided = HEADING_DECIDED_RE.search(heading)
        if decided:
            return "見出しが決定の経緯を名乗っている: 「%s」" % decided.group(0)
        revision = HEADING_REVISION_RE.search(heading)
        if revision:
            return "見出しが変更履歴の印を持つ: 「%s」" % revision.group(1)
        # A snapshot inside its grace period is the snapshot rule's to judge,
        # so only the dates outside it count here.
        dated = HEADING_DATE_RE.search(
            HEADING_SNAPSHOT_RE.sub(" ", LINK_DESTINATION_RE.sub("]", heading)))
        if dated:
            return "見出しが日付を持つ: 「%s」" % dated.group(0)
        return ""

    def check_frontmatter(self) -> None:
        for relpath in self.prose_files:
            start = self.prose_start(relpath)
            if start is None:
                continue
            lines = self.lines(relpath)
            block = {i for i in front_matter_lines(lines) if i >= start}
            if not block:
                continue
            allows = self.file_allows(relpath)
            for i in sorted(block):
                match = FRONTMATTER_KEY_RE.match(lines[i])
                if (not match or match.group(2).lower() not in FRONTMATTER_STATE_KEYS
                        or self.exempt(relpath, i, "frontmatter", allows)):
                    continue
                self.add("frontmatter", relpath, i + 1,
                         "frontmatter が状態・鮮度を持つ: %s" % match.group(2))

    def check_status_words(self) -> None:
        strong, weak = status_vocabulary(self.cfg.remove_words)
        if not (strong or weak):
            return
        strong_re = re.compile("|".join(re.escape(w) for w in strong)) if strong else None
        weak_re = re.compile("|".join(re.escape(w) for w in weak)) if weak else None
        for relpath in self.prose_files:
            start = self.prose_start(relpath)
            if start is None:
                continue
            allows = self.file_allows(relpath)
            for i, line in enumerate(self.lines(relpath)[start:], start):
                # A date makes the line a record of a past fact (§7.2).
                if DATED_RECORD_RE.search(line):
                    continue
                match = strong_re.search(line) if strong_re else None
                if not match and weak_re and ISSUE_REF_RE.search(line):
                    # A weak word beside an issue reference means this document
                    # is mirroring the tracker, which is the real problem.
                    match = weak_re.search(line)
                if not match or self.exempt(relpath, i, "status", allows):
                    continue
                self.add("status", relpath, i + 1,
                         "状態語の可能性: 「%s」" % match.group(0))

    def check_line_refs(self) -> None:
        if not self.cfg.line_ref_extensions:
            return
        ref_re = re.compile(r"`[\w./-]+\.(?:%s)(?::\d+(?:[-,]\d+)*)`"
                            % "|".join(re.escape(e) for e in self.cfg.line_ref_extensions))
        for relpath in self.prose_files:
            start = self.prose_start(relpath)
            if start is None:
                continue
            allows = self.file_allows(relpath)
            for i, line in enumerate(self.lines(relpath)[start:], start):
                hits = [m.group(0) for m in ref_re.finditer(line)]
                hits += [m.group(0) for m in COUNT_RE.finditer(line)]
                if not hits or self.exempt(relpath, i, "line-ref", allows):
                    continue
                for hit in hits:
                    self.add("line-ref", relpath, i + 1,
                             "行番号・実測件数の記述: %s" % hit)

    def check_allow_file(self) -> None:
        """A file-wide allow naming a DECISIVE category, outside frozen records.

        A DECISIVE hit is a real finding, so exempting a whole file from one
        also hides every broken reference written into it later, and a plan
        or snapshot under such an allow keeps growing. A line-level
        `lint:allow` names the one line instead. Frozen records are skipped:
        nobody writes new references into them. HEURISTIC, so `--strict`
        (decisive) is unchanged while `--baseline` stops it from spreading.
        """
        files = self.md_files + [f for f in dict.fromkeys(self.cfg.extra_text_files)
                                 if f not in self._md_set
                                 and os.path.exists(os.path.join(self.cfg.root, f))]
        for relpath in files:
            if self.prose_start(relpath) is None:
                continue
            reported: set = set()
            for i, cats in self._allow_file_comments(relpath):
                for cat in cats:
                    if cat not in DECISIVE or cat in reported:
                        continue
                    reported.add(cat)
                    self.add("allow-file", relpath, i + 1,
                             "lint:allow-file に DECISIVE の %s がある"
                             "（DECISIVE は行単位の lint:allow で止める）" % cat)

    def check_decisions(self) -> None:
        """Decision logs stay indexed, frozen, and linked both ways with their specs.

        Runs only where `[decisions] dir` names the log directory: decision
        logs are prose-exempt by default (`**/decisions/**`; a repo naming
        another directory adds it to `[status] exempt`), so nothing else
        reads them, and the rules are a repo's own contract. Every Markdown
        file below the directory except the index and README files is a log.
        Only line-level `lint:allow decisions` applies: the logs are frozen
        records, where an allow-file would go unreported.
        """
        top = self.cfg.decisions_dir
        if not top or not os.path.isdir(os.path.join(self.cfg.root, top)):
            return  # `config` reports a missing directory
        index = self.cfg.decisions_index
        logs = self._decision_logs()
        if os.path.isfile(os.path.join(self.cfg.root, index)):
            self._check_decision_index(index, logs)
        allowance = self.cfg.decisions_update_allowance
        if not isinstance(allowance, dict):
            allowance = {}
        keys_by_log = self._allowance_keys(allowance)
        for log in logs:
            # Two keys naming one log (`a.md`, `./a.md`) are `config`'s to
            # report; meanwhile the smallest value counts, so neither key can
            # loosen the freeze. A value that is no count counts as 0.
            keys = keys_by_log.get(log) or [log[len(top) + 1:]]
            counts = {k: (allowance.get(k, 0) if _is_count(allowance.get(k, 0)) else 0)
                      for k in keys}
            key = min(keys, key=lambda k: counts[k])
            allowed = counts[key]
            lines = self.lines(log)
            fenced = self.fenced(log)
            updates = [i for i, line in enumerate(lines)
                       if i not in fenced and UPDATE_HEADING_RE.match(line)]
            for n, i in enumerate(updates[allowed:], allowed + 1):
                if not self.exempt(log, i, "decisions", set()):
                    self.add("decisions", log, i + 1,
                             "凍結値 %d を超える ## Update（%d 節目）。決定を変えるときは"
                             "新しいログを書く" % (allowed, n))
            if len(updates) < allowed:
                self.add("decisions", self.cfg.path, 1,
                         "decisions.update_allowance の %s が %d、ログの ## Update は "
                         "%d 節（凍結値を下げる）" % (key, allowed, len(updates)))
            self._check_updated_specs(log, lines, fenced)

    def _allowance_keys(self, allowance: dict) -> dict:
        """Log path → the update_allowance keys naming it, in written order.

        Keys are read as paths below `[decisions] dir`: `./a.md` is `a.md`.
        """
        out: dict = defaultdict(list)
        for key in allowance:
            out[posix(os.path.normpath(os.path.join(self.cfg.decisions_dir, key)))].append(key)
        return out

    def _decision_logs(self) -> list:
        """Markdown files below `[decisions] dir`, except the index and READMEs."""
        top, index = self.cfg.decisions_dir, self.cfg.decisions_index
        return [f for f in self.md_files if f.startswith(top + "/") and f != index
                and os.path.basename(f).lower() != "readme.md"]

    def _check_decision_index(self, index: str, logs: list) -> None:
        """Every log is named in the index, and every log the index names exists.

        A log counts as named by its path relative to the index or to the
        repo, as a whole name (`1.md` is not named by `11.md`). A log the
        index names in a code span must exist; one it links to is `link`'s
        to report.
        """
        index_dir = os.path.dirname(index) or "."
        lines = self.lines(index)
        text = "".join(lines)
        for log in logs:
            if not (_names_file(text, posix(os.path.relpath(log, index_dir)))
                    or _names_file(text, log)):
                self.add("decisions", index, 1, "決定ログが索引に無い: %s" % log)
        fenced = self.fenced(index)
        top = self.cfg.decisions_dir
        for i, line in enumerate(lines):
            if i in fenced or "`" not in line:
                continue
            for match in CODE_SPAN_RE.finditer(line):
                written = match.group(1).strip()
                if not written.endswith(".md") or PATH_NOT_A_CLAIM_RE.search(written):
                    continue
                # `docs/spec/x.md` starts at a top-level directory and is a
                # repo path; `x.md` and `decisions/x.md` are the index's own.
                first = written.split("/", 1)[0]
                if "/" in written and first not in (".", "..") and os.path.isdir(
                        os.path.join(self.cfg.root, first)):
                    claim = posix(os.path.normpath(written))
                else:
                    claim = posix(os.path.normpath(os.path.join(index_dir, written)))
                if (not claim.startswith(top + "/")
                        or os.path.exists(os.path.join(self.cfg.root, claim))):
                    continue
                if not self.exempt(index, i, "decisions", set()):
                    self.add("decisions", index, i + 1,
                             "索引が実在しない決定ログを挙げている: %s" % written)

    def _check_updated_specs(self, log: str, lines: list, fenced: set) -> None:
        """A spec named under `## Updated Specs` exists and names the log back.

        Code spans are read as repo paths, or relative to the log; links
        relative to the log, or to the repo root when they start with `/`. A
        link to a missing spec is `link`'s to report. The reference back is
        the log's file name as a whole name anywhere in the spec.
        """
        name = os.path.basename(log)
        inside, seen = False, set()
        for i, line in enumerate(lines):
            if i in fenced:
                continue
            if H1_OR_H2_RE.match(line):
                inside = bool(UPDATED_SPECS_RE.match(line.rstrip("\r\n")))
                continue
            if not inside:
                continue
            targets = []
            for match in CODE_SPAN_RE.finditer(line):
                written = match.group(1).strip()
                if written.endswith(".md") and not PATH_NOT_A_CLAIM_RE.search(written):
                    targets.append((written, [written, os.path.join(os.path.dirname(log),
                                                                    written)], True))
            for match in MD_LINK_RE.finditer(line):
                written = match.group(1).partition("#")[0]
                if (self._in_code_span(line, match.start()) or not written.endswith(".md")
                        or written.startswith(("http://", "https://"))):
                    continue
                resolved = (written.lstrip("/") if written.startswith("/")
                            else os.path.join(os.path.dirname(log), written))
                targets.append((written, [resolved], False))
            for written, candidates, is_span in targets:
                hit = next((posix(os.path.normpath(c)) for c in candidates
                            if not _leaves_repo(os.path.normpath(c))
                            and os.path.isfile(os.path.join(self.cfg.root, c))), None)
                if hit is None:
                    if is_span and not self.exempt(log, i, "decisions", set()):
                        self.add("decisions", log, i + 1,
                                 "Updated Specs の spec が存在しない: %s" % written)
                    continue
                if hit in seen or _names_file("".join(self.lines(hit)), name):
                    continue
                seen.add(hit)
                if not self.exempt(log, i, "decisions", set()):
                    self.add("decisions", log, i + 1,
                             "%s が %s を参照していない（spec 側に逆参照を置く）" % (hit, name))

    def check_dead_allows(self, ran: set) -> None:
        """An allow comment that no longer suppresses anything is itself stale.

        Without this the escape hatches accumulate: a line gets rewritten, the
        finding goes away, and the suppression stays behind pretending a problem
        is still there. Only categories that actually ran can be judged.
        """
        for relpath in self.md_files:
            if not os.path.exists(os.path.join(self.cfg.root, relpath)):
                continue
            for i in range(len(self.lines(relpath))):
                match = self._real_allow(relpath, i)
                if not match:
                    continue
                for cat in (c.strip() for c in match.group(1).split(",")):
                    if cat not in ran or cat not in ALL_CATEGORIES:
                        continue
                    if ((relpath, i, cat) in self._allow_used
                            or (relpath, i - 1, cat) in self._allow_used):
                        continue
                    self.add("dead-allow", relpath, i + 1,
                             "何も抑止していない lint:allow: %s（削除してよい）" % cat)
            if self.prose_start(relpath) is None:
                continue  # frozen records, as for `allow-file`
            for i, cats in self._allow_file_comments(relpath):
                for cat in cats:
                    if (cat in ran and cat in ALL_CATEGORIES
                            and (relpath, cat) not in self._allow_file_used):
                        self.add("dead-allow", relpath, i + 1,
                                 "何も抑止していない lint:allow-file: %s（削除してよい）" % cat)

    def run(self, categories: set) -> None:
        runners = [
            ("config", self.check_config),
            ("link", self.check_links),
            ("path", self.check_paths),
            ("section", self.check_sections),
            ("index", self.check_index),
            ("mirror", self.check_mirror),
            ("heading-state", self.check_heading_state),
            ("line-ref", self.check_line_refs),
            ("status", self.check_status_words),
            ("frontmatter", self.check_frontmatter),
            ("allow-file", self.check_allow_file),
            ("decisions", self.check_decisions),
        ]
        for name, runner in runners:
            if name in categories:
                runner()
        if "dead-allow" in categories:
            self.check_dead_allows(categories - self._unchecked)


def _is_count(value) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def _resolve_link(source: str, path: str) -> str:
    """A link's repo path: from the repo root when it starts with `/`, as
    GitHub renders it, else from the linking file's directory."""
    if path.startswith("/"):
        return os.path.normpath(path.lstrip("/"))
    return os.path.normpath(os.path.join(os.path.dirname(source), path))


def _leaves_repo(resolved: str) -> bool:
    """Whether a resolved link path points outside the repo.

    An absolute path, a drive-letter form (`C:/x`, which Windows reads as
    absolute and POSIX as a relative name — judged alike on both) or a path
    climbing above the root is not a file of this repo, whatever happens to
    exist there on this machine. GitHub cannot follow such a link either.
    """
    n = resolved.replace("\\", "/")
    return (n.startswith("/") or re.match(r"[A-Za-z]:", n) is not None
            or n == ".." or n.startswith("../"))


def _names_file(text: str, name: str) -> bool:
    """Whether `text` names the file `name` as a whole name.

    The name must not run on into a longer file name on either side: `1.md`
    is not named by `11.md` or `1.md.bak`, `a.md` not by `data.md`. A path
    separator, a bracket, a backquote, a space or punctuation that ends a
    sentence may sit next to it.
    """
    return re.search(r"(?<![A-Za-z0-9_.-])" + re.escape(name)
                     + r"(?![A-Za-z0-9_-]|\.[A-Za-z0-9_-])", text) is not None


def status_vocabulary(remove: list) -> tuple:
    removed = set(remove or ())
    return ([w for w in STATUS_WORDS_STRONG if w not in removed],
            [w for w in STATUS_WORDS_WEAK if w not in removed])


def read_text(path: str) -> str:
    with open(path, encoding="utf-8", errors="replace") as handle:
        return handle.read()


def github_slug(text: str) -> str:
    """github-slugger's rule: lower-case, keep Alphabetic characters, marks,
    decimal digits, `_`, `-` and spaces, then turn spaces into `-`. Japanese
    stays; full-width brackets, punctuation, `.`, arrows and other numbers
    (①, ², ½) go."""
    return "".join(ch for ch in text.lower() if _slug_keeps(ch)).replace(" ", "-")


def _slug_keeps(ch: str) -> bool:
    category = unicodedata.category(ch)
    if ch in " -" or category[0] in "LM" or category in ("Nd", "Nl", "Pc"):
        return True
    return category == "So" and any(lo <= ord(ch) <= hi for lo, hi in ALPHABETIC_SYMBOLS)


def heading_slugs(raw: str, occurrences: dict) -> set:
    """Slugs one heading answers to, numbering repeats like github-slugger.

    The heading's rendered text is what gets slugged: the closing `#`s, link
    targets, images and HTML tags are not part of it, an autolink shows its
    URL, and entities such as `&amp;` are decoded — except inside code spans,
    which render verbatim.
    `_x_` emphasis is easy to misjudge, so the text with and without it are
    both accepted, each numbered on its own.
    """
    text = re.sub(r"[ \t]+#+[ \t]*$", "", raw)
    text = re.sub(r"!\[[^\]]*\]\([^)]*\)", "", text)
    text = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", text)
    literal = plain = ""
    for k, part in enumerate(re.split(r"(`[^`]*`)", text)):
        if k % 2 == 0:  # outside code spans
            part = html.unescape(HTML_TAG_RE.sub("", AUTOLINK_RE.sub(r"\1", part)))
            literal, plain = literal + part, plain + UNDERSCORE_EMPHASIS_RE.sub(r"\2", part)
        else:
            literal, plain = literal + part, plain + part
    slugs = set()
    for base in dict.fromkeys(github_slug(t.strip()) for t in (literal, plain)):
        slug = base
        while slug in occurrences:
            occurrences[base] += 1
            slug = "%s-%d" % (base, occurrences[base])
        occurrences[slug] = 0
        slugs.add(slug)
    return slugs


def front_matter_lines(lines: list) -> set:
    """Line indices of a leading YAML front matter block, delimiters included.

    The block must hold a top-level key. A document that opens with a `---`
    rule and has another one further down is Markdown, and the headings
    between the two must still count.
    """
    if not lines or lines[0].rstrip("\r\n") != "---":
        return set()
    for i in range(1, len(lines)):
        if lines[i].rstrip("\r\n") in ("---", "..."):
            if any(FRONTMATTER_KEY_RE.match(line) for line in lines[1:i]):
                return set(range(i + 1))
            return set()
    return set()


def strip_frontmatter(text: str) -> str:
    if text.startswith("---\n"):
        end = text.find("\n---\n", 4)
        if end != -1:
            return text[end + 5:]
    return text


def heading_age_days(heading: str, today: date):
    match = DATE_RE.search(heading)
    if not match:
        return None
    try:
        stamped = date(int(match.group(1)), int(match.group(2)), int(match.group(3)))
    except ValueError:
        return None
    return (today - stamped).days


def counts_by_file(findings: list) -> dict:
    out: dict = defaultdict(lambda: defaultdict(int))
    for finding in findings:
        out[finding.category][finding.file] += 1
    return {cat: dict(files) for cat, files in out.items()}


def compare_baseline(findings: list, baseline: dict) -> list:
    """Report only where a category grew for a file — the ratchet.

    Repos start with a real backlog; demanding zero on day one means the check
    is switched off instead. Freezing today's counts and failing on growth makes
    it useful immediately, and the baseline is machine-written so it cannot rot
    the way a hand-kept list would.
    """
    current = counts_by_file(findings)
    regressions = []
    for category, files in sorted(current.items()):
        known = baseline.get(category, {})
        for path, count in sorted(files.items()):
            allowed = known.get(path, 0)
            if count > allowed:
                regressions.append("%s: %s が %d → %d 件に増えた"
                                   % (category, path, allowed, count))
    return regressions


def stale_baseline(findings: list, baseline: dict, ran: set) -> list:
    """Where the baseline still allows more than is found — the ratchet's other half.

    A count left above today's lets the fixed findings come back unnoticed:
    the next regression only refills the slack. Files that no longer have a
    finding, or no longer exist, count too. Only categories that ran are
    compared, since one not asked for, or not checked (`path` outside git),
    found nothing because it did not look. `dead-allow` is compared only on a
    full run: it judges the allows of the categories that ran, so a narrower
    run finds fewer.
    """
    if not set(ALL_CATEGORIES) <= ran:
        ran = ran - {"dead-allow"}
    current = counts_by_file(findings)
    stale = []
    for category, files in sorted(baseline.items()):
        if category not in ran:
            continue
        found = current.get(category, {})
        for path, allowed in sorted(files.items()):
            if found.get(path, 0) < allowed:
                stale.append("%s: %s が %d → %d 件に減った"
                             % (category, path, allowed, found.get(path, 0)))
    return stale


def report(findings: list, verbose: bool) -> None:
    by_tier: dict = defaultdict(lambda: defaultdict(list))
    for finding in findings:
        by_tier[finding.tier][finding.category].append(finding)

    decisive = by_tier.get("decisive", {})
    total = sum(len(v) for v in decisive.values())
    print("\n=== DECISIVE: %d 件（実在しない参照・状態を主張する見出し。処置対象）===" % total)
    for category in sorted(decisive):
        items = sorted(decisive[category], key=lambda f: (f.file, f.line))
        print("\n-- %s (%d) --" % (category, len(items)))
        for item in items:
            print("  %s:%d  %s" % (item.file, item.line, item.message))

    heuristic = by_tier.get("heuristic", {})
    htotal = sum(len(v) for v in heuristic.values())
    print("\n=== HEURISTIC: %d 件（過検出前提。採否は人が決める）===" % htotal)
    for category in sorted(heuristic):
        items = heuristic[category]
        print("\n-- %s (%d) --" % (category, len(items)))
        if verbose:
            for item in sorted(items, key=lambda f: (f.file, f.line)):
                print("  %s:%d  %s" % (item.file, item.line, item.message))
        else:
            # Per-file counts by default. Line-by-line output here is what
            # drowns the decisive findings above.
            per_file: dict = defaultdict(int)
            for item in items:
                per_file[item.file] += 1
            for path, count in sorted(per_file.items(), key=lambda kv: (-kv[1], kv[0])):
                print("  %4d  %s" % (count, path))
            print("  （行単位で見るには --verbose）")

    print("\n合計 %d 件（decisive %d / heuristic %d）" % (len(findings), total, htotal))


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", default=None,
                        help="リポジトリルート（省略時は設定ファイル / .git を探す）")
    parser.add_argument("--category", action="append", choices=list(ALL_CATEGORIES),
                        help="実行するカテゴリを限定（複数可、省略時は全部）")
    parser.add_argument("--strict", nargs="?", const="decisive",
                        choices=["decisive", "all"], default=None,
                        help="該当ティアに findings があれば exit 1（既定 decisive）")
    parser.add_argument("--baseline", default=None,
                        help="ベースライン JSON と比較し、増加か下げ忘れがあれば exit 1")
    parser.add_argument("--write-baseline", default=None,
                        help="現在の件数をベースライン JSON として書き出す")
    parser.add_argument("--json", action="store_true", help="機械可読出力")
    parser.add_argument("--verbose", action="store_true",
                        help="heuristic も行単位で表示する")
    parser.add_argument("--print-words", action="store_true",
                        help="状態語の語彙を出力する（語彙の正典は本スクリプト）")
    parser.add_argument("--print-version", action="store_true",
                        help="本スクリプトの内容ハッシュ（ベンダリング乖離の検出用）")
    args = parser.parse_args()

    if args.print_version:
        digest = hashlib.sha256(read_text(os.path.abspath(__file__)).encode()).hexdigest()
        print("%s sha256:%s" % (VENDORED_FROM, digest[:16]))
        return 0

    root = os.path.abspath(args.root) if args.root else find_root(os.getcwd())
    cfg = load_config(root)

    if args.print_words:
        strong, weak = status_vocabulary(cfg.remove_words)
        print("strong（単独で検出）: " + "・".join(strong))
        print("weak（Issue / PR 参照と同じ行にあるときだけ検出）: " + "・".join(weak))
        return 0

    categories = set(args.category) if args.category else set(ALL_CATEGORIES)
    linter = Linter(cfg)
    linter.run(categories)
    findings = linter.findings

    if args.write_baseline:
        path = args.write_baseline if os.path.isabs(args.write_baseline) \
            else os.path.join(root, args.write_baseline)
        with open(path, "w", encoding="utf-8") as handle:
            json.dump(counts_by_file(findings), handle,
                      ensure_ascii=False, indent=2, sort_keys=True)
            handle.write("\n")
        print("baseline written: %s" % path)
        return 0

    if args.json:
        print(json.dumps({
            "root": root,
            "categories": sorted(categories),
            "counts": counts_by_file(findings),
            "findings": [{"tier": f.tier, "category": f.category, "file": f.file,
                          "line": f.line, "message": f.message}
                         for f in sorted(findings, key=lambda f: (f.category, f.file, f.line))],
        }, ensure_ascii=False, indent=2))
    else:
        report(findings, args.verbose)

    if args.baseline:
        path = args.baseline if os.path.isabs(args.baseline) \
            else os.path.join(root, args.baseline)
        if not os.path.exists(path):
            sys.stderr.write("error: baseline not found: %s "
                             "(--write-baseline で作成する)\n" % path)
            return 2
        with open(path, encoding="utf-8") as handle:
            baseline = json.load(handle)
        regressions = compare_baseline(findings, baseline)
        stale = stale_baseline(findings, baseline, categories - linter._unchecked)
        if regressions:
            print("\n=== ベースラインからの増加 %d 件 ===" % len(regressions))
            for line in regressions:
                print("  " + line)
        if stale:
            print("\n=== ベースラインの下げ忘れ %d 件 ===" % len(stale))
            for line in stale:
                print("  " + line)
            print("  --write-baseline %s で現在の件数に下げる"
                  "（--category を付けずに実行する。増加があれば先に直す）" % args.baseline)
        if regressions or stale:
            return 1
        print("\nベースラインからの増減なし。")
        return 0

    if args.strict == "all" and findings:
        return 1
    if args.strict == "decisive" and any(f.tier == "decisive" for f in findings):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
