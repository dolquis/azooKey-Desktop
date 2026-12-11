#!/usr/bin/env python3
"""PreToolUse hook: keep a read-only subagent's Bash tool read-only.

A read-only agent definition (`.claude/agents/*.md`) can drop Edit and Write
through `disallowedTools`, but Bash stays a general shell. A Codex twin of the
same agent, where a repo has one, runs under the parent's sandbox, which the OS
enforces. This hook is the Claude Code side: it is declared in the agent's
frontmatter `hooks.PreToolUse` (matcher `Bash`) and blocks the commands that
turn a review into a write. The origin is `dolquis/agent-ops`;
`scripts/vendor-docs-governance.sh` copies it into product repos, so a product
repo edits neither this file nor its test.

How it reads a command: a small shell scanner splits the command into simple
commands at `;`, `&&`, `||`, `|`, `&`, newlines and parentheses, and treats
the word after `{`, `}`, `!` and the reserved words (if, then, do, while, ...)
as a program name, also after `time` and after `for NAME do`. A quoted or
escaped reserved word (`"if"`, `$'[['`, `"[["`, an escaped `!`) is an
ordinary word, and so is `[[` after a redirection (`> f [[ a ]]` writes f).
Quotes, backslash escapes, `$'...'` escapes (decoded before the check), `#`
comments (only at the start of a word, also inside `$(...)`), heredoc bodies
and `$((...))` arithmetic are read as bash reads them. A command with a
carriage return is blocked: Git Bash drops it before it reads the line, Linux
bash keeps it in the word, so `g<CR>it push` and a heredoc delimiter `EOF<CR>`
read differently on the two. `$(...)`, backticks, `<(...)` / `>(...)` (also as
a redirection target) and a `bash -c` / `sh -c` string are checked
recursively. A `case` or a heredoc inside `$(...)`, `<(...)` or `>(...)` is
blocked as unscannable, because a pattern's `)` or a body line can end the
substitution where the hook would not. The hook does not tell the reserved
word from an argument, so `$(rg case src)` is blocked too; `--grep=case`,
`'case'` and a `<<` shift in one-line `$((...))` arithmetic pass. A line
continuation (backslash, newline) inside such a substitution is blocked as
well, because bash joins `ca\\<newline>se` into `case` first. In an unquoted
heredoc body only the substitutions are checked; the body itself is checked
as commands only when the heredoc or here-string feeds a shell.

Outside git and gh the hook is a deny list: a program not named below passes
(`npm install`, for example). git and gh are allowlists, and so are the
options of `git fetch` and wget.

What it blocks (exit 2, reason on stderr so the agent sees why):

- `git` outside a read allowlist. Allowed: status, diff, log, show, merge-base,
  ls-files, ls-tree, ls-remote, rev-parse, rev-list, cat-file, blame, grep,
  describe, shortlog, for-each-ref, show-ref, name-rev, cherry, range-diff,
  diff-tree, diff-index, check-ignore, check-attr, fetch (it updates
  remote-tracking refs, as before), version, help and a few siblings
  (`GIT_READ_SUBCOMMANDS`), plus the read forms of branch and tag (list mode
  only: a name without a list option creates a ref), remote, config, stash,
  worktree, submodule, notes, reflog (show, exists, list), symbolic-ref,
  bisect, apply (`--check`, `--stat`, `--numstat` or `--summary`, without
  `--apply`), format-patch (`--stdout`), archive (no `-o`) and bundle (verify,
  list-heads). fetch is an allowlist of its own (`GIT_FETCH_*`): an option
  outside it (`--refmap`, `--prune-tags`, `--set-upstream`, `--force`,
  `--depth` and the other shallow options, `--filter`, `--upload-pack`, ...)
  or a refspec with `:` after the remote, which can write a local branch, is
  blocked. `--output` is blocked on every subcommand. Options that make git
  run another program are blocked: `ls-remote --upload-pack` / `--exec` / `-u`,
  `archive --exec`, `grep -O` / `--open-files-in-pager`. git accepts any
  unique prefix of a long option (`config --unset-a`) and bundled short
  options (`symbolic-ref -qd`), so the write options are matched by prefix and
  inside a bundle. Options are read before `--` only; the words after it are
  operands, so `git branch -- name` creates a branch and is blocked, and a
  subcommand whose first operand names the action (stash, remote, notes, ...)
  is blocked when `--` comes before that operand. `--end-of-options` is read
  both as `--` and as a word, and blocked if either reading is (`git stash
  --end-of-options show` pushes a stash). Global options are skipped
  (`-C`, `--git-dir`, `--work-tree`, `--no-pager`, ...); `-c` is allowed only
  for keys that change display or how paths are read (`GIT_SAFE_CONFIG`),
  because other keys can make a read run a program. Any other subcommand or
  option is blocked, and so is a `git-<name>` program called directly
  (`git-commit`, `.../libexec/git-core/git-push`).
- `gh` outside a read allowlist (`GH_READ`): view / list and a few other reads
  of pr, issue, run, repo, release and workflow, `gh search`, `gh status`,
  `gh auth status`, and `gh api` unless it sends a body (`--input`, `-X` other than GET, `-f` /
  `-F` without `-X GET`, or a graphql mutation). A flag before the verb other
  than `-R` / `--repo` / `--hostname` is blocked, because gh takes the word
  after an unknown flag as its value (`gh issue --x view close 5` closes).
- Redirection that writes (`>`, `>>`, `>|`, `<>`, `&>`, `&>>`, `>&file`, with
  or without a descriptor number) to anything but /dev/null, /dev/stdout,
  /dev/stderr or NUL. Descriptor duplication (`2>&1`, `>&2`) passes. A `>`
  inside quotes, a heredoc body, `$((...))` or an unquoted `[[ ... ]]` is not
  a redirection.
- Programs that write the filesystem: tee, rm, mv, cp, mkdir, touch, chmod,
  chown, ln, install, dd, truncate, rmdir, unlink; `find -delete / -exec /
  -execdir / -ok / -okdir / -fprint* / -fls`; `sort -o` / `--output` (and its
  prefixes); `curl -o / -O / -D / -c` and other file-writing options and
  their prefixes (`-o -` is stdout), the caches curl saves back after the
  transfer (`--hsts`, `--alt-svc`, `--ssl-sessions`), `-w` / `--write-out`
  with `%output{...}` or an `@file` format, and `-K` / `--config`;
  `--expand-<option>` (curl 8.3) is read as `<option>`, and blocked when any
  word holds `{{` (the value after expansion is unknown), and `--variable` is
  blocked; `wget`
  unless `-O -` or `--spider` (without `-O <file>`), and with any option
  outside its allowlist (`WGET_*`: recursion, `-b`, which writes wget-log, `-e`,
  a side file such as `--save-cookies`, an abbreviation, ...) or with `-o` /
  `-a` to a file;
  `rg --pre` (it runs a program for each file) and `rg --hostname-bin`; `pip install / uninstall /
  download / wheel` (also `pip3.12` and `python -m pip`, `-mpip`, `-Im pip`);
  `python -m venv / virtualenv / ensurepip`; `uv sync / add / remove / lock /
  venv / init / build / publish / format`, `uv pip install / uninstall / sync`,
  `uv pip compile -o`, `uv tool install / uninstall / upgrade / update-shell`,
  `uv python install / uninstall / upgrade / pin`, `uv cache clean / prune`,
  `uv self update`, `uv auth login / logout`, `uv version <value>`.
- In-place editors: `sed -i` in any option bundle (`-Ei`, `-ni`, `-i.bak`,
  `--in-place` and its prefixes), `perl -i` in any bundle (`-pi`, `-0777pi`,
  `-lpi`), `clang-format -i`.
- Build tools that write build directories: cmake outside its read forms
  (`--version`, `--help*`, `--list-presets`, `-E` with a read-only verb),
  make, gmake, ninja, ctest, msbuild. Those belong to the parent or to a
  build-runner agent.
- Setting a variable that makes git run a program or names the pager: a name
  `GIT_*` or `PAGER` (without case) as an assignment before any command or on
  its own, after `env`, or as an argument of export, declare, typeset,
  readonly or local (`GIT_EXTERNAL_DIFF=x git diff`, `GIT_CONFIG_COUNT=1 ...
  git status`). Reads such as `GIT_PAGER=cat git log` are blocked with them.
- `sudo`, and a command name that contains an expansion (`$X`, `$(...)`), a
  brace expansion or a glob (`{git,push}`, `gi[t]`), because what runs cannot
  be known. An unquoted brace expansion in any word is blocked too, whatever
  the program (`sed {-i,s/a/b/} f` runs `sed -i s/a/b/ f`; `ls src/{a,b}` is
  blocked with it); a quoted one (`-g '*.{ts,js}'`) and `@{u}` / `stash@{0}`
  pass.
- Runners that run a command after options the hook does not parse: chrt,
  doas, flock, ionice, pkexec, run0, taskset, unbuffer, watch.
- Wrappers are unwrapped before the check, options included: env assignments,
  `env` (-i, -u, -C, `--`; `-S` is blocked), `command` (`-v` / `-V` only look a
  name up), `builtin`, `exec -a`, `nice -n`, `time -p` (`-o` is blocked),
  `timeout -s / -k <n>`, `nohup`, `setsid`, `stdbuf`, `busybox <applet>`
  (`busybox --list` passes). An unknown wrapper option is blocked. `xargs` is
  a wrapper too: `xargs rg ...` passes, but a program whose verdict depends on
  its arguments (git, gh, sed, sort, pip, a shell, ...) is blocked under
  xargs, because xargs appends arguments the hook cannot see; so is a command
  name that holds the `-I` replace string.
- A shell that reads its script from stdin (`... | bash`, `bash /dev/stdin`)
  or from a script it cannot see (`bash <(...)`); a heredoc or here-string fed
  to a shell is checked like `bash -c`.

Fail closed: input the hook cannot read is blocked with a reason. That covers
input that is not UTF-8 JSON, a `tool_name` that is missing or not a string,
a Bash call whose `tool_input.command` is not a string, a command it cannot
scan (an unterminated quote, substitution or parenthesis, a redirection
without a target, a `case`, heredoc or line continuation inside a
substitution, a carriage return or NUL anywhere, a `$'...'` whose value holds
a NUL or a carriage return, a heredoc delimiter with `$` or a backtick,
nesting deeper than `MAX_DEPTH`), and an exception inside the hook. stdin is read as bytes
and decoded as UTF-8, so the verdict does not depend on Python's UTF-8 mode. A
call whose `tool_name` is a string other than `Bash` passes. The origin first
shipped this hook failing open (a parse
failure exited 0, on the grounds that a blocked read costs a review round and
CI is the canonical gate); DEV-2258 reversed that, because a line the hook could
not parse let a write written after it through. A blocked read still costs only
a round: the agent returns the command to the parent.

What it cannot see: writes hidden in an interpreter (`python3 -c
"open(...,'w')"`, `powershell -Command Set-Content`, `node -e`, a redirection
inside an awk program), a script the agent runs (`bash script.sh`, `uv run`,
`uvx`), another shell (`cmd //c`), `eval`, `source` and what works like them
(`alias`, `hash -p`, `trap`), the `w` and `e` commands inside a sed script,
arguments that only an expansion produces (`x=-i; sed $x ...`, `git diff
$(echo --output=o.patch)`: the substitution is checked, the words it yields
are not), arguments that `xargs` reads from stdin (`... | xargs rg` passes,
and stdin could hold `--pre`), writing programs and wrappers outside the lists
above (`patch`, `tar`, `winpty`, `strace`), and programs that git or other
tools run through repo configuration, a config file or environment variables
other than the assignments above (`--ext-diff`, `git help --web`,
`RIPGREP_CONFIG_PATH`, `~/.curlrc`, `HOME`, `XDG_CONFIG_HOME`, `LESSOPEN`,
`LESS`, `PATH`, `SSH_ASKPASS`, `WGETRC`, a `GIT_*` variable set other than
by an assignment: `read`, `printf -v`, `mapfile`, `getopts`, `for NAME in`,
`(( NAME = ... ))`, `set -a`, a nameref or `${NAME:=value}`). A file a read
writes by default outside the repo: wget may save its HSTS database to
`~/.wget-hsts` unless `--no-hsts` is given. `nul` and `NUL` count as null
sinks for Windows; under a Linux bash `> nul` creates the file `./nul`. Code
that bash evaluates later from a string it does not
see as code: a variable holding `a[$(...)]` used in arithmetic (`$((x))`,
`[[ $x -eq 1 ]]`), `${x@P}`, `PS4` with `set -x`. A `gh api graphql` query
that only an expansion produces (`-f query="$q"`) is not read for `mutation`.
The hook stops local writes. It does not stop sending data over the network
(`curl -X POST -d @file`, `curl -T file`); only gh, which changes GitHub, is
checked. It raises the cost of a slip; it is not a sandbox. On the Codex side
the sandbox is.

When the hook does not run at all: the Claude Code docs say it skips the
frontmatter hooks of a project agent until the workspace trust dialog is
accepted for the folder that holds the agent file (a `-p` session does not
count), and that it ignores `hooks` in plugin agents. A session started before
the definition changed kept the old definition (observed in psat, DEV-1994).
The diff-auditor definition in this repo sets `onFailure: block` and
`timeout: 10`, so on Claude Code v2.1.295 or later a hook that cannot start
(no `python3`), exits with a code other than 0 or 2, or times out blocks the
Bash call instead of letting it run. Another read-only agent that calls this
guard gets that only if its own definition sets the two keys;
`scripts/check_agent_definitions.py` does not require them. A missing guard
file blocks in any case: python exits 2 when it cannot open it.

`scripts/tests/test_agent_readonly_guard.py` pins the allow / deny table. The
hook reads the documented PreToolUse stdin JSON (`tool_name`,
`tool_input.command`).
"""

