#!/usr/bin/env bash
# Runs every libFuzzer target of a build tree from its seed corpus, all at the same time.
# Usage: scripts/run-fuzzers.sh <build-dir> [seconds-per-target]
# Crash inputs go to <build-dir>/fuzz-artifacts/, logs to <build-dir>/<target>.log.
set -euo pipefail

build_dir=${1:?usage: run-fuzzers.sh <build-dir> [seconds-per-target]}
seconds=${2:-60}
repo_root=$(cd "$(dirname "$0")/.." && pwd)
corpus="$build_dir/fuzz-corpus"
artifacts="$build_dir/fuzz-artifacts"
mkdir -p "$artifacts"
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:halt_on_error=1:strict_string_checks=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}

seed_dir() {
  mkdir -p "$corpus/$1"
  printf '%s' "$corpus/$1"
}

cp -a "$repo_root/ipc/testdata/." "$(seed_dir ipc_json_fuzzer)/"

# The dictionary fixtures of the dictionary_fixtures target, valid and broken.
find "$build_dir/dictbuild/fixtures" -name '*.azdic' -print0 |
  while IFS= read -r -d '' file; do
    name=${file#"$build_dir/dictbuild/fixtures/"}
    cp "$file" "$(seed_dir azdic_fuzzer)/${name//\//_}"
  done

# The importer also reads UTF-16 with a BOM and CP932.
text_seeds=$(seed_dir user_dictionary_text_fuzzer)
for file in "$repo_root"/learning/fuzz/corpus/*; do
  name=$(basename "$file")
  cp "$file" "$text_seeds/$name"
  iconv -f UTF-8 -t UTF-16 "$file" >"$text_seeds/utf16-$name"
  iconv -f UTF-8 -t CP932 "$file" >"$text_seeds/cp932-$name"
done

python3 - "$(seed_dir store_only_zip_fuzzer)/backup.zip" <<'PY'
import sys
import zipfile

with zipfile.ZipFile(sys.argv[1], "w", zipfile.ZIP_STORED) as archive:
    archive.writestr("manifest.json", "{}")
    archive.writestr("user_dictionary.tsv", "a\tb\n")
PY

run() {
  local target=$1 binary=$2 max_len=$3
  "$build_dir/$binary" "$corpus/$target" \
    -max_total_time="$seconds" -timeout=5 -max_len="$max_len" -print_final_stats=1 \
    -artifact_prefix="$artifacts/$target-" >"$build_dir/$target.log" 2>&1
}

targets=(ipc_json_fuzzer azdic_fuzzer user_dictionary_text_fuzzer store_only_zip_fuzzer)
run ipc_json_fuzzer ipc/ipc_json_fuzzer 1048577 &
pids=($!)
run azdic_fuzzer core/azdic_fuzzer 65536 &
pids+=($!)
run user_dictionary_text_fuzzer learning/user_dictionary_text_fuzzer 65536 &
pids+=($!)
run store_only_zip_fuzzer inference-host/store_only_zip_fuzzer 65536 &
pids+=($!)

failed=0
for i in "${!targets[@]}"; do
  if wait "${pids[$i]}"; then
    echo "PASS ${targets[$i]}: $(grep 'number_of_executed_units' "$build_dir/${targets[$i]}.log" || true)"
  else
    failed=1
    echo "FAIL ${targets[$i]}"
    tail -n 60 "$build_dir/${targets[$i]}.log"
  fi
done
exit "$failed"
