# /// script
# requires-python = "==3.13.15"
# dependencies = [
#     "lightgbm==4.6.0",
#     "mypy==1.18.2",
#     "numpy==2.5.5",
#     "onnx==1.23.2",
#     "onnxmltools==1.16.0",
#     "onnxruntime==1.32.0",
#     "scikit-learn==1.8.0",
#     "sudachipy==0.6.11",
#     "torch==2.15.0",
# ]
# ///
"""Offline training and verification for the M56 tiny reranker."""

from __future__ import annotations

import argparse
from collections import Counter
from collections.abc import Callable, Sequence
from dataclasses import asdict
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile

from training_corpus import (
    AOZORA_WORKS, TATOEBA_LICENSE, TrainingError, fetch_asset, json_bytes, load_manifest, pin_works,
    read_tatoeba, read_work, select_works, sha256_file, sudachi_reader,
)
from training_data import FEATURES, build_exclusions, fixture_rows, read_jsonl, synthesize, write_jsonl


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BUILD = ROOT / "build" / "tiny-reranker"
CONTRIBUTORS_HEADER = (
    "# Sentence id and contributor of each Tatoeba sentence in the Tiny Reranker training corpus.\n"
    "# Sentences: https://tatoeba.org/sentences/show/<id>, CC BY 2.0 FR"
    " https://creativecommons.org/licenses/by/2.0/fr/\n"
    "# Changes: excerpts with readings added. See THIRD_PARTY_LICENSES.\n"
)


def publish(output: Path, action: Callable[[Path], None]) -> None:
    """Leave an existing output alone and publish only complete new directories."""
    if output.exists():
        raise TrainingError("output directory already exists")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as temporary:
        staging = Path(temporary) / "result"
        staging.mkdir()
        action(staging)
        staging.rename(output)


def make_fixture(output: Path) -> None:
    rows = list(fixture_rows())
    write_jsonl(output / "queries.jsonl", (query for query, _ in rows))
    write_jsonl(output / "candidates.jsonl", (batch for _, batch in rows))


def prepare(manifest: Path, cache: Path, output: Path) -> None:
    works, dictionary = load_manifest(manifest)
    if not works:
        raise TrainingError("source manifest has no approved corpus assets")
    read = sudachi_reader(dictionary, cache)
    counts: Counter[str] = Counter()
    contributors: dict[str, str] = {}
    write_jsonl(output / "queries.jsonl", (
        row for work in works for row in (
            read_tatoeba(work, cache, read, counts, contributors) if work.license == TATOEBA_LICENSE
            else read_work(work, cache, read, counts)
        )
    ))
    (output / "extraction.json").write_bytes(json_bytes(
        {**counts, "manifest_sha256": manifest_digest(manifest)},
    ))
    # CC BY needs the author of every sentence the queries come from.
    (output / "tatoeba-contributors.tsv").write_bytes((CONTRIBUTORS_HEADER + "".join(
        f"{sentence}\t{owner}\n" for sentence, owner in sorted(contributors.items(), key=lambda row: int(row[0]))
    )).encode())


def select(list_zip: Path, cache: Path, manifest: Path, revision: str, count: int, output: Path) -> None:
    """Write a manifest with the selected Aozora works replacing the PD corpora."""
    source = json.loads(manifest.read_bytes())
    works = pin_works(select_works(list_zip, count), cache, revision)
    source["corpora"] = works + [row for row in source["corpora"] if row["license"] != "PD"]
    (output / "sources.json").write_bytes(
        (json.dumps(source, ensure_ascii=False, indent=2) + "\n").encode()
    )


def manifest_digest(manifest: Path) -> str:
    # Of the canonical JSON: a checkout may rewrite the manifest's line endings.
    return hashlib.sha256(json_bytes(json.loads(manifest.read_bytes()))).hexdigest()