from __future__ import annotations

from dataclasses import dataclass, field
import json
import re
import sys
from typing import Callable, Iterator


MAX_DEPTH = 16
NULL_SINKS = {"/dev/null", "/dev/stdout", "/dev/stderr", "nul", "NUL"}
OPERATORS = ("&&", "||", "|&", ";;&", ";;", ";&", "&", "|", ";")
REDIRECTIONS = ("&>>", "&>", "<<<", "<<-", "<<", "<>", "<&", ">>", ">|", ">&", "<", ">")
WORD_BREAK = set(" \t\n;&|()<>")  # a carriage return never gets here: reasons() blocks it
PREFIX_KEYWORDS = {"{", "}", "!", "if", "then", "elif", "else", "fi", "do", "done", "while", "until",
                   "esac", "coproc"}
HEADER_KEYWORDS = {"for", "select", "case"}
ENV_ASSIGNMENT_PATTERN = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*(\[[^]]*\])?\+?=")
# Variables that make git run a program (GIT_EXTERNAL_DIFF, GIT_PAGER, GIT_SSH_COMMAND,
# GIT_CONFIG_COUNT/KEY/VALUE with core.fsmonitor, ...) or that name the pager (PAGER).
# Matched without case, because Windows reads environment names that way.
PROGRAM_VARIABLE = re.compile(r"^(GIT_[A-Za-z0-9_]*|PAGER)(\[[^]]*\])?\+?(=|$)", re.IGNORECASE)
DECLARE_BUILTINS = {"export", "declare", "typeset", "readonly", "local"}
SHELLS = {"bash", "sh", "zsh", "dash", "ksh", "mksh", "ash", "yash"}
STDIN_PATHS = {"/dev/stdin", "/dev/fd/0", "/proc/self/fd/0"}
PYTHONS = re.compile(r"^(python[0-9.]*|py)$")
PIPS = re.compile(r"^pip[0-9.]*$")
CLANG_FORMATS = re.compile(r"^clang-format(-[0-9.]+)?$")
# A command name the shell expands before running it: brace expansion or a glob.
EXPANDED_NAME = re.compile(r"[*?[{]")
ANSI_C_ESCAPE = re.compile(r"\\(x[0-9A-Fa-f]{1,2}|u[0-9A-Fa-f]{1,4}|U[0-9A-Fa-f]{1,8}|[0-7]{1,3}|c.|.)", re.S)
ANSI_C_SIMPLE = {"a": "\a", "b": "\b", "e": "\x1b", "E": "\x1b", "f": "\f", "n": "\n", "r": "\r",
                 "t": "\t", "v": "\v", "\\": "\\", "'": "'", '"': '"', "?": "?"}

GIT_READ_SUBCOMMANDS = {
    "annotate", "blame", "cat-file", "check-attr", "check-ignore", "check-ref-format", "cherry",
    "count-objects", "describe", "diff", "diff-files", "diff-index", "diff-tree", "fetch",
    "for-each-ref", "grep", "help", "log", "ls-files", "ls-remote", "ls-tree", "merge-base",
    "name-rev", "range-diff", "rev-list", "rev-parse", "shortlog", "show", "show-branch",
    "show-ref", "status", "var", "verify-commit", "verify-tag", "version", "whatchanged",
}
GIT_GLOBAL_FLAGS = {"-p", "--paginate", "-P", "--no-pager", "--no-replace-objects", "--bare",
                    "--literal-pathspecs", "--glob-pathspecs", "--noglob-pathspecs",
                    "--icase-pathspecs", "--no-optional-locks", "--no-advice"}
GIT_GLOBAL_WITH_VALUE = {"-C", "--git-dir", "--work-tree", "--namespace"}
GIT_GLOBAL_INFO = {"--version", "--help", "-h", "--exec-path", "--html-path", "--man-path",
                   "--info-path"}
# `git -c` keys that only change how output looks or how paths are read. Other keys
# (alias.*, core.pager, diff.external, ...) can make a read subcommand run a program.
GIT_SAFE_CONFIG = re.compile(r"^(color\..+|core\.quotepath|core\.longpaths|safe\.directory|i18n\..+|"
                             r"log\..+|column\..+|advice\..+)$", re.IGNORECASE)
# Short letters and long options that make `git branch` / `git tag` write, and the
# options that put them in list mode, where a positional word is a pattern rather
# than the name of a branch or tag to create.
GIT_BRANCH_WRITE_LETTERS = "dDmMcCfut"
GIT_BRANCH_WRITE_FLAGS = {"--delete", "--move", "--copy", "--force", "--set-upstream-to",
                          "--unset-upstream", "--edit-description", "--track", "--no-track",
                          "--create-reflog", "--recurse-submodules"}
GIT_BRANCH_LIST_MODE = {"--list", "--contains", "--no-contains", "--merged", "--no-merged",
                        "--points-at", "--show-current"}
GIT_TAG_WRITE_LETTERS = "asudfmFe"
GIT_TAG_WRITE_FLAGS = {"--annotate", "--sign", "--local-user", "--delete", "--force", "--message",
                       "--file", "--edit", "--create-reflog", "--cleanup", "--trailer"}
GIT_TAG_LIST_MODE = {"--list", "--verify", "--contains", "--no-contains", "--points-at", "--merged",
                     "--no-merged"}
GIT_CONFIG_WRITE_FLAGS = {"--edit", "--unset", "--unset-all", "--add", "--replace-all",
                          "--rename-section", "--remove-section"}
GIT_CONFIG_READ_FLAGS = {"--get", "--get-all", "--get-regexp", "--get-urlmatch", "--get-color",
                         "--get-colorbool", "-l", "--list"}
