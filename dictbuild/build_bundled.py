"""Builds the bundled static layers from SHA256-pinned upstreams and authored seeds."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys
import tempfile
import urllib.request

import dictbuild
import extract_sudachi
import bundle_provenance

HERE = Path(__file__).resolve().parent
SUDACHI_REVISION = "20260723"
SUDACHI_BASE_URL = "https://sudachi.s3.ap-northeast-1.amazonaws.com/sudachidict-raw"
# Raw lexicons of the SudachiDict release; core = small_lex + core_lex.
SUDACHI_ARCHIVES = (
    ("small_lex.zip", "b578ac9545899783d5d7e30d5d78d5d9dcf40b36965d4af0663ec2eb041c1093"),
    ("core_lex.zip", "a2b39e1572adab08a649b1390b134517adc55f1d733c59358b113298788bf31c"),
)
# The connection matrix of the same id space. It sits directly under the raw distribution,
# outside the per-release directories, so it is pinned by SHA256 alone (azdic spec section 15.12).
MATRIX_ARCHIVE = ("matrix.def.zip", "3ccaed582481b31be170c7200cf1cb2856f2d14c2fa601b3692d97dbad5a3bd1")
PINNED_ARCHIVES = (*SUDACHI_ARCHIVES, MATRIX_ARCHIVE)
LAYER = "sudachi_lexicon"
LATTICE_CORE = "lattice_core"
TECHNICAL_LAYER = "technical_terms_lexicon"
# Corpus counts that rank the nouns of one reading in CONN (lattice-conversion-spec section 8.6).
NOUN_FREQUENCIES = HERE / "sources" / "ndl_magazine_frequency.tsv"


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def fetch(cache: Path, name: str, expected: str, offline: bool, directory: str = SUDACHI_REVISION) -> Path:
    """Returns the cached upstream archive `directory/name`, downloading it unless `offline`."""
    path = cache / directory / name if directory else cache / name
    if path.is_file() and sha256(path) == expected:
        return path
    if offline:
        raise ValueError(f"{path} is missing or does not match the pinned SHA256")
    path.parent.mkdir(parents=True, exist_ok=True)
    partial = path.with_suffix(".part")
    url = f"{SUDACHI_BASE_URL}/{directory}/{name}" if directory else f"{SUDACHI_BASE_URL}/{name}"
    print(f"build_bundled: downloading {url}", file=sys.stderr)
    with urllib.request.urlopen(url, timeout=600) as response, partial.open("wb") as out:
        while block := response.read(1 << 20):
            out.write(block)
    actual = sha256(partial)
    if actual != expected:
        partial.unlink()
        raise ValueError(f"{name}: SHA256 {actual} does not match the pinned {expected}")
    partial.replace(path)
    return path


def sudachi_metadata() -> dict:
    return json.loads((HERE / "sources" / f"{LAYER}.metadata.json").read_text(encoding="utf-8"))


def build_sudachi(cache: Path, offline: bool, work: Path) -> tuple[bytes, str]:
    """Builds sudachi_lexicon with CONN. Leaves in `work` the TSVs build_lattice_core reads."""
    archives = [fetch(cache, name, digest, offline) for name, digest in SUDACHI_ARCHIVES]
    matrix = fetch(cache, *MATRIX_ARCHIVE, offline, directory="")
    tsv, connections = work / f"{LAYER}.lex.tsv", work / f"{LAYER}.conn.tsv"
    extract_sudachi.write_tsv(archives, SUDACHI_REVISION, tsv, connections=connections,
                              kana=work / f"{LATTICE_CORE}.lex.tsv")
    return dictbuild.build([tsv], sudachi_metadata(), dictbuild.LAYERS.index(LAYER), HERE / "notices",
                           connections, dictbuild.connection_space(matrix), NOUN_FREQUENCIES)


def build_lattice_core(cache: Path, offline: bool, work: Path) -> tuple[bytes, str]:
    """Builds lattice_core from the TSVs build_sudachi left in `work` and the pinned matrix."""
    matrix = fetch(cache, *MATRIX_ARCHIVE, offline, directory="")
    return dictbuild.build_lattice_core([work / f"{LATTICE_CORE}.lex.tsv"], work / f"{LAYER}.conn.tsv",
                                        matrix, sudachi_metadata(), dictbuild.LAYERS.index(LAYER),
                                        HERE / "notices")


def build_technical_terms() -> tuple[bytes, str]:
    metadata = json.loads((HERE / "sources" / f"{TECHNICAL_LAYER}.metadata.json").read_text(encoding="utf-8"))
    return dictbuild.build([HERE / "sources" / f"{TECHNICAL_LAYER}.lex.tsv"], metadata,
                          dictbuild.LAYERS.index(TECHNICAL_LAYER), HERE / "notices")


def build_bundle(output: Path, cache: Path, offline: bool) -> None:
    # Invalidate an earlier success before touching any artifact. Publish the new
    # receipt only after every output and the input stability check succeed.
    (output / bundle_provenance.RECEIPT).unlink(missing_ok=True)
    inputs = bundle_provenance.generation_inputs(HERE.parent)
    dictionaries = output / "dict"
    dictionaries.mkdir(parents=True, exist_ok=True)
    notices = ["Notices for the bundled dictionaries\n"]
    with tempfile.TemporaryDirectory() as work:
        builders = (
            (LAYER, lambda: build_sudachi(cache, offline, Path(work)),
             f"Derived from the SudachiDict {SUDACHI_REVISION} raw lexicon by "
             f"dictbuild/extract_sudachi.py (entries filtered by part of speech, reading and cost "
             f"<= {extract_sudachi.DEFAULT_MAX_COST}; readings converted to hiragana; connection ids "
             "and costs kept in the CONN section) and dictbuild/dictbuild.py. In CONN, the word "
             "costs of kanji common nouns that are rarer than another one with the same reading "
             "are raised, using occurrence counts from 1970 or later of NDL Ngram Data (magazines), "
             "National Diet Library, Public Domain Mark 1.0, freely reusable, processed by the "
             "azooKey-Desktop project (dictbuild/sources/ndl_magazine_frequency.tsv). "
             "It is not the upstream distribution."),
            (LATTICE_CORE, lambda: build_lattice_core(cache, offline, Path(work)),
             f"Derived from the SudachiDict {SUDACHI_REVISION} raw lexicon and the SudachiDict "
             f"{MATRIX_ARCHIVE[0]} (SHA256 {MATRIX_ARCHIVE[1]}), part of UniDic, by "
             "dictbuild/extract_sudachi.py and dictbuild/dictbuild.py: the words spelled in the "
             "hiragana of their reading with their connection ids and costs, the connection "
             "matrix cells those and the sudachi_lexicon words use (the costs from a noun to a "
             "nominal suffix are raised), and a part-of-speech table. "
             "It is not the upstream distribution."),
            (TECHNICAL_LAYER, build_technical_terms,
             "Built from the project-authored Apache-2.0 seed in "
             "dictbuild/sources/technical_terms_lexicon.lex.tsv by dictbuild/dictbuild.py."),
        )
        attributed = {}
        for layer, builder, description in builders:
            image, layer_notices = builder()
            artifact = dictionaries / f"{layer}.azdic"
            artifact.write_bytes(image)
            dictbuild.verify(artifact.read_bytes())
            # lattice_core carries the sources of sudachi_lexicon: refer to them, not repeat them.
            if layer_notices in attributed:
                layer_notices = f"Attribution: the same as {attributed[layer_notices]} above.\n"
            else:
                attributed[layer_notices] = artifact.name
            notices.append(f"{artifact.name}\n{description}\n\n{layer_notices}")
            print(f"build_bundled: wrote {artifact} ({len(image)} bytes)", file=sys.stderr)
    (output / "ThirdPartyNotices.txt").write_text("\n".join(notices), encoding="utf-8", newline="\n")
    if bundle_provenance.generation_inputs(HERE.parent) != inputs:
        raise ValueError("bundled dictionary inputs changed during generation; rebuild")
    bundle_provenance.write_receipt(output, inputs, SUDACHI_REVISION, PINNED_ARCHIVES)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path,
                        help="receives dict/<layer>.azdic and ThirdPartyNotices.txt")
    parser.add_argument("--cache", required=True, type=Path, help="download cache for upstream archives")
    parser.add_argument("--offline", action="store_true", help="use only archives already in --cache")
    args = parser.parse_args()
    try:
        build_bundle(args.output, args.cache, args.offline)
    except (OSError, ValueError, KeyError, TypeError, struct.error) as exc:
        print(f"build_bundled: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