def make_labels(
    queries: Path, candidates: Path, m52: Path, output: Path,
    manifest: Path | None = None, feature_model: Path | None = None,
    dict_dir: Path | None = None, engine_revision: str | None = None,
) -> None:
    """Write the labels; the optional arguments record what the inputs were made from."""
    sources: dict[str, object] = {}
    if dict_dir is not None:
        sources["dictionaries"] = {path.name: sha256_file(path) for path in sorted(dict_dir.glob("*.azdic"))}
    if engine_revision is not None:
        sources["engine_revision"] = engine_revision
    if manifest is not None:
        works, dictionary = load_manifest(manifest)
        sources["manifest_sha256"] = manifest_digest(manifest)
        sources["corpora"] = [
            {key: value for key, value in asdict(asset).items() if key != "member"}
            for asset in [*works, dictionary]
        ]
    if feature_model is not None:
        digest = sha256_file(feature_model)
        if manifest is None:
            sources["feature_model_sha256"] = digest
        else:  # The receipt carries the version and the use of the model behind zenzai_score.
            declared = json.loads(manifest.read_bytes()).get("feature_model")
            if not isinstance(declared, dict) or declared.get("sha256") != digest:
                raise TrainingError("feature model differs from the manifest's")
            sources["feature_model"] = declared
    if manifest is not None:  # prepare records the manifest its queries came from.
        extraction = json.loads((queries.parent / "extraction.json").read_bytes())
        if extraction.get("manifest_sha256") != sources["manifest_sha256"]:
            raise TrainingError("the queries were prepared from another manifest")
    exclusions = build_exclusions(m52)
    query_hash, candidate_hash = sha256_file(queries), sha256_file(candidates)
    labels, counts = synthesize(read_jsonl(queries), read_jsonl(candidates), exclusions)
    if sha256_file(queries) != query_hash or sha256_file(candidates) != candidate_hash:
        raise TrainingError("queries or candidates changed during synthesis")
    labels_path = output / "labels.jsonl"
    exclusion_path = output / "m52-exclusions.json"
    write_jsonl(labels_path, labels)
    exclusion_path.write_bytes(json_bytes(exclusions))
    (output / "synthesis.json").write_bytes(json_bytes({
        "schema": 1, "features": list(FEATURES), "queries_sha256": query_hash,
        "candidates_sha256": candidate_hash, "m52_exclusions_sha256": sha256_file(exclusion_path),
        "dataset_sha256": sha256_file(labels_path), "counts": counts, **sources,
    }))