GIT_CONFIG_WITH_VALUE = {"-f", "--file", "--blob", "--type", "--default"}
# `git fetch` options that only change what is fetched or how it is reported. Any other option
# is blocked: `--refmap`, `--prune-tags` / `-P`, `--set-upstream`, `--force` / `-f` (it
# overwrites local tags), `--depth` and the other shallow options (they rewrite
# `.git/shallow`), `--filter` (it writes partial-clone config), `--upload-pack`, `--stdin`, an
# abbreviation, ...: they write local refs, the repository or its config, or run a program.
GIT_FETCH_FLAGS = {"--all", "--append", "--atomic", "--dry-run", "--ipv4", "--ipv6", "--keep",
                   "--multiple", "--no-auto-gc", "--no-auto-maintenance", "--no-progress", "--no-prune",
                   "--no-recurse-submodules", "--no-show-forced-updates", "--no-tags",
                   "--no-write-commit-graph", "--no-write-fetch-head", "--porcelain", "--progress", "--prune",
                   "--quiet", "--recurse-submodules", "--show-forced-updates", "--tags", "--verbose"}
GIT_FETCH_WITH_VALUE = {"--jobs", "--negotiation-tip", "--server-option"}
GIT_FETCH_SHORT_FLAGS = "46akmnpqtv"
GIT_FETCH_SHORT_WITH_VALUE = "jo"

GH_READ = {
    "label": {"list"},
    "pr": {"view", "list", "diff", "checks", "status"},
    "issue": {"view", "list", "status"},
    "run": {"view", "list", "watch"},
    "repo": {"view", "list"},
    "release": {"view", "list"},
    "workflow": {"view", "list"},
    "auth": {"status"},
}
GH_READ_GROUPS = {"search", "status", "version", "help"}
GH_API_WITH_VALUE = {"-H", "--header", "-q", "--jq", "-t", "--template", "--cache", "-p",
                     "--preview", "--hostname"}

WRITE_PROGRAMS = {"chmod", "chown", "cp", "dd", "install", "ln", "mkdir", "mv", "rm", "rmdir",
                  "tee", "touch", "truncate", "unlink"}
# Programs that run the command after them in a form the hook does not follow.
OPAQUE_RUNNERS = {"chrt", "doas", "flock", "ionice", "pkexec", "run0", "taskset", "unbuffer", "watch"}
BUILD_PROGRAMS = {"cmake", "ninja", "ctest", "msbuild", "make", "gmake"}
CMAKE_INFO = {"--version", "-version", "--help", "-help", "-h", "-H", "/?", "--list-presets"}
CMAKE_E_READ_VERBS = {"capabilities", "cat", "compare_files", "echo", "echo_append", "environment",
                      "false", "md5sum", "sha1sum", "sha224sum", "sha256sum", "sha384sum",
                      "sha512sum", "sleep", "time", "true"}
FIND_WRITE_ACTIONS = {"-delete", "-exec", "-execdir", "-ok", "-okdir", "-fprint", "-fprint0",
                      "-fprintf", "-fls"}
PIP_WRITE = {"install", "uninstall", "download", "wheel"}
PIP_GLOBAL_WITH_VALUE = {"--log", "--python", "--proxy", "--retries", "--timeout", "--exists-action",
                         "--trusted-host", "--cert", "--client-cert", "--cache-dir",
                         "--keyring-provider", "--use-feature", "--use-deprecated"}
UV_WRITE = {"sync", "add", "remove", "lock", "venv", "init", "build", "publish", "format"}
UV_WRITE_PAIRS = {"pip": {"install", "uninstall", "sync"},
                  "tool": {"install", "uninstall", "upgrade", "update-shell"},
                  "python": {"install", "uninstall", "upgrade", "pin"}, "cache": {"clean", "prune"},
                  "self": {"update"}, "auth": {"login", "logout"}}
UV_GLOBAL_WITH_VALUE = {"--directory", "--project", "--cache-dir", "--config-file", "--color",
                        "--python", "-p", "--allow-insecure-host", "--python-preference"}
CURL_SHORT_WITH_VALUE = "AbcCdDeEFHKmoPQrtTuUwxXyYz"
CURL_LONG_WITH_VALUE = {"--output", "--dump-header", "--cookie-jar", "--trace", "--trace-ascii",
                        "--stderr", "--libcurl", "--etag-save", "--output-dir", "--data",
                        "--data-raw", "--data-binary", "--data-urlencode", "--header", "--user",
                        "--request", "--url", "--cookie", "--form", "--max-time", "--write-out",
                        "--user-agent", "--referer", "--proxy", "--config", "--upload-file",
                        "--connect-timeout", "--retry", "--range", "--cert", "--key", "--cacert",
                        "--resolve", "--json", "--hsts", "--alt-svc", "--ssl-sessions"}
CURL_WRITE_TO_FILE = {"-o", "--output", "-D", "--dump-header", "-c", "--cookie-jar", "--trace",
                      "--trace-ascii", "--stderr", "--libcurl", "--etag-save"}
CURL_WRITE_ALWAYS = {"-O", "--remote-name", "--remote-name-all"}
# Caches curl reads and saves back to the file after the transfer; `-` is not stdout for them.
CURL_STATE_FILES = {"--hsts", "--alt-svc", "--ssl-sessions"}
# Long options are matched by prefix too (`--outp`), unless the word is an option of its own.
# `--write-out` and `--config` are here because they are checked by value or always blocked.
CURL_WRITE_LONG = {option for option in CURL_WRITE_TO_FILE | CURL_WRITE_ALWAYS | CURL_STATE_FILES
                   if option.startswith("--")} | {"--write-out", "--config"}
CURL_KNOWN_LONG = CURL_LONG_WITH_VALUE | CURL_WRITE_LONG | {"--ssl"}
# `--expand-<option>` (curl 8.3) is <option> with `{{name}}` in its value replaced by a variable.
CURL_EXPAND = "--expand-"
# wget is an allowlist: the options that change how a page is fetched or reported, with the
# output on stdout (`-O -`) or none (`--spider`). Recursion (`-r`, `-m`, `-p`), `-b` (it writes
# wget-log), `-e`, `--config`, the side files (`--save-cookies`, ...), an abbreviation (wget
# takes unique prefixes through getopt_long) and any other option are blocked.
WGET_SHORT_FLAGS = {"-q", "-v", "-d", "-S", "-4", "-6", "-V", "-h", "-nv", "-nc", "-nd", "-nH", "-np"}
WGET_SHORT_WITH_VALUE = "oaOtTwU"
WGET_LONG_FLAGS = {"--spider", "--quiet", "--verbose", "--no-verbose", "--debug", "--server-response",
                   "--version", "--help", "--inet4-only", "--inet6-only", "--no-check-certificate",
                   "--no-hsts", "--no-cache", "--no-cookies", "--content-on-error", "--https-only",
                   "--show-progress", "--no-proxy", "--auth-no-challenge", "--retry-connrefused",
                   "--ignore-length", "--no-dns-cache", "--save-headers"}
WGET_LONG_WITH_VALUE = {"--output-document", "--output-file", "--append-output", "--header",
                        "--user-agent", "--referer", "--tries", "--timeout", "--connect-timeout",
                        "--read-timeout", "--dns-timeout", "--wait", "--waitretry", "--max-redirect",
                        "--method", "--body-data", "--post-data", "--http-user", "--http-password",
                        "--user", "--password", "--ca-certificate", "--compression", "--progress",
                        "--limit-rate", "--retry-on-http-error", "--local-encoding", "--remote-encoding"}
# Files wget writes beside its output, whatever `-O` says; named in the reason.
WGET_SIDE_FILES = {"--save-cookies", "--rejected-log", "--warc-file", "--hsts-file"}

# Programs whose verdict depends on their arguments; under xargs the hook cannot see them all.
ARGUMENT_SENSITIVE = {"git", "gh", "uv", "sed", "perl", "sort", "curl", "wget", "find", "cmake",
                      "clang-format", "env", "command", "exec", "nice", "time", "timeout", "nohup",
                      "stdbuf", "builtin", "setsid", "busybox", "xargs", "sudo"} | SHELLS


class ParseError(ValueError):
    """The command cannot be scanned; the hook blocks it."""


class Blocked(Exception):
    """A wrapper or option the hook cannot follow; carries the reason."""


@dataclass
class Word:
    text: str
    dynamic: bool = False
    quoted: bool = False
    braced: bool = False  # holds an unquoted brace expansion


@dataclass
class Redirect:
    fd: str
    op: str
    target: Word | None = None
    body: str | None = None


@dataclass
class SimpleCommand:
    words: list[Word] = field(default_factory=list)
    redirects: list[tuple[int, Redirect]] = field(default_factory=list)


# ------------------------------------------------------------------- scanner


def backtick_end(text: str, index: int) -> int:
    position = index + 1
    while position < len(text):
        if text[position] == "\\":
            position += 2
            continue
        if text[position] == "`":
            return position
        position += 1
    raise ParseError("閉じていないバッククォート")


def unescape_backtick(text: str) -> str:
    return re.sub(r"\\([\\`$])", r"\1", text)


def match_close(text: str, index: int, opening: str, closing: str) -> int:
    """Index of the bracket that closes text[index]; quotes, comments and nesting respected.

    Inside `(...)`, a `case` word or a heredoc raises ParseError: the `)` of a case pattern
    or a `)` in a heredoc body would end the substitution here but not in bash. A `<<`
    shift in one-line `$((...))` arithmetic passes. A line continuation raises ParseError
    too, because bash joins `ca\\<newline>se` into `case` before it reads the words.
    """
    depth = 0
    position = index
    heredoc = False
    while position < len(text):
        char = text[position]
        if char == "\\":
            if opening == "(" and text.startswith("\n", position + 1):
                raise ParseError("置換の中の行継続は、case や heredoc を隠しうる")
            position += 2
            continue
        at_word_start = opening == "(" and position > index and text[position - 1] in " \t\n;&|()"
        if char == "#" and at_word_start:
            end = text.find("\n", position)  # a comment runs to the end of the line, `)` included
            if end < 0:
                break
            position = end
            continue
        if at_word_start and text.startswith("case", position) \
                and text[position + 4:position + 5] in (" ", "\t", "\n"):
            raise ParseError("置換の中の case は、パターンの `)` で置換の終わりを読み違えうる")
        if opening == "(" and text.startswith("<<", position) and not text.startswith("<<<", position) \
                and text[position - 1] != "<":
            heredoc = True
            position += 2
            continue
        if char == "$" and text.startswith("'", position + 1):  # $'...' takes backslash escapes
            position += 2
            while position < len(text) and text[position] != "'":
                position += 2 if text[position] == "\\" else 1
            if position >= len(text):
                raise ParseError("閉じていない $'...'")
            position += 1
            continue
        if char == "'":
            end = text.find("'", position + 1)
            if end < 0:
                raise ParseError("閉じていない単引用符")
            position = end + 1
            continue
        if char == '"':
            position = read_double(text, position, [])[2]
            continue
        if char == "`":
            position = backtick_end(text, position) + 1
            continue
        if char == opening:
            depth += 1
        elif char == closing:
            depth -= 1
            if depth == 0:
                arithmetic = text.startswith("((", index) and text[position - 1] == ")" \
                    and "\n" not in text[index:position]
                if heredoc and not arithmetic:
                    raise ParseError("置換の中の heredoc は、本文の `)` で置換の終わりを読み違えうる")
                return position
        position += 1
    raise ParseError(f"閉じていない `{opening}`")


