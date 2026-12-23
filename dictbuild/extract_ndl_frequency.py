"""Regenerates dictbuild/sources/ndl_magazine_frequency.tsv from NDL Ngram Data (magazines).

For every surface whose count dictbuild.adjust_noun_costs needs, the table holds how often the magazine
n-grams count it in 1970 or later, looked up after the preprocessing those n-grams were built
with (lattice-conversion-spec section 8.6). Neither upstream file is part of the repository; the
URLs and SHA256 values are in dictbuild/sources/ndl_magazine_frequency.metadata.json.
"""

from __future__ import annotations

import argparse
import gzip
import json
from pathlib import Path
import re
import sys
import unicodedata
import zipfile
from typing import BinaryIO, Iterable

sys.path.insert(0, str(Path(__file__).resolve().parent))  # also under python -I

import build_bundled  # noqa: E402
import dictbuild  # noqa: E402
import extract_sudachi  # noqa: E402

# sorted-zasshi-allngram.json.gz and, from ndl-lab/ndlngramviewer_v1, ngram_analyzer.json.
NGRAM_SHA256 = "c9b4bc1da3ae161ef12c5cdd677cfde0d1cee13f3fb1356c6d5bc3ab6efa6d45"
ANALYZER_SHA256 = "0be9ec16d706f9e274b95d4de4beeb86a98fd052de59b6bb26af96cfe9a55583"
FIRST_YEAR = 1970
# An n-gram line is "key <tab> total <tab> {"year":count,...}"; year 0 means unknown.
YEAR_COUNT = re.compile(rb'"(\d+)":(\d+)')


def mappings(analyzer: dict) -> dict[str, str]:
    """The normalize_char_filter table of ngram_analyzer.json ("from => to" lines)."""
    table = {}
    for item in analyzer["settings"]["analysis"]["char_filter"]["normalize_char_filter"]["mappings"]:
        source, target = item.split("=>", 1)
        table[source.strip()] = target.strip()
    return table


def expand_iteration_marks(text: str) -> str:
    """A run of n kanji iteration marks repeats the n characters before the run."""
    out: list[str] = []
    start = 0
    while start < len(text):
        if text[start] != "\u3005":
            out.append(text[start])
            start += 1
            continue
        end = start
        while end < len(text) and text[end] == "\u3005":
            end += 1
        repeated = out[-(end - start):]
        out.extend((repeated * (end - start))[:end - start] if repeated else text[start:end])
        start = end
    return "".join(out)


def preprocess(surface: str, table: dict[str, str]) -> str:
    """The n-gram key of `surface`: iteration marks, NFKC and case folding, then `table`.

    These are the steps of the upstream analyzer that can change a dictionary surface, in its
    order; `table` is applied once, longest match first.
    """
    text = unicodedata.normalize("NFKC", expand_iteration_marks(surface)).casefold()
    longest = max(map(len, table), default=0)
    out = []
    start = 0
    while start < len(text):
        for size in range(min(longest, len(text) - start), 0, -1):
            piece = text[start:start + size]
            if piece in table:
                out.append(table[piece])
                start += size
                break
        else:
            out.append(text[start])
            start += 1
    return "".join(out)


def count_since(stream: BinaryIO | gzip.GzipFile, targets: set[bytes],
                first_year: int = FIRST_YEAR) -> dict[bytes, int]:
    """Sums, for each of `targets` that `stream` holds, its counts of `first_year` and later."""
    counts: dict[bytes, int] = {}

    def add(lines: list[bytes]) -> None:
        for line in lines:
            key = line[:line.find(b"\t")]
            if key not in targets:
                continue
            fields = line.split(b"\t")
            years = [(int(year), int(value)) for year, value in YEAR_COUNT.findall(fields[-1])]
            # The year counts add up to the total; anything else means the format is not this one.
            if len(fields) != 3 or key in counts or sum(value for _, value in years) != int(fields[1]):
                raise ValueError(f"unexpected n-gram line for {key.decode('utf-8', 'replace')}")
            counts[key] = sum(value for year, value in years if year >= first_year)

    rest = b""
    while block := stream.read(4 << 20):
        lines = (rest + block).split(b"\n")
        rest = lines.pop()
        add(lines)
    if rest:
        add([rest])
    return counts


def ranked_surfaces(lexicons: list[Path]) -> list[str]:
    """The imported SudachiDict surfaces whose counts dictbuild.adjust_noun_costs needs."""
    variants = frozenset().union(*(extract_sudachi.variant_characters(extract_sudachi.read_lexicon(p))
                                   for p in lexicons))
    def words():
        for lexicon in lexicons:
            for row in extract_sudachi.convert_connections(extract_sudachi.read_lexicon(lexicon),
                                                           variants=variants):
                columns = dict(zip(dictbuild.CONNECTION_COLUMNS, row))
                yield dictbuild.normalize(columns["reading"]), columns["surface"], columns["conn_pos"]

    return sorted(set().union(*dictbuild.noun_groups(words()).values()))


def table_text(surfaces: Iterable[str], table: dict[str, str], counts: dict[bytes, int]) -> str:
    lines = [
        f"# Occurrence counts of {FIRST_YEAR} or later from NDL Ngram Data (magazines), National Diet Library,",
        "# Public Domain Mark 1.0: freely reusable. Edited by the azooKey-Desktop project: only the",
        f"# kanji common nouns of SudachiDict {build_bundled.SUDACHI_REVISION} that share a reading "
        "are listed, with their counts summed",
        "# over those years.",
        "# SPDX-License-Identifier: LicenseRef-PDM-1.0",
        "# Attribution: see THIRD_PARTY_LICENSES. Regenerate with dictbuild/extract_ndl_frequency.py.",
        "\t".join(dictbuild.FREQUENCY_COLUMNS),
    ]
    lines.extend(f"{surface}\t{counts.get(preprocess(surface, table).encode('utf-8'), 0)}"
                 for surface in surfaces)
    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ngrams", required=True, type=Path, help="sorted-zasshi-allngram.json.gz")
    parser.add_argument("--analyzer", required=True, type=Path, help="ngram_analyzer.json")
    parser.add_argument("--cache", required=True, type=Path, help="download cache of build_bundled.py")
    parser.add_argument("--offline", action="store_true", help="use only archives already in --cache")
    parser.add_argument("--output", type=Path, default=build_bundled.NOUN_FREQUENCIES)
    args = parser.parse_args()
    try:
        for path, pinned in ((args.analyzer, ANALYZER_SHA256), (args.ngrams, NGRAM_SHA256)):
            if dictbuild.file_sha256(path) != pinned:
                raise ValueError(f"{path.name} does not match the pinned SHA256")
        table = mappings(json.loads(args.analyzer.read_text(encoding="utf-8")))
        surfaces = ranked_surfaces([build_bundled.fetch(args.cache, name, digest, args.offline)
                                    for name, digest in build_bundled.SUDACHI_ARCHIVES])
        with gzip.GzipFile(args.ngrams, "rb") as stream:
            counts = count_since(stream, {preprocess(s, table).encode("utf-8") for s in surfaces})
        args.output.write_text(table_text(surfaces, table, counts), encoding="utf-8", newline="\n")
    except (OSError, ValueError, KeyError, EOFError, zipfile.BadZipFile) as exc:
        print(f"extract_ndl_frequency: {exc}", file=sys.stderr)
        return 1
    print(f"extract_ndl_frequency: wrote {len(surfaces)} surfaces to {args.output}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