def check_reproducibility(dataset: Path, output: Path) -> None:
    from training_models import verify

    for name, hash_seed in (("first", "1"), ("second", "2")):
        result = subprocess.run(
            [sys.executable, str(Path(__file__).resolve()), "train",
             "--dataset-dir", str(dataset), "--output-dir", str(output / name)],
            env={**os.environ, "PYTHONHASHSEED": hash_seed}, check=False,
        )
        if result.returncode != 0:
            raise TrainingError(f"training with PYTHONHASHSEED={hash_seed} failed (exit {result.returncode})")
    first, second = (verify(output / name) for name in ("first", "second"))
    if first != second:
        raise TrainingError("retraining changed model SHA256: " + ", ".join(
            name for name in first if first[name] != second[name]
        ))
    if sha256_file(output / "first" / "receipt.json") != sha256_file(output / "second" / "receipt.json"):
        raise TrainingError("retraining changed the training receipt")
    (output / "reproducibility.json").write_bytes(json_bytes({"models": first, "repeated": 2}))


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    fetch = commands.add_parser("fetch", help="verify cached or explicitly download approved corpus archives")
    prepare_cmd = commands.add_parser("prepare", help="extract queries using cached Aozora and Sudachi assets")
    for command in (fetch, prepare_cmd):
        command.add_argument("--manifest", type=Path, default=HERE / "sources.json")
        command.add_argument("--cache-dir", type=Path, default=BUILD / "sources")
    fetch.add_argument("--download", action="store_true")
    select_cmd = commands.add_parser("select", help="choose and pin Aozora works (downloads them)")
    select_cmd.add_argument("--list", type=Path, required=True, help="list_person_all_extended_utf8.zip")
    select_cmd.add_argument("--revision", required=True, help="date the list was fetched")
    select_cmd.add_argument("--count", type=int, default=AOZORA_WORKS)
    select_cmd.add_argument("--manifest", type=Path, default=HERE / "sources.json")
    select_cmd.add_argument("--cache-dir", type=Path, default=BUILD / "sources")
    fixture = commands.add_parser("fixture", help="write artificial queries and candidate features")
    synth = commands.add_parser("synthesize", help="drop M52 overlap and label shown candidates")
    synth.add_argument("--queries", type=Path, required=True)
    synth.add_argument("--candidates", type=Path, required=True)
    synth.add_argument("--m52-dir", type=Path, default=ROOT / "bench" / "data")
    synth.add_argument("--manifest", type=Path, help="corpus manifest to record in the receipt")
    synth.add_argument("--feature-model", type=Path, help="GGUF that made the candidates")
    synth.add_argument("--dict-dir", type=Path, help="dictionaries that made the candidates")
    synth.add_argument("--engine-revision", help="commit of the Host that made the candidates")
    evaluate_cmd = commands.add_parser("evaluate", help="compare the models with the original order")
    evaluate_cmd.add_argument("--queries", type=Path, required=True)
    evaluate_cmd.add_argument("--candidates", type=Path, required=True)
    evaluate_cmd.add_argument("--m52-dir", type=Path, default=ROOT / "bench" / "data")
    evaluate_cmd.add_argument("--model-dir", type=Path, required=True)
    train_cmd = commands.add_parser("train", help="train and verify both ONNX variants")
    repro = commands.add_parser("check-reproducibility", help="train in two processes and compare SHA256")
    for command in (train_cmd, repro, evaluate_cmd):
        command.add_argument("--dataset-dir", type=Path, required=True)
    for command in (select_cmd, prepare_cmd, fixture, synth, train_cmd, repro, evaluate_cmd):
        command.add_argument("--output-dir", type=Path, required=True)
    verify = commands.add_parser("verify", help="verify receipt hashes, tensor contract and CPU EP execution")
    verify.add_argument("--model-dir", type=Path, required=True)
    commands.add_parser("test", help="run the Python tests in the locked environment")
    commands.add_parser("typecheck", help="run mypy in the locked environment")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    try:
        if args.command == "fetch":
            works, _ = load_manifest(args.manifest)
            if not works:
                raise TrainingError("source manifest has no approved corpus assets")
            for work in works:
                fetch_asset(work, args.cache_dir, offline=not args.download)
            print(f"verified corpus archives: {len(works)}")
        elif args.command == "select":
            publish(args.output_dir, lambda output: select(
                args.list, args.cache_dir, args.manifest, args.revision, args.count, output,
            ))
        elif args.command == "prepare":
            publish(args.output_dir, lambda output: prepare(args.manifest, args.cache_dir, output))
        elif args.command == "fixture":
            publish(args.output_dir, make_fixture)
        elif args.command == "synthesize":
            publish(args.output_dir, lambda output: make_labels(
                args.queries, args.candidates, args.m52_dir, output, args.manifest, args.feature_model,
                args.dict_dir, args.engine_revision,
            ))
        elif args.command == "train":
            from training_models import train

            publish(args.output_dir, lambda output: train(args.dataset_dir, output))
        elif args.command == "check-reproducibility":
            publish(args.output_dir, lambda output: check_reproducibility(args.dataset_dir, output))
        elif args.command == "evaluate":
            from training_eval import evaluate

            def write_report(output: Path) -> None:
                (output / "evaluation.json").write_bytes(json_bytes(evaluate(
                    args.dataset_dir, args.queries, args.candidates, args.m52_dir, args.model_dir,
                )))

            publish(args.output_dir, write_report)
        elif args.command == "verify":
            from training_models import verify

            print(json_bytes(verify(args.model_dir)).decode().strip())
        elif args.command == "test":
            import unittest

            tests = unittest.defaultTestLoader.discover(
                str(ROOT / "scripts" / "tests"), pattern="test_tiny_reranker.py",
            )
            return int(not unittest.TextTestRunner(verbosity=2).run(tests).wasSuccessful())
        elif args.command == "typecheck":
            from mypy import api

            stdout, stderr, status = api.run([
                "--ignore-missing-imports", "--cache-dir", str(BUILD / "mypy-cache"), str(HERE),
            ])
            print(stdout, end="")
            print(stderr, end="", file=sys.stderr)
            return status
    except (OSError, ValueError, ImportError, KeyError, zipfile.BadZipFile) as exc:
        print(f"tiny reranker: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