def has_brace_expansion(bare: str) -> bool:
    """Whether the unquoted characters of a word hold a brace expansion: a `{...}` with a `,`
    or `..` at its own level (`{-i,s/a/{b}/}` expands; `@{1}..@{2}` and `{}` do not)."""
    for start, char in enumerate(bare):
        if char != "{":
            continue
        depth, separated = 0, False
        for position in range(start, len(bare)):
            if bare[position] == "{":
                depth += 1
            elif bare[position] == "}":
                depth -= 1
                if depth == 0:
                    if separated:
                        return True
                    break
            elif depth == 1 and (bare[position] == "," or bare.startswith("..", position)):
                separated = True
    return False


def read_dollar(text: str, index: int, subs: list[str], in_double: bool = False) -> tuple[str, bool, int]:
    """Read an expansion at text[index] == '$'; queue command substitutions in subs."""
    following = text[index + 1] if index + 1 < len(text) else ""
    if following == "(":
        end = match_close(text, index + 1, "(", ")")
        if text.startswith("((", index + 1) and text[end - 1] == ")":
            collect_substitutions(text[index + 3:end - 1], subs)  # $(( arithmetic ))
        else:
            subs.append(text[index + 2:end])
        return text[index:end + 1], True, end + 1
    if following == "{":
        end = match_close(text, index + 1, "{", "}")
        collect_substitutions(text[index + 2:end], subs)
        return text[index:end + 1], True, end + 1
    if following == "'" and not in_double:  # $'ANSI-C'
        position = index + 2
        while position < len(text) and text[position] != "'":
            position += 2 if text[position] == "\\" else 1
        if position >= len(text):
            raise ParseError("閉じていない $'...'")
        return decode_ansi_c(text[index + 2:position]), False, position + 1
    if following == '"' and not in_double:  # $"locale"
        return read_double(text, index + 1, subs)
    if following and (following.isalnum() or following in "_@*#?$!-"):
        end = index + 2
        if following.isalpha() or following == "_":
            while end < len(text) and (text[end].isalnum() or text[end] == "_"):
                end += 1
        return text[index:end], True, end
    return "$", False, index + 1


def decode_ansi_c(text: str) -> str:
    """The value bash gives the body of $'...', so `$'\\x67it'` reads as `git`.

    A NUL (`\\0`, `\\x00`, `\\c@`, `\\u0000`, `\\400`, ...) raises ParseError: bash cuts the
    value there, so `$'git\\0x'` runs as `git`. A carriage return (`\\r`, `\\x0d`, `\\cm`, ...)
    raises ParseError too, as it does in the input itself.
    """
    def replace(match: re.Match[str]) -> str:
        code = match.group(1)
        if code[0] in "xuU" and len(code) > 1:  # bash keeps `\u` without digits as it is
            value = int(code[1:], 16)
            if value > 0x10FFFF:
                raise ParseError("$'...' に範囲外の文字コードがある")
            return chr(value)
        if code[0] in "01234567":
            return chr(int(code, 8) & 0xFF)
        if code[0] == "c" and len(code) == 2:
            return chr(ord(code[1]) & 0x1F)
        return ANSI_C_SIMPLE.get(code, "\\" + code)
    decoded = ANSI_C_ESCAPE.sub(replace, text)
    if "\x00" in decoded:
        raise ParseError("$'...' の値に NUL がある（bash はそこで値を切る）")
    if "\r" in decoded:
        raise ParseError("$'...' の値に CR がある（bash によって読み方が変わる）")
    return decoded


def read_double(text: str, index: int, subs: list[str]) -> tuple[str, bool, int]:
    """Read a double-quoted string at text[index] == '"'."""
    parts: list[str] = []
    dynamic = False
    position = index + 1
    while position < len(text):
        char = text[position]
        if char == "\\" and position + 1 < len(text):
            following = text[position + 1]
            if following in '$`"\\':
                parts.append(following)
            elif following != "\n":
                parts.append(char + following)
            position += 2
            continue
        if char == '"':
            return "".join(parts), dynamic, position + 1
        if char == "$":
            value, expanded, position = read_dollar(text, position, subs, in_double=True)
            parts.append(value)
            dynamic = dynamic or expanded
            continue
        if char == "`":
            end = backtick_end(text, position)
            subs.append(unescape_backtick(text[position + 1:end]))
            parts.append(text[position:end + 1])
            dynamic = True
            position = end + 1
            continue
        parts.append(char)
        position += 1
    raise ParseError("閉じていない二重引用符")


def collect_substitutions(text: str, subs: list[str]) -> None:
    """Queue the command substitutions of text that bash expands but does not split into words."""
    position = 0
    while position < len(text):
        char = text[position]
        if char == "\\":
            position += 2
        elif char == "$":
            position = read_dollar(text, position, subs, in_double=True)[2]
        elif char == "`":
            end = backtick_end(text, position)
            subs.append(unescape_backtick(text[position + 1:end]))
            position = end + 1
        else:
            position += 1


class Scanner:
    def __init__(self, source: str) -> None:
        self.source = source
        self.position = 0
        self.tokens: list[tuple[str, object]] = []
        self.subs: list[str] = []
        self.heredocs: list[tuple[Redirect, str, bool, bool]] = []

    def run(self) -> tuple[list[tuple[str, object]], list[str]]:
        source = self.source
        while self.position < len(source):
            char = source[self.position]
            if char == "\n":
                self.tokens.append(("op", "\n"))
                self.position += 1
                if self.heredocs:
                    self.read_heredoc_bodies()
                continue
            if char in " \t":
                self.position += 1
                continue
            if char == "\\" and source.startswith("\n", self.position + 1):
                self.position += 2
                continue
            if char == "#":
                end = source.find("\n", self.position)
                self.position = len(source) if end < 0 else end
                continue
            if self.read_operator():
                continue
            self.tokens.append(("word", self.read_word()))
        for redirect, _, _, _ in self.heredocs:
            redirect.body = ""
        return self.tokens, self.subs

    def read_operator(self) -> bool:
        source, start = self.source, self.position
        digits = start
        while digits < len(source) and source[digits].isdigit():
            digits += 1
        if digits > start and source[digits:digits + 1] in ("<", ">") and source[digits + 1:digits + 2] != "(":
            self.position = digits
            self.read_redirect(source[start:digits])
            return True
        char = source[start]
        if char in "<>" and source.startswith("(", start + 1):  # process substitution
            end = match_close(source, start + 1, "(", ")")
            self.subs.append(source[start + 2:end])
            self.tokens.append(("word", Word(source[start:end + 1], dynamic=True)))
            self.position = end + 1
            return True
        if char in "<>" or source.startswith("&>", start):
            self.read_redirect("")
            return True
        for operator in OPERATORS:
            if source.startswith(operator, start):
                self.tokens.append(("op", operator))
                self.position += len(operator)
                return True
        if char == "(":
            if source.startswith("((", start):
                end = match_close(source, start, "(", ")")
                if source[end - 1] == ")":  # (( arithmetic ))
                    collect_substitutions(source[start + 2:end - 1], self.subs)
                    self.tokens.append(("op", ";"))
                    self.position = end + 1
                    return True
            self.tokens.append(("op", "("))
            self.position += 1
            return True
        if char == ")":
            self.tokens.append(("op", ")"))
            self.position += 1
            return True
        return False

    def read_redirect(self, fd: str) -> None:
        source = self.source
        operator = next(op for op in REDIRECTIONS if source.startswith(op, self.position))
        self.position += len(operator)
        while self.position < len(source) and source[self.position] in " \t":
            self.position += 1
        if source[self.position:self.position + 1] in ("<", ">") and source.startswith("(", self.position + 1):
            # `< <(cmd)`, `> >(cmd)`: the target is a process substitution
            end = match_close(source, self.position + 1, "(", ")")
            self.subs.append(source[self.position + 2:end])
            target = Word(source[self.position:end + 1], dynamic=True)
            self.position = end + 1
        elif self.position >= len(source) or source[self.position] in WORD_BREAK:
            raise ParseError(f"リダイレクト `{operator}` の行き先が無い")
        else:
            start = self.position
            target = self.read_word()
            if operator in ("<<", "<<-") and any(char in source[start:self.position] for char in "$`"):
                # bash does not expand the delimiter word, and whether `$'EOF'` counts as quoted
                # decides whether the body's substitutions run.
                raise ParseError("heredoc の区切り語に `$` かバッククォートがある")
        redirect = Redirect(fd, operator, target)
        if operator in ("<<", "<<-"):
            self.heredocs.append((redirect, target.text, operator == "<<-", target.quoted))
        self.tokens.append(("redirect", redirect))

    def read_heredoc_bodies(self) -> None:
        source = self.source
        for redirect, delimiter, strip_tabs, quoted in self.heredocs:
            lines: list[str] = []
            while self.position < len(source):
                end = source.find("\n", self.position)
                line = source[self.position:] if end < 0 else source[self.position:end]
                self.position = len(source) if end < 0 else end + 1
                check = line.lstrip("\t") if strip_tabs else line
                if check == delimiter:  # exact, as bash compares it; a CR was blocked before the scan
                    break
                lines.append(line)
            redirect.body = "\n".join(lines)
            if not quoted:
                collect_substitutions(redirect.body, self.subs)
        self.heredocs = []

    def read_word(self) -> Word:
        source = self.source
        parts: list[str] = []
        bare: list[str] = []  # the unquoted characters; a quoted or expanded part counts as one "_"
        dynamic = quoted = False
        while self.position < len(source):
            char = source[self.position]
            if char in WORD_BREAK:
                break
            if char != "\\" and char not in "'\"$`":
                parts.append(char)
                bare.append(char)
                self.position += 1
                continue
            bare.append("_")
            if char == "\\":
                quoted = True
                following = source[self.position + 1:self.position + 2]
                if following and following != "\n":
                    parts.append(following)
                self.position += 2
            elif char == "'":
                quoted = True
                end = source.find("'", self.position + 1)
                if end < 0:
                    raise ParseError("閉じていない単引用符")
                parts.append(source[self.position + 1:end])
                self.position = end + 1
            elif char == '"':
                quoted = True
                value, expanded, self.position = read_double(source, self.position, self.subs)
                parts.append(value)
                dynamic = dynamic or expanded
            elif char == "$":
                # `$'[['` and `$"if"` are quoted words to bash, not reserved words.
                quoted = quoted or source.startswith(("$'", '$"'), self.position)
                value, expanded, self.position = read_dollar(source, self.position, self.subs)
                parts.append(value)
                dynamic = dynamic or expanded
            else:  # backtick
                end = backtick_end(source, self.position)
                self.subs.append(unescape_backtick(source[self.position + 1:end]))
                parts.append(source[self.position:end + 1])
                dynamic = True
                self.position = end + 1
        return Word("".join(parts), dynamic, quoted, has_brace_expansion("".join(bare)))


def split_commands(tokens: list[tuple[str, object]]) -> list[SimpleCommand]:
    commands: list[SimpleCommand] = []
    current = SimpleCommand()
    for kind, value in tokens:
        if kind == "op":
            if current.words or current.redirects:
                commands.append(current)
            current = SimpleCommand()
        elif isinstance(value, Word):
            current.words.append(value)
        elif isinstance(value, Redirect):
            current.redirects.append((len(current.words), value))
    if current.words or current.redirects:
        commands.append(current)
    return commands


# ------------------------------------------------------------------ verdicts


def program_name(word: str) -> str:
    name = word.rsplit("/", 1)[-1].rsplit("\\", 1)[-1]
    if name.lower().endswith(".exe"):
        name = name[:-4]
    return name.lower()


def redirect_reasons(command: SimpleCommand) -> list[str]:
    words = command.words
    start = 0
    # A quoted `if` or `[[` is an ordinary word to bash, so `"[[" a > f` writes f.
    while start < len(words) and words[start].text in PREFIX_KEYWORDS and not words[start].quoted:
        start += 1
    comparison_end = -1
    # After a redirection (`> f [[ a ]]`, `! > f [[ a ]]`) `[[` is no longer a reserved word.
    redirected_before = any(position <= start for position, _ in command.redirects)
    if start < len(words) and words[start].text == "[[" and not words[start].quoted and not redirected_before:
        # Inside [[ ... ]], < and > compare strings.
        comparison_end = next((index for index in range(start, len(words)) if words[index].text == "]]"),
                              len(words))
    found: list[str] = []
    for position, redirect in command.redirects:
        if position <= comparison_end or redirect.op in ("<", "<<", "<<-", "<<<", "<&"):
            continue
        target = redirect.target.text if redirect.target else ""
        if target in NULL_SINKS:
            continue
        if redirect.target and redirect.target.dynamic and target.startswith((">(", "<(")):
            continue  # a process substitution; its command is checked as a substitution
        if redirect.op == ">&" and re.fullmatch(r"\d+-?|-", target):
            continue  # 2>&1 style descriptor duplication
        found.append(f"出力リダイレクト `{redirect.fd}{redirect.op} {target}` はファイルを書く")
    return found


def iter_options(args: list[str], short_with_value: str = "", long_with_value: frozenset[str] | set[str] = frozenset(),
                 paired: str = "") -> Iterator[tuple[str | None, str | None]]:
    """Yield (option, value) pairs; operands come as (None, word). Stops reading options at `--`."""
    index = 0
    while index < len(args):
        word = args[index]
        if word == "--":
            for operand in args[index + 1:]:
                yield None, operand
            return
        if word.startswith("--"):
            name, equals, value = word.partition("=")
            if equals:
                yield name, value
            elif name in long_with_value:
                yield name, args[index + 1] if index + 1 < len(args) else None
                index += 1
            else:
                yield name, None
        elif word.startswith("-") and len(word) > 1:
            position = 1
            while position < len(word):
                letter = word[position]
                if letter in paired:
                    yield "-" + word[position:position + 2], None
                    position += 2
                    continue
                if letter in short_with_value:
                    rest = word[position + 1:]
                    if rest:
                        yield "-" + letter, rest
                    else:
                        yield "-" + letter, args[index + 1] if index + 1 < len(args) else None
                        index += 1
                    break
                yield "-" + letter, None
                position += 1
        else:
            yield None, word
        index += 1


def skip_options(program: str, args: list[str], short_flags: str = "", short_with_value: str = "",
                 long_flags: frozenset[str] | set[str] = frozenset(),
                 long_with_value: frozenset[str] | set[str] = frozenset(),
                 numeric: bool = False) -> tuple[int, set[str]]:
    """Index of the first operand after a wrapper's options, and the options seen.

    An option outside the table raises Blocked: the hook cannot tell where the
    wrapped program starts.
    """
    seen: set[str] = set()
    index = 0
    while index < len(args):
        word = args[index]
        if word == "--":
            return index + 1, seen
        if word.startswith("--"):
            name, equals, _ = word.partition("=")
            if name in long_with_value:
                seen.add(name)
                index += 1 if equals else 2
                continue
            if name in long_flags and not equals:
                seen.add(name)
                index += 1
                continue
            raise Blocked(f"{program} の未知のオプション `{word}` の後ろを判定できない")
        if word.startswith("-") and len(word) > 1:
            if numeric and word[1:].isdigit():
                index += 1
                continue
            position = 1
            consumed_next = False
            while position < len(word):
                letter = word[position]
                if letter in short_with_value:
                    seen.add("-" + letter)
                    consumed_next = position + 1 == len(word)
                    break
                if letter not in short_flags:
                    raise Blocked(f"{program} の未知のオプション `{word}` の後ろを判定できない")
                seen.add("-" + letter)
                position += 1
            index += 2 if consumed_next else 1
            continue
        return index, seen
    return index, seen


def unwrap(program: str, args: list[Word]) -> list[Word] | None:
    """Words of the program a wrapper runs; None when it runs nothing."""
    texts = [word.text for word in args]
    if program == "env":
        index, seen = skip_options(program, texts, short_flags="i0v", short_with_value="uCS",
                                   long_flags={"--ignore-environment", "--null", "--debug"},
                                   long_with_value={"--unset", "--chdir", "--split-string"})
        if seen & {"-S", "--split-string"}:
            raise Blocked("env -S は文字列を分けて実行するため判定できない")
        while index < len(args) and (texts[index] == "-" or ENV_ASSIGNMENT_PATTERN.match(texts[index])):
            if PROGRAM_VARIABLE.match(texts[index]):
                raise Blocked(program_variable_reason(texts[index]))
            index += 1
    elif program == "command":
        index, seen = skip_options(program, texts, short_flags="pvV")
        if seen & {"-v", "-V"}:
            return None
    elif program == "exec":
        index, _ = skip_options(program, texts, short_flags="cl", short_with_value="a")
    elif program == "nice":
        index, _ = skip_options(program, texts, short_with_value="n", long_with_value={"--adjustment"},
                                numeric=True)
    elif program in ("nohup", "builtin"):
        index, _ = skip_options(program, texts)
    elif program == "setsid":
        index, _ = skip_options(program, texts, short_flags="cfw",
                                long_flags={"--ctty", "--fork", "--wait"})
    elif program == "busybox":
        if not texts or texts[0].startswith("-"):
            return None  # --list, --help
        index = 0
    elif program == "time":
        index, seen = skip_options(program, texts, short_flags="pvqa", short_with_value="fo",
                                   long_flags={"--portability", "--verbose", "--quiet", "--append"},
                                   long_with_value={"--format", "--output"})
        if seen & {"-o", "--output"}:
            raise Blocked("time -o はファイルを書く")
    elif program == "timeout":
        index, _ = skip_options(program, texts, short_flags="v", short_with_value="sk",
                                long_flags={"--foreground", "--preserve-status", "--verbose"},
                                long_with_value={"--signal", "--kill-after"})
        index += 1  # the duration
    else:  # stdbuf
        index, _ = skip_options(program, texts, short_with_value="ioe",
                                long_with_value={"--input", "--output", "--error"})
    rest = args[index:]
    return rest or None


WRAPPERS = {"env", "command", "exec", "nice", "nohup", "time", "timeout", "stdbuf", "builtin", "setsid",
            "busybox"}


def program_variable_reason(word: str) -> str:
    name = re.split(r"[\[+=]", word, maxsplit=1)[0]
    return f"変数 {name} は git やページャーに別のプログラムを動かさせうる"


def xargs_reasons(args: list[Word], command: SimpleCommand, depth: int) -> list[str]:
    texts = [word.text for word in args]
    replace: str | None = None
    index = 0
    while index < len(texts):
        word = texts[index]
        if word == "--":
            index += 1
            break
        if word.startswith("--"):
            name, equals, value = word.partition("=")
            if name in {"--arg-file", "--delimiter", "--max-args", "--max-procs", "--max-chars",
                        "--process-slot-var"}:
                index += 1 if equals else 2
                continue
            if name in {"--eof", "--replace", "--max-lines"}:  # optional value, after `=` only
                if name == "--replace":
                    replace = value if equals else "{}"
                index += 1
                continue
            if name in {"--null", "--interactive", "--no-run-if-empty", "--verbose", "--exit",
                        "--open-tty", "--show-limits"}:
                index += 1
                continue
            return [f"xargs の未知のオプション `{word}` の後ろを判定できない"]
        if word.startswith("-") and len(word) > 1:
            position, consumed_next = 1, False
            while position < len(word):
                letter = word[position]
                if letter in "adEILnPs":
                    consumed_next = position + 1 == len(word)
                    if letter == "I":
                        replace = word[position + 1:] or (texts[index + 1] if index + 1 < len(texts) else "")
                    break
                if letter in "eil":  # optional value, attached only
                    if letter == "i":
                        replace = word[position + 1:] or "{}"
                    break
                if letter not in "0prtxo":
                    return [f"xargs の未知のオプション `{word}` の後ろを判定できない"]
                position += 1
            index += 2 if consumed_next else 1
            continue
        break
    rest = args[index:]
    if not rest:
        return []
    if replace and replace in rest[0].text:
        return ["xargs が標準入力の値でコマンド名を決めるため、何を実行するか判定できない"]
    program = program_name(rest[0].text)
    if program in ARGUMENT_SENSITIVE or PYTHONS.match(program) or PIPS.match(program):
        return [f"xargs は標準入力の値を {program} の引数に足すため、書き込みかを判定できない"]
    return command_reasons(SimpleCommand(rest, command.redirects), depth)


def shell_reasons(args: list[Word], command: SimpleCommand, depth: int) -> list[str]:
    texts = [word.text for word in args]
    index = 0
    runs_string = reads_stdin = False
    while index < len(texts):
        word = texts[index]
        if word in ("--", "-"):
            index += 1
            break
        if word.startswith("--"):
            if word in ("--version", "--help"):
                return []
            index += 2 if word in ("--rcfile", "--init-file") else 1
            continue
        if len(word) > 1 and word[0] in "-+":
            letters = word[1:]
            runs_string = runs_string or "c" in letters
            reads_stdin = reads_stdin or "s" in letters
            index += 1 + letters.count("o") + letters.count("O")
            continue
        break
    operands = args[index:]
    if runs_string:
        return reasons(operands[0].text, depth + 1) if operands else []
    if operands and not reads_stdin and operands[0].text not in STDIN_PATHS:
        if operands[0].dynamic:
            return ["シェルが読むスクリプトが展開で決まり、中身を判定できない"]
        return []  # a script file: out of scope like any interpreter
    for _, redirect in reversed(command.redirects):
        if redirect.fd not in ("", "0"):
            continue
        if redirect.op in ("<<", "<<-"):
            return reasons(redirect.body or "", depth + 1)
        if redirect.op == "<<<":
            return reasons(redirect.target.text if redirect.target else "", depth + 1)
        if redirect.op == "<":
            return []  # a script file
    return ["シェルが標準入力からスクリプトを読む形は、中身を判定できない"]


def git_reasons(args: list[str]) -> list[str]:
    index = 0
    while index < len(args) and args[index].startswith("-"):
        option = args[index]
        name, equals, _ = option.partition("=")
        if option in GIT_GLOBAL_WITH_VALUE:
            index += 2
        elif name in GIT_GLOBAL_WITH_VALUE and equals:
            index += 1
        elif option == "-c":
            key = args[index + 1].partition("=")[0] if index + 1 < len(args) else ""
            if not GIT_SAFE_CONFIG.match(key):
                return [f"git -c {key} は設定経由で別のプログラムを動かしうる"]
            index += 2
        elif option in GIT_GLOBAL_FLAGS:
            index += 1
        elif option in GIT_GLOBAL_INFO:
            return []
        else:
            return [f"git の大域オプション `{option}` は読み取りの許可リストに無い"]
    if index >= len(args):
        return []
    subcommand, tail = args[index], args[index + 1:]
    # Subcommands built on parse-options read `--end-of-options` as `--`, others as a word.
    # Both readings are checked: `git stash --end-of-options show` pushes a stash.
    if "--end-of-options" in tail and ("--" not in tail or tail.index("--end-of-options") < tail.index("--")):
        end = tail.index("--end-of-options")
        found = git_subcommand_reasons(subcommand, [*tail[:end], "--", *tail[end + 1:]])
        if found:
            return found
    return git_subcommand_reasons(subcommand, tail)


def git_subcommand_reasons(subcommand: str, tail: list[str]) -> list[str]:
    # Options are read before `--` only. The words after it are operands, even when they
    # start with `-`; operands is None when there is no `--`.
    options, operands = tail, None
    if "--" in tail:
        options, operands = tail[:tail.index("--")], tail[tail.index("--") + 1:]
    if any(long_option_in(word, {"--output"}) for word in options):
        return [f"git {subcommand} --output はファイルを書く"]
    found = git_program_reasons(subcommand, options, operands or [])
    if found or subcommand in GIT_READ_SUBCOMMANDS:
        return found
    check = GIT_READ_FORMS.get(subcommand)
    if check is None:
        return [f"git {subcommand} は読み取りの許可リストに無い"]
    if check(options, operands):
        return []
    return [f"`git {' '.join([subcommand, *tail[:1]])}` は working tree / index / 参照 / 設定を変える"]


def long_option_in(word: str, options: set[str]) -> bool:
    """Whether word is one of the long options, or an abbreviation of one (git accepts unique prefixes)."""
    name = word.partition("=")[0]
    return name.startswith("--") and len(name) > 2 and any(option.startswith(name) for option in options)


def git_program_reasons(subcommand: str, options: list[str], operands: list[str]) -> list[str]:
    """Options of otherwise read-only subcommands that run a program or write a local ref."""
    if subcommand == "grep" and any(bundle_has(word, "O", stops="efABCm")
                                    or long_option_in(word, {"--open-files-in-pager"}) for word in options):
        return ["git grep -O は一致したファイルを引数に別のプログラムを動かす"]
    # `--exec` is a hidden alias of `--upload-pack`; `-u` is blocked too although git 2.56 has no such switch.
    if subcommand == "ls-remote" and any(long_option_in(word, {"--upload-pack", "--exec"})
                                         or bundle_has(word, "u", stops="o") for word in options):
        return ["git ls-remote --upload-pack / --exec は別のプログラムを動かす"]
    if subcommand == "fetch":
        return git_fetch_reasons(options, operands)
    if subcommand == "archive" and any(long_option_in(word, {"--exec"}) for word in options):
        return ["git archive --exec は別のプログラムを動かす"]
    return []


def git_fetch_reasons(options: list[str], operands: list[str]) -> list[str]:
    """fetch passes with options from GIT_FETCH_* only, and no `src:dst` refspec after the remote."""
    positional: list[str] = []
    index = 0
    while index < len(options):
        word = options[index]
        index += 1
        if word.startswith("--"):
            name, equals, _ = word.partition("=")
            if name in GIT_FETCH_WITH_VALUE:
                index += 0 if equals else 1
            elif name not in GIT_FETCH_FLAGS or (equals and name != "--recurse-submodules"):
                return [f"git fetch {name} は読み取りの許可リストに無い（参照や設定を書きうる）"]
        elif word.startswith("-") and len(word) > 1:
            for position, letter in enumerate(word[1:], start=1):
                if letter in GIT_FETCH_SHORT_WITH_VALUE:
                    index += 1 if position == len(word) - 1 else 0
                    break
                if letter not in GIT_FETCH_SHORT_FLAGS:
                    return [f"git fetch -{letter} は読み取りの許可リストに無い（参照や設定を書きうる）"]
        else:
            positional.append(word)
    if any(":" in word for word in [*positional, *operands][1:]):
        return ["git fetch の `src:dst` の refspec はローカルの参照を書きうる"]
    return []


def git_list_mode_is_read(options: list[str], operands: list[str] | None, write_letters: str,
                          write_flags: set[str], list_mode: set[str], list_letters: str,
                          numbered_list: bool = False) -> bool:
    """branch / tag: no write option, and a positional word only as a list-mode pattern."""
    listing = False
    for word in options:
        if word.startswith("--"):
            if long_option_in(word, write_flags):
                return False
            listing = listing or word.partition("=")[0] in list_mode
        elif word.startswith("-") and len(word) > 1:
            if numbered_list and word.startswith("-n"):  # `git tag -n<num>` lists annotations
                listing = True
                continue
            if any(letter in write_letters for letter in word[1:]):
                return False
            listing = listing or any(letter in list_letters for letter in word[1:])
    named = bool(operands) or any(not word.startswith("-") for word in options)
    return listing or not named


def git_branch_is_read(options: list[str], operands: list[str] | None) -> bool:
    return git_list_mode_is_read(options, operands, GIT_BRANCH_WRITE_LETTERS, GIT_BRANCH_WRITE_FLAGS,
                                 GIT_BRANCH_LIST_MODE, "l")


def git_tag_is_read(options: list[str], operands: list[str] | None) -> bool:
    return git_list_mode_is_read(options, operands, GIT_TAG_WRITE_LETTERS, GIT_TAG_WRITE_FLAGS,
                                 GIT_TAG_LIST_MODE, "lv", numbered_list=True)


def git_config_is_read(options: list[str], operands: list[str] | None) -> bool:
    positional: list[str] = []
    flags: list[str] = []
    index = 0
    while index < len(options):
        word = options[index]
        if word in GIT_CONFIG_WITH_VALUE:
            index += 2
            continue
        if word.startswith("-"):
            flags.append(word.partition("=")[0])
        else:
            positional.append(word)
        index += 1
    positional.extend(operands or [])
    # A write option blocks before `get` / `list` is read: `git config get --edit`.
    if any(bundle_has(flag, "e", stops="f") or long_option_in(flag, GIT_CONFIG_WRITE_FLAGS) for flag in flags):
        return False
    if positional and positional[0] in ("get", "list"):
        return True
    if positional and positional[0] in ("set", "unset", "rename-section", "remove-section", "edit"):
        return False
    return any(flag in GIT_CONFIG_READ_FLAGS for flag in flags) or len(positional) <= 1


def git_symbolic_ref_is_read(options: list[str], operands: list[str] | None) -> bool:
    if any(bundle_has(word, "d", stops="m") or long_option_in(word, {"--delete"}) for word in options):
        return False
    positional: list[str] = []
    skip = False
    for word in options:
        if skip:
            skip = False
        elif word == "-m":
            skip = True
        elif not word.startswith("-"):
            positional.append(word)
    return len(positional) + len(operands or []) <= 1


def verb_form(verbs: set[str | None], with_value: frozenset[str] | set[str] = frozenset()
              ) -> Callable[[list[str], list[str] | None], bool]:
    """remote, stash, notes, ...: the first operand names the action. A `--` before it is
    blocked: `git stash -- x` pushes a stash, `git remote -- add ...` adds a remote."""
    def check(options: list[str], operands: list[str] | None) -> bool:
        verb = first_operand(options, with_value)
        return verb in verbs and (verb is not None or operands is None)
    return check


def first_operand(options: list[str], with_value: frozenset[str] | set[str] = frozenset()) -> str | None:
    index = 0
    while index < len(options):
        word = options[index]
        if word in with_value:
            index += 2
        elif word.startswith("-"):
            index += 1
        else:
            return word
    return None


GIT_READ_FORMS = {
    "branch": git_branch_is_read,
    "tag": git_tag_is_read,
    "config": git_config_is_read,
    "symbolic-ref": git_symbolic_ref_is_read,
    "remote": verb_form({None, "show", "get-url"}),
    "stash": verb_form({"list", "show"}),
    "worktree": verb_form({"list"}),
    "submodule": verb_form({None, "status", "summary"}),
    "notes": verb_form({None, "list", "show"}, {"--ref"}),
    "reflog": verb_form({None, "show", "exists", "list"}),
    "bisect": verb_form({"log", "view", "visualize", "terms"}),
    "bundle": verb_form({"verify", "list-heads"}),
    # The words after `--` are paths for these three.
    "apply": lambda options, _: any(word in ("--check", "--stat", "--numstat", "--summary") for word in options)
    and not any(long_option_in(word, {"--apply", "--build-fake-ancestor"}) for word in options),
    "format-patch": lambda options, _: "--stdout" in options
    and not any(bundle_has(word, "o", stops="v") or long_option_in(word, {"--output-directory"})
                for word in options),
    "archive": lambda options, _: not any(bundle_has(word, "o", stops="") for word in options),
}


def gh_reasons(args: list[str]) -> list[str]:
    if args in (["--version"], ["--help"], ["-h"]):
        return []
    positional: list[str] = []
    index = 0
    while index < len(args) and len(positional) < 2:
        word = args[index]
        if word in ("-R", "--repo", "--hostname"):
            index += 2
            continue
        if word.startswith("-"):
            if not word.startswith(("-R", "--repo=", "--hostname=")):
                # gh takes the word after an unknown flag as its value: `gh issue --x view close 5` closes.
                return [f"gh の動詞より前のフラグ `{word}` は、どの動詞が動くかを判定できない"]
        else:
            positional.append(word)
            if word == "api":
                return gh_api_reasons(args[index + 1:])
            if word in GH_READ_GROUPS:
                return []
        index += 1
    if not positional:
        return []
    verbs = GH_READ.get(positional[0])
    if verbs is not None and len(positional) > 1 and positional[1] in verbs:
        return []
    return [f"`gh {' '.join(positional)}` は読み取りの許可リストに無い（GitHub を変えうる）"]


def gh_api_reasons(args: list[str]) -> list[str]:
    method: str | None = None
    endpoint: str | None = None
    fields: list[str] = []
    for option, value in iter_options(args, short_with_value="XfFHqtp",
                                      long_with_value={"--method", "--field", "--raw-field", "--input",
                                                       *GH_API_WITH_VALUE}):
        if option is None:
            endpoint = endpoint or value
        elif option in ("-X", "--method"):
            method = (value or "").upper()
        elif option in ("-f", "-F", "--field", "--raw-field"):
            fields.append(value or "")
        elif option == "--input":
            return ["gh api --input は本文を送る"]
    if method and method != "GET":
        return [f"gh api -X {method} は GitHub を変える"]
    if not fields or method == "GET":
        return []
    if endpoint == "graphql":
        for item in fields:
            key, _, query = item.partition("=")
            if key != "query":
                continue
            if query.startswith("@"):
                return ["gh api graphql の query をファイルから読む形は、中身を判定できない"]
            if re.search(r"\bmutation\b", query, re.IGNORECASE):
                return ["gh api graphql の mutation は GitHub を変える"]
        return []
    return ["gh api に -f / -F を付けると POST になり GitHub を変える"]


def pip_reasons(args: list[str], program: str) -> list[str]:
    command = first_operand(args, PIP_GLOBAL_WITH_VALUE)
    if command in PIP_WRITE:
        return [f"{program} {command} は環境やファイルを書く"]
    return []


def uv_reasons(args: list[str]) -> list[str]:
    operands: list[str] = []
    index = 0
    while index < len(args) and len(operands) < 2:
        word = args[index]
        if word in UV_GLOBAL_WITH_VALUE:
            index += 2
            continue
        if not word.startswith("-"):
            operands.append(word)
        index += 1
    if not operands:
        return []
    if operands[0] in UV_WRITE or (len(operands) > 1 and operands[1] in UV_WRITE_PAIRS.get(operands[0], ())) \
            or (operands[0] == "version" and len(operands) > 1):  # `uv version 1.2` / `--bump patch`
        return [f"uv {' '.join(operands)} は環境やファイルを書く"]
    if any(word.startswith("-o") or word.partition("=")[0] == "--output-file" for word in args):
        return ["uv の -o / --output-file はファイルを書く"]
    return []


def python_reasons(args: list[str]) -> list[str]:
    index = 0
    while index < len(args):
        word = args[index]
        index += 1
        if word in ("-", "--") or not word.startswith("-"):
            return []  # a script or stdin: out of scope
        if word.startswith("--"):
            continue
        for position in range(1, len(word)):
            letter = word[position]
            if letter == "c":
                return []  # a code string: out of scope
            if letter in "mXW":
                value = word[position + 1:]
                if not value:
                    value = args[index] if index < len(args) else ""
                    index += 1
                if letter == "m":
                    return python_module_reasons(value, args[index:])
                break
    return []


def python_module_reasons(module: str, args: list[str]) -> list[str]:
    if module == "pip":
        return pip_reasons(args, "python -m pip")
    if module in ("venv", "virtualenv", "ensurepip"):
        return [f"python -m {module} は環境を作る"]
    return []


def curl_reasons(args: list[str]) -> list[str]:
    if any(word.startswith(CURL_EXPAND) for word in args):
        # The variable may come from `--variable` or from a config file the hook cannot read.
        if any("{{" in word for word in args):
            return ["curl --expand- の値の {{…}} は、展開した後の中身を判定できない"]
        # Every word is rewritten: iter_options tells an option from an operand after `--`, and
        # a `--` may be the value of an option (`-H -- --expand-output o.txt`).
        args = ["--" + word[len(CURL_EXPAND):] if word.startswith(CURL_EXPAND) and word != CURL_EXPAND
                else word for word in args]
    for option, value in iter_options(args, CURL_SHORT_WITH_VALUE, CURL_LONG_WITH_VALUE):
        if option == "--variable" or (option and option not in CURL_KNOWN_LONG
                                      and long_option_in(option, {"--variable"})):
            return ["curl --variable は --expand- で展開する値を決め、判定を難しくする"]
        if option in CURL_WRITE_ALWAYS:
            return [f"curl {option} はファイルを書く"]
        if option in CURL_WRITE_TO_FILE and value not in ("-", None) and value not in NULL_SINKS:
            return [f"curl {option} {value} はファイルを書く"]
        if option in CURL_STATE_FILES and value not in NULL_SINKS:
            return [f"curl {option} は転送の後にファイルを書く"]
        if option in ("-w", "--write-out") and value and ("%output{" in value or value.startswith("@")):
            return ["curl -w の %output{} はファイルを書く（@file の書式は中身を判定できない）"]
        if option in ("-K", "--config"):
            return ["curl -K は設定ファイルの引数を使い、中身を判定できない"]
        if option and option not in CURL_KNOWN_LONG and long_option_in(option, CURL_WRITE_LONG):
            return [f"curl {option} は書き込みのオプションの省略形として読む"]
    return []


def wget_reasons(args: list[str]) -> list[str]:
    output: str | None = None
    passes = False
    for option, value in iter_options(args, WGET_SHORT_WITH_VALUE, WGET_LONG_WITH_VALUE, paired="n"):
        if option is None:
            continue  # a URL
        if option in WGET_LONG_FLAGS and value is not None:  # `--spider=off` turns the option off
            return [f"wget {option}={value} は値で意味が変わるため判定しない"]
        if option in ("-b", "--background"):
            return ["wget -b は後ろへ回り、ログを wget-log へ書く"]
        if option in ("-e", "--execute"):
            return ["wget -e は wgetrc のコマンドを実行し、書き込み先を変えうる"]
        if long_option_in(option, WGET_SIDE_FILES):
            return [f"wget {option} はファイルを書く"]
        if option in ("-o", "-a", "--output-file", "--append-output"):
            if value not in NULL_SINKS:
                return [f"wget {option} はログをファイルへ書く"]
        elif option in ("-O", "--output-document"):
            output = value
        elif option in ("--version", "--help", "-V", "-h", "--spider"):
            passes = True
        elif option not in WGET_SHORT_FLAGS | WGET_LONG_FLAGS | WGET_LONG_WITH_VALUE \
                and option[1:] not in WGET_SHORT_WITH_VALUE:
            return [f"wget {option} は読み取りの許可リストに無い（再帰、省略形、書き込みのオプションなど）"]
    if output is not None:
        if output == "-" or output in NULL_SINKS:
            return []
        return [f"wget -O {output} はファイルを書く"]
    if passes:
        return []
    return ["wget はファイルを書く（`-O -` で標準出力へ出す形だけ通す）"]


def sort_reasons(args: list[str]) -> list[str]:
    for option, _ in iter_options(args, "kotST", {"--key", "--field-separator", "--output", "--buffer-size",
                                                  "--temporary-directory", "--batch-size", "--parallel"}):
        if option == "-o" or (option and long_option_in(option, {"--output"})):  # GNU takes `--out`
            return ["sort -o はファイルを書く"]
    return []


def cmake_reasons(args: list[str]) -> list[str]:
    """cmake passes only as `-E <read verb>` or an information option; anything else configures or builds."""
    if "-E" in args:
        position = args.index("-E") + 1
        verb = args[position] if position < len(args) else ""
        if verb in CMAKE_E_READ_VERBS:
            return []
        return [f"cmake -E {verb} はファイルを変える"]
    first = args[0].partition("=")[0] if args else ""
    if first in CMAKE_INFO or first.startswith("--help-"):
        return []
    return ["cmake は build directory へ書く（親か build 担当 agent が回す）"]


def perl_in_place(word: str) -> bool:
    """Whether a perl switch bundle (`-pi`, `-0777pi`, `-lpi.bak`) turns on -i."""
    if not word.startswith("-") or word.startswith("--"):
        return False
    position = 1
    while position < len(word):
        char = word[position]
        position += 1
        if char == "i":
            return True
        if char == "0" and word[position:position + 1] in ("x", "X"):  # -0x<hex>
            position += 1
            while position < len(word) and word[position] in "0123456789abcdefABCDEF":
                position += 1
        elif char in "0l":  # -0<octal>, -l<octal>
            while position < len(word) and word[position] in "01234567":
                position += 1
        elif char in "CdDeEFImMVx":  # takes the rest of the word or the next one
            return False
    return False


def bundle_has(word: str, letter: str, stops: str) -> bool:
    """Whether a short-option bundle (`-ni`, `-pi.bak`) holds letter before an option that takes the rest."""
    if not word.startswith("-") or word.startswith("--"):
        return False
    for char in word[1:]:
        if char == letter:
            return True
        if char in stops:
            return False
    return False


def strip_keywords(words: list[Word]) -> list[Word]:
    while words:
        head = words[0].text
        if head == "coproc" and len(words) > 2 and words[2].text == "{":
            words = words[3:]  # coproc NAME { ...; }
        elif head in PREFIX_KEYWORDS:
            words = words[1:]
        elif head == "function":
            words = words[2:]
        elif head in ("for", "select") and len(words) > 2 and words[2].text == "do":
            words = words[3:]  # `for x do ...`: the list defaults to "$@" and `do` follows the name
        elif head in HEADER_KEYWORDS:
            return []  # `for x in ...`, `case x in pattern`: the words are not run
        else:
            break
    return words


def unknown_program(word: Word) -> str | None:
    """Why the command name cannot be known before the shell expands it, or None."""
    if word.dynamic:
        return f"コマンド名 `{word.text}` が展開を含み、何を実行するか判定できない"
    if word.text not in ("[", "[[") and EXPANDED_NAME.search(word.text):
        return f"コマンド名 `{word.text}` がブレース展開やグロブを含み、何を実行するか判定できない"
    return None


def command_reasons(command: SimpleCommand, depth: int) -> list[str]:
    words = strip_keywords(command.words)
    braced = next((word.text for word in words if word.braced), None)
    if braced is not None:  # `sed {-i,s/a/b/} f` runs `sed -i s/a/b/ f`
        return [f"`{braced}` のブレース展開は、展開後の語を判定できない"]
    try:
        while words:
            first = words[0]
            if ENV_ASSIGNMENT_PATTERN.match(first.text):
                if PROGRAM_VARIABLE.match(first.text):  # before any command, or on its own
                    return [program_variable_reason(first.text)]
                words = words[1:]
                continue
            unknown = unknown_program(first)
            if unknown:
                return [unknown]
            program = program_name(first.text)
            if program not in WRAPPERS:
                break
            unwrapped = unwrap(program, words[1:])
            if unwrapped is None:
                return []
            words = strip_keywords(unwrapped)  # `time { ...; }`, `time ! cmd`
    except Blocked as blocked:
        return [str(blocked)]
    if not words:
        return []
    program = program_name(words[0].text)
    args = [word.text for word in words[1:]]
    if program == "sudo":
        return ["sudo は別のユーザーで実行するため止める"]
    if program in OPAQUE_RUNNERS:
        return [f"{program} は後ろのコマンドを guard の判定できない形で実行する"]
    if program == "xargs":
        return xargs_reasons(words[1:], command, depth)
    if program in SHELLS:
        return shell_reasons(words[1:], command, depth)
    if program == "git":
        return git_reasons(args)
    if program.startswith("git-"):
        return [f"`{program}` は git の下位コマンドの実体を直接呼ぶため、判定しない"]
    if program in DECLARE_BUILTINS:
        variable = next((word for word in args if PROGRAM_VARIABLE.match(word)), None)
        if variable is not None:  # `export GIT_EXTERNAL_DIFF=x; git diff`
            return [program_variable_reason(variable)]
    rg_options = args[:args.index("--")] if "--" in args else args
    if program == "rg" and any(word == "--pre" or word.startswith("--pre=") for word in rg_options):
        return ["rg --pre はファイルごとに別のプログラムを動かす"]
    if program == "rg" and any(word == "--hostname-bin" or word.startswith("--hostname-bin=")
                               for word in rg_options):
        return ["rg --hostname-bin は別のプログラムを動かす"]
    if program == "gh":
        return gh_reasons(args)
    if PIPS.match(program):
        return pip_reasons(args, program)
    if PYTHONS.match(program):
        return python_reasons(args)
    if program == "uv":
        return uv_reasons(args)
    if program in WRITE_PROGRAMS:
        return [f"{program} はファイルシステムを変える"]
    if program == "find" and any(word in FIND_WRITE_ACTIONS for word in args):
        return ["find -delete / -exec / -fprint はファイルを変えうる"]
    if program == "sed" and any(long_option_in(word, {"--in-place"})  # GNU takes `--i`
                                or bundle_has(word, "i", stops="efl") for word in args):
        return ["sed -i はファイルを書き換える"]
    if program == "perl" and any(perl_in_place(word) for word in args):
        return ["perl -i はファイルを書き換える"]
    if CLANG_FORMATS.match(program) and any(word in ("-i", "--i") for word in args):
        return ["clang-format -i はファイルを書き換える"]
    if program == "sort":
        return sort_reasons(args)
    if program == "curl":
        return curl_reasons(args)
    if program == "wget":
        return wget_reasons(args)
    if program == "cmake":
        return cmake_reasons(args)
    if program in BUILD_PROGRAMS:
        return [f"{program} は build directory へ書く（親か build 担当 agent が回す）"]
    return []


def reasons(command: str, depth: int = 0) -> list[str]:
    if depth > MAX_DEPTH:
        raise ParseError("入れ子が深すぎる")
    # Git Bash drops a CR before it reads a line and Linux bash keeps it in the word, so
    # `g<CR>it push` and a heredoc delimiter `EOF<CR>` read differently on the two.
    if "\r" in command:
        raise ParseError("CR を含むコマンドは、bash によって読み方が変わる")
    if "\x00" in command:
        raise ParseError("NUL を含むコマンドは、bash がそこで切る")
    tokens, substitutions = Scanner(command).run()
    found: list[str] = []
    for simple in split_commands(tokens):
        found.extend(redirect_reasons(simple))
        found.extend(command_reasons(simple, depth))
    for substitution in substitutions:
        found.extend(reasons(substitution, depth + 1))
    return found


def decide(raw: bytes) -> list[str]:
    """Reasons to block the call described by the hook's stdin; empty means allow."""
    try:
        payload = json.loads(raw.decode("utf-8"))
    except ValueError:  # UnicodeDecodeError and JSONDecodeError
        return ["guard が入力を読めない（UTF-8 の JSON でない）"]
    if not isinstance(payload, dict):
        return ["guard が入力を読めない（JSON が object でない）"]
    tool_name = payload.get("tool_name")
    if not isinstance(tool_name, str):
        return ["guard が入力を読めない（tool_name が文字列でない）"]
    if tool_name != "Bash":
        return []
    tool_input = payload.get("tool_input")
    command = tool_input.get("command") if isinstance(tool_input, dict) else None
    if not isinstance(command, str):
        return ["guard が入力を読めない（Bash の command が文字列でない）"]
    try:
        return reasons(command)
    except ParseError as error:
        return [f"guard がコマンドを解析できない（{error}）"]


def main() -> int:
    try:
        found = decide(sys.stdin.buffer.read())
    except Exception as error:  # noqa: BLE001 - a bug in the guard blocks rather than lets a write through
        found = [f"guard の内部エラー（{type(error).__name__}: {error}）"]
    if not found:
        return 0
    message = ("read-only agent のため実行を止めました: " + "; ".join(dict.fromkeys(found))
               + "。書き込みが必要なら結論として親へ返してください。\n")
    try:
        # backslashreplace: a lone surrogate from the command cannot turn the block into exit 1
        sys.stderr.buffer.write(message.encode("utf-8", "backslashreplace"))
        sys.stderr.flush()
    except OSError:
        pass  # the reason is lost, the block is not
    return 2


if __name__ == "__main__":
    sys.exit(main())
