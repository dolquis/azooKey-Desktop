"""Exercise M56 training with artificial inputs and optional CPU model dependencies."""

from __future__ import annotations

import bz2
from collections import Counter
import copy
import hashlib
from http.client import HTTPMessage
import importlib.util
import io
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.request import Request
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "reranker" / "training"))

from tiny_reranker import check_reproducibility, make_fixture, make_labels, prepare, publish
from training_corpus import (
    ReadingUnit, TrainingError, _HttpsOnly, aozora_line, fetch_asset, json_bytes, load_manifest,
    phrase_runs, pin_works, select_works,
)
from training_data import (
    FEATURES, build_exclusions, exclusion_keys, extract_features_v1, feature_vector, fixture_rows,
    read_jsonl, synthesize, write_jsonl,
)


class TemporaryCase(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.m52 = self.root / "eval"
        self.m52.mkdir()
        write_jsonl(self.m52 / "kana_kanji_eval.jsonl", [{
            "left_context": "評価専用", "input": "ほげ", "expected": "保下",
            "acceptable": ["保げ"], "provenance": "authored",
        }])
        write_jsonl(self.m52 / "typo_eval.jsonl", [{
            "left_context": "評価専用", "observed_reading": "せいせ", "intended_reading": "せいせい",
            "expected_surface": "生成", "raw_keys": "seise",
        }])


def archive_bytes(member: str, data: bytes) -> bytes:
    output = io.BytesIO()
    with zipfile.ZipFile(output, "w") as archive:
        archive.writestr(member, data)
    return output.getvalue()


_WORDS = {
    "山川": ("ヤマカワ", "名詞"), "へ": ("ヘ", "助詞"), "海": ("ウミ", "名詞"), "三ヶ月": ("ミカヅキ", "名詞"),
    "思う": ("オモウ", "動詞"), "の": ("ノ", "助詞"), "は": ("ハ", "助詞"), "ABC": ("エービーシー", "名詞"),
    "と": ("ト", "助詞"), "だ": ("ダ", "助動詞"), "、": ("、", "補助記号"),
}


def _read(text: str) -> list[ReadingUnit]:
    units = []
    while text:
        surface = next(word for word in sorted(_WORDS, key=len, reverse=True) if text.startswith(word))
        reading, pos = _WORDS[surface]
        units.append(ReadingUnit(surface, reading, (pos, "")))
        text = text[len(surface):]
    return units


def tokenize(text: str) -> list[SimpleNamespace]:
    return [
        SimpleNamespace(
            surface=lambda unit=unit: unit.surface, reading_form=lambda unit=unit: unit.reading,
            part_of_speech=lambda unit=unit: unit.pos,
        )
        for unit in _read(text)
    ]


class CorpusTests(TemporaryCase):
    def make_sources(self, *, license_id: str = "PD") -> tuple[Path, bytes, bytes]:
        text = "作品名\n著者名\n\n｜山川《やまかわ》へ海《うみ》、三ヶ月《さんかげつ》［＃改行］\n\n底本：紙の本"
        work = archive_bytes("body.txt", text.encode("cp932"))
        dictionary = archive_bytes("dict/system_core.dic", b"artificial dictionary")
        path = self.root / "manifest.json"
        path.write_bytes(json_bytes({
            "schema": 1, "corpora": [{
                "id": "synthetic", "url": "https://example.invalid/work.zip", "revision": "test-1",
                "sha256": hashlib.sha256(work).hexdigest(), "license": license_id,
                "notice": "Test fixture", "member": "body.txt",
            }],
            "reading_dictionary": {
                "id": "dictionary", "url": "https://example.invalid/dict.zip", "revision": "20260723",
                "sha256": hashlib.sha256(dictionary).hexdigest(), "license": "Apache-2.0",
                "notice": "Test fixture", "member": "dict/system_core.dic",
            },
        }))
        return path, work, dictionary

    def test_fetch_verifies_content_and_cache(self) -> None:
        path, content, _ = self.make_sources()
        works, _ = load_manifest(path)
        asset = works[0]
        cache = self.root / "source"
        with self.assertRaisesRegex(TrainingError, "SHA256"):
            fetch_asset(asset, cache, offline=False, opener=lambda _: io.BytesIO(b"bad data"))
        self.assertFalse(asset.cache_path(cache).exists())
        result = fetch_asset(asset, cache, offline=False, opener=lambda _: io.BytesIO(content))
        self.assertEqual(result.read_bytes(), content)
        self.assertEqual(result, fetch_asset(asset, cache, offline=True))
        result.write_bytes(b"changed")
        with self.assertRaisesRegex(TrainingError, "SHA256"):
            fetch_asset(asset, cache, offline=True)

    def test_redirect_rejects_non_https(self) -> None:
        with self.assertRaisesRegex(TrainingError, "redirected outside HTTPS"):
            _HttpsOnly().redirect_request(
                Request("https://example.invalid/start"), io.BytesIO(), 302, "Found",
                HTTPMessage(), "http://example.invalid/end",
            )

    def test_rejects_unapproved_licenses(self) -> None:
        for license_id in ("CC-BY-SA-4.0", "GFDL-1.3-only"):
            with self.subTest(license_id=license_id):
                path, _, _ = self.make_sources(license_id=license_id)
                with self.assertRaisesRegex(TrainingError, "license"):
                    load_manifest(path)

    def test_prepare_prefers_ruby_and_uses_sudachi_for_plain_text(self) -> None:
        manifest, work_bytes, dictionary_bytes = self.make_sources()
        works, dictionary = load_manifest(manifest)
        works[0].cache_path(self.root).write_bytes(work_bytes)
        dictionary.cache_path(self.root).write_bytes(dictionary_bytes)
        dictionary_paths = []

        def mock_dictionary(*, dict: str) -> SimpleNamespace:
            dictionary_paths.append(Path(dict))
            self.assertEqual(Path(dict).read_bytes(), b"artificial dictionary")
            return SimpleNamespace(create=lambda: SimpleNamespace(tokenize=tokenize))

        module = SimpleNamespace(dictionary=SimpleNamespace(Dictionary=mock_dictionary))
        first, second = self.root / "first", self.root / "second"
        first.mkdir()
        second.mkdir()
        with patch.dict(sys.modules, {"sudachipy": module}):
            prepare(manifest, self.root, first)
            with patch("training_corpus.shutil.copyfileobj", side_effect=AssertionError("rewrote the cache")):
                prepare(manifest, self.root, second)
            self.assertEqual(dictionary_paths[0].parent, self.root.resolve())
            self.assertEqual(dictionary_paths, [dictionary_paths[0]] * 2)
            dictionary_paths[0].write_bytes(b"corrupt")
            with self.assertRaisesRegex(TrainingError, "cached Sudachi dictionary SHA256 mismatch"):
                prepare(manifest, self.root, second)
        self.assertEqual((first / "queries.jsonl").read_bytes(), (second / "queries.jsonl").read_bytes())
        rows = list(read_jsonl(first / "queries.jsonl"))
        self.assertEqual([r["left_context"] for r in rows], ["", "山川へ", "山川へ海、"])
        for row, (reading, surface) in zip(rows, [("やまかわへ", "山川へ"), ("うみ", "海"), ("さんかげつ", "三ヶ月")]):
            self.assertTrue(str(row["input"]).startswith(reading), row)
            self.assertTrue(str(row["chosen"]).startswith(surface), row)

    def test_ruby_overrides_readings_and_unreadable_phrases_are_dropped(self) -> None:
        parsed = aozora_line("思《おも》うのはABCと山川《やまかわ》だ")
        assert parsed is not None
        counts: Counter[str] = Counter()
        runs = list(phrase_runs(*parsed, _read, counts))
        self.assertEqual([(p.surface, p.reading) for run in runs for p in run], [
            ("思うのは", "おもうのは"), ("ABCと", None), ("山川だ", "やまかわだ"),
        ])
        self.assertEqual(counts["phrase_alphanumeric"], 1)
        for line in ("※［＃gaiji］", "いろ／＼", "《よみ》"):
            self.assertIsNone(aozora_line(line), line)

    def test_tatoeba_uses_one_query_per_owned_sentence_and_records_owners(self) -> None:
        manifest, _, dictionary_bytes = self.make_sources()
        source = json.loads(manifest.read_bytes())
        content = bz2.compress((
            "1\tjpn\t海へ\tsomeone\t\\N\t\\N\n2\tjpn\t山川\t\\N\t\\N\t\\N\n"
        ).encode())
        source["corpora"] = [{
            **source["corpora"][0], "id": "tatoeba-jpn", "url": "https://example.invalid/jpn.tsv.bz2",
            "sha256": hashlib.sha256(content).hexdigest(), "license": "CC-BY-2.0-FR",
        }]
        manifest.write_bytes(json_bytes(source))
        works, dictionary = load_manifest(manifest)
        works[0].cache_path(self.root).write_bytes(content)
        dictionary.cache_path(self.root).write_bytes(dictionary_bytes)
        output = self.root / "output"
        output.mkdir()
        with patch("tiny_reranker.sudachi_reader", return_value=_read):
            prepare(manifest, self.root, output)
        rows = list(read_jsonl(output / "queries.jsonl"))
        self.assertEqual([(r["work"], r["input"], r["chosen"]) for r in rows], [("tatoeba-1", "うみへ", "海へ")])
        attribution = (output / "tatoeba-contributors.tsv").read_text(encoding="utf-8").splitlines()
        self.assertEqual([line for line in attribution if not line.startswith("#")], ["1\tsomeone"])
        self.assertTrue(any("creativecommons.org/licenses/by/2.0/fr/" in line for line in attribution))
        self.assertEqual(json.loads((output / "extraction.json").read_bytes())["sentences_without_owner"], 1)

    def test_select_takes_one_public_domain_work_per_author_and_pins_it(self) -> None:
        columns = [
            "作品ID", "作品名", "文字遣い種別", "作品著作権フラグ", "人物著作権フラグ", "役割フラグ",
            "人物ID", "姓", "名", "底本名1", "入力者", "校正者", "テキストファイルURL",
        ]
        def row(work: str, author: str, *, rights: str = "なし", role: str = "著者") -> str:
            return ",".join([
                work, "題" + work, "新字新仮名", rights, "なし", role, author, "姓", "名", "底本", "入", "校",
                f"https://www.aozora.gr.jp/cards/{work}_ruby_1.zip",
            ])
        rows = [
            row("1", "a"), row("2", "a"), row("3", "b", rights="あり"),
            row("4", "c"), row("4", "d", rights="あり", role="翻訳者"),
        ]
        listing = self.root / "list.zip"
        listing.write_bytes(archive_bytes("list.csv", "\n".join([",".join(columns), *rows]).encode("utf-8-sig")))
        selected = select_works(listing, 10)
        self.assertEqual(len(selected), 1)
        self.assertIn(selected[0]["id"], ("aozora-1", "aozora-2"))
        content = archive_bytes("body.txt", b"text")
        pinned = pin_works(
            selected, self.root / "cache", "2026-01-01", opener=lambda _: io.BytesIO(content), delay=0,
        )
        self.assertEqual((pinned[0]["member"], pinned[0]["license"]), ("body.txt", "PD"))
        self.assertEqual(pinned[0]["sha256"], hashlib.sha256(content).hexdigest())


    def test_feature_model_must_match_the_manifest(self) -> None:
        manifest, _, _ = self.make_sources()
        model = self.root / "feature.gguf"
        model.write_bytes(b"weights")
        source = json.loads(manifest.read_bytes())
        source["feature_model"] = {"sha256": hashlib.sha256(b"other weights").hexdigest()}
        manifest.write_bytes(json_bytes(source))
        with self.assertRaisesRegex(TrainingError, "feature model"):
            make_labels(self.root, self.root, self.root, self.root, manifest, model)


class FeatureExtractionTests(unittest.TestCase):
    def test_extract_features_v1_matches_cpp_golden(self) -> None:
        golden = ROOT / "reranker" / "tests" / "features_v1_golden.json"
        fixture = json.loads(golden.read_bytes())
        self.assertEqual(list(FEATURES), fixture["feature_names"])
        self.assertTrue(fixture["cases"])
        for case in fixture["cases"]:
            with self.subTest(case=case["name"]):
                signals = {key: value for key, value in case.items() if key not in ("name", "expected")}
                expected = list(struct.unpack("<12f", struct.pack("<12f", *case["expected"])))
                self.assertEqual(extract_features_v1(**signals), expected)

    def test_extract_features_v1_preserves_nonfinite_signals(self) -> None:
        features = extract_features_v1(
            "架空", zenzai_avg_logprob=math.nan, dictionary_score=sys.float_info.max,
            user_frequency=-math.inf,
        )
        self.assertTrue(math.isnan(features[0]))
        self.assertEqual(features[1:3], [math.inf, -math.inf])


class SynthesisTests(TemporaryCase):
    def test_fixture_uses_extractor_and_synthesizes(self) -> None:
        extracted = [0.0] * len(FEATURES)
        with patch("training_data.extract_features_v1", return_value=extracted) as extractor:
            _, batch = next(fixture_rows())
        self.assertEqual(extractor.call_count, 3)
        for candidate in batch["candidates"]:
            self.assertIs(candidate["features"], extracted)

        queries, batches = zip(*fixture_rows())
        labels, counts = synthesize(queries, batches, build_exclusions(self.m52))
        self.assertEqual(counts["queries"], 60)
        self.assertEqual(len(labels), 180)
        self.assertEqual({row["split"] for row in labels}, {"train", "holdout"})

    def test_repository_eval_files_are_supported(self) -> None:
        manifest = build_exclusions(ROOT / "bench" / "data")
        self.assertGreater(len(manifest["keys"]), 0)
        self.assertIn("conversion_quality_smoke.jsonl", manifest["datasets"])

    def test_interaction_sentences_are_excluded_by_segment_and_whole(self) -> None:
        write_jsonl(self.m52 / "interaction_eval.jsonl", [{
            "left_context": "前の文", "segments": [
                {"reading": "あしたは", "surface": "明日は"}, {"reading": "あめです", "surface": "雨です"},
            ],
        }])
        keys = set(build_exclusions(self.m52)["keys"])
        for context, reading, surface in (
            ("前の文", "あしたは", "明日は"), ("前の文明日は", "あめです", "雨です"),
            ("前の文", "あしたはあめです", "明日は雨です"),
        ):
            self.assertLessEqual(exclusion_keys(context, (reading,), (surface,)), keys, reading)

    def test_typo_learned_snapshot_is_excluded_too(self) -> None:
        write_jsonl(self.m52 / "typo_learned_snapshot.jsonl", [
            {"format": "azookey-typo-learned-snapshot", "version": 1},
            {"observed_reading": "たべり", "corrected_reading": "たべる", "selected_surface": "食べる"},
        ])
        rows = list(fixture_rows())
        query, batch = rows[0]
        query["input"] = "たべる"
        candidates = batch["candidates"]
        assert isinstance(candidates, list)
        candidates[0]["surface"] = "食べる"
        candidates[0]["features"][6] = 3.0
        _, counts = synthesize((q for q, _ in rows), (c for _, c in rows), build_exclusions(self.m52))
        self.assertEqual(counts["m52_overlaps"], 1)

    def test_deadline_skipped_queries_are_counted_and_left_out(self) -> None:
        rows = list(fixture_rows())
        expected, _ = synthesize((q for q, _ in rows[1:]), (c for _, c in rows[1:]), build_exclusions(self.m52))
        rows[0][1].update({"candidates": [], "deadline_skipped": True})
        labels, counts = synthesize((q for q, _ in rows), (c for _, c in rows), build_exclusions(self.m52))
        self.assertEqual(counts["deadline_skipped"], 1)
        self.assertEqual(counts["chosen_not_shown"], 0)
        self.assertEqual(labels, expected)

    def test_m52_overlap_drops_and_counts_opportunities(self) -> None:
        write_jsonl(self.m52 / "mixed_english_eval.jsonl", [{
            "raw_romaji": "maziru", "reading": "まじる", "expected_english": [],
        }])
        manifest = build_exclusions(self.m52)
        cases = [
            (" 評価専用 ", "ほげ", None),
            ("合成", "ホゲ", "保げ"),
            ("合成", "せいせ", "生成"),
            ("合成", "せいせい", "生成"),
            ("合成", "まじる", None),
        ]
        for context, reading, surface in cases:
            with self.subTest(context=context, reading=reading, surface=surface):
                rows = list(fixture_rows())
                expected, _ = synthesize((q for q, _ in rows[1:]), (c for _, c in rows[1:]), manifest)
                query, batch = rows[0]
                query.update({"left_context": context, "input": reading})
                if surface is not None:
                    candidates = batch["candidates"]
                    assert isinstance(candidates, list)
                    candidates[0]["surface"] = surface
                    candidates[0]["features"][6] = len(surface)
                labels, counts = synthesize((q for q, _ in rows), (c for _, c in rows), manifest)
                self.assertEqual(counts["m52_overlaps"], 1)
                self.assertEqual(labels, expected)
        self.assertNotIn("評価専用", json.dumps(manifest, ensure_ascii=False))

    def test_cross_split_opportunity_is_dropped_from_both_sides(self) -> None:
        rows = list(fixture_rows())
        works = {q["work"] for q, _ in rows}
        holdout = min(works, key=lambda work: hashlib.sha256(json_bytes(["work-split", work])).digest())
        first_train = next(i for i, (q, _) in enumerate(rows) if q["work"] != holdout)
        first_holdout = next(i for i, (q, _) in enumerate(rows) if q["work"] == holdout)
        manifest = build_exclusions(self.m52)
        kept = [row for i, row in enumerate(rows) if i not in {first_train, first_holdout}]
        expected, _ = synthesize((q for q, _ in kept), (c for _, c in kept), manifest)
        for index in (first_train, first_holdout):
            rows[index][0]["left_context"] = "共有の変換機会"
        labels, counts = synthesize((q for q, _ in rows), (c for _, c in rows), manifest)
        self.assertEqual(counts["cross_split_opportunities"], 1)
        self.assertEqual({row["split"] for row in labels}, {"train", "holdout"})
        self.assertEqual(labels, expected)

    def test_visible_limit_and_dedup(self) -> None:
        rows = list(fixture_rows())
        candidates = rows[0][1]["candidates"]
        assert isinstance(candidates, list)
        for index in range(7):
            surface = f"架空語{index}"
            vector = list(candidates[0]["features"])
            vector[6] = len(surface)
            candidates.append({"surface": surface, "features": vector})
        duplicate = copy.deepcopy(rows[0])
        duplicate[0]["id"] = duplicate[1]["id"] = "duplicate"
        rows.append(duplicate)
        labels, counts = synthesize((q for q, _ in rows), (c for _, c in rows), build_exclusions(self.m52))
        votes = [row for row in labels if row["occurrences"] == 2]
        self.assertEqual(len(votes), 9)
        self.assertEqual(sum(row["label"] for row in votes), 1)
        self.assertEqual(counts["tied_labels"], 0)

        # Move the positive beyond the displayed first page.
        candidates.append(candidates.pop(2))
        rows.pop()
        _, missed = synthesize((q for q, _ in rows), (c for _, c in rows), build_exclusions(self.m52))
        self.assertEqual(missed["chosen_not_shown"], 1)

    def test_tied_votes_are_dropped(self) -> None:
        rows = list(fixture_rows())
        other_query, other_batch = copy.deepcopy(rows[0])
        other_query["id"] = other_batch["id"] = "other-choice"
        other_query["chosen"] = "架空甲"
        rows.append((other_query, other_batch))
        _, counts = synthesize((q for q, _ in rows), (c for _, c in rows), build_exclusions(self.m52))
        self.assertEqual(counts["tied_labels"], 2)

    def test_bad_features_and_partial_publication(self) -> None:
        with self.assertRaisesRegex(TrainingError, "finite fp32"):
            feature_vector([float("nan")] * 12)
        vector = [-10, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0]
        self.assertEqual(feature_vector(vector, "𠮷")[6], 1.0)
        with self.assertRaisesRegex(TrainingError, "Unicode code points"):
            feature_vector(vector, "あい")

        def fail(staging: Path) -> None:
            (staging / "partial").write_bytes(b"data")
            raise TrainingError("failed before publication")

        result = self.root / "result"
        with self.assertRaisesRegex(TrainingError, "before publication"):
            publish(result, fail)
        self.assertFalse(result.exists())


class ModelTests(TemporaryCase):
    def setUp(self) -> None:
        super().setUp()
        if os.environ.get("AZOOKEY_SKIP_MODEL_TESTS"):  # CTest, whatever is installed here.
            self.skipTest("model tests run with the locked dependencies (tiny_reranker.py test)")
        packages = ("lightgbm", "onnxmltools", "onnxruntime", "onnx", "torch", "sklearn")
        missing = [package for package in packages if importlib.util.find_spec(package) is None]
        if missing:
            self.skipTest("missing locked training dependencies: " + ", ".join(missing))

    def test_constant_training_columns_cannot_change_scores(self) -> None:
        import numpy as np
        import onnx
        from onnx import numpy_helper
        import onnxruntime as ort
        import torch

        import training_models

        random = np.random.default_rng(1)
        raw = np.zeros((64, len(FEATURES)), dtype=np.float32)
        raw[:, FEATURES.index("segment_count")] = 1.0  # A constant other than zero.
        varying = [0, 1, 6, 8]
        raw[:, varying] = random.uniform(0.0, 1.0, (64, len(varying)))
        labels = (raw[:, 0] > raw[:, 1]).astype(np.float32)

        trained: list[object] = []
        fold = training_models._fold_constant_columns

        def score_before_folding(network: object, x: object, constant: object) -> None:
            trained.append(torch.sigmoid(network(torch.from_numpy(x))).numpy().copy())
            fold(network, x, constant)

        with patch.object(training_models, "_fold_constant_columns", score_before_folding):
            model = training_models.fit_v1(raw, labels, np.ones(64, dtype=np.float32), raw, "dataset")

        constant = [column for column in range(len(FEATURES)) if column not in varying]
        weights = next(
            numpy_helper.to_array(tensor) for tensor in onnx.load_from_string(model).graph.initializer
            if tensor.name == "layer_0_weight"
        )
        self.assertFalse(weights[constant].any())
        self.assertTrue(all(weights[column].any() for column in varying))

        session = ort.InferenceSession(model, providers=["CPUExecutionProvider"])

        def score(features: object) -> object:
            return session.run(None, {"features_v1": features})[0]

        # Folding keeps what the trained network answered for the values seen in training.
        np.testing.assert_allclose(score(raw), trained[0], rtol=0.0, atol=1e-5)

        unseen = raw.copy()
        unseen[:, constant] = random.uniform(-50.0, 50.0, (64, len(constant))).astype(np.float32)
        np.testing.assert_array_equal(score(unseen), score(raw))
        changed = raw.copy()
        changed[:, 0] = 1.0 - changed[:, 0]
        self.assertFalse(np.array_equal(score(changed), score(raw)))

    def test_sign_test_is_two_sided_and_exact(self) -> None:
        from training_eval import sign_test_p

        self.assertEqual(sign_test_p(5, 0), 2 / 32)
        self.assertEqual(sign_test_p(0, 5), 2 / 32)
        self.assertEqual(sign_test_p(15, 5), 2 * 21700 / 2**20)
        self.assertEqual(sign_test_p(4, 4), 1.0)
        self.assertEqual(sign_test_p(0, 0), 1.0)

    def test_host_order_boosts_only_the_leading_candidates(self) -> None:
        import numpy as np

        from training_eval import host_order

        scores = np.asarray([1.0, 0.9] + [0.0] * 29, dtype=np.float64)
        rerank = np.asarray([0.0, 1.0] + [0.0] * 28 + [9.0], dtype=np.float32)
        order = host_order(scores, rerank)
        self.assertEqual(order[:2], [1, 0])
        self.assertEqual(order[-1], 30)  # The 31st by score gets no boost.

    def test_evaluate_compares_models_with_the_original_order(self) -> None:
        from training_eval import evaluate
        from training_models import train, verify

        fixture, dataset, output = (self.root / name for name in ("fixture", "dataset", "models"))
        publish(fixture, make_fixture)
        batches = list(read_jsonl(fixture / "candidates.jsonl"))
        for batch in batches:
            candidates = batch["candidates"]
            assert isinstance(candidates, list)
            for position, candidate in enumerate(candidates):
                candidate["score"] = -0.01 * position
                candidate["features"][2] = candidate["features"][3] = 0.0
        for batch in batches:
            batch["pool"] = batch["candidates"]
        (fixture / "candidates.jsonl").unlink()
        write_jsonl(fixture / "candidates.jsonl", batches)
        publish(dataset, lambda staging: make_labels(
            fixture / "queries.jsonl", fixture / "candidates.jsonl", self.m52, staging,
        ))
        publish(output, lambda staging: train(dataset, staging))

        report = evaluate(
            dataset, fixture / "queries.jsonl", fixture / "candidates.jsonl", self.m52, output,
        )
        self.assertEqual(set(report["splits"]), {"train_fixture", "holdout_fixture"})
        self.assertEqual(report["baseline"]["all"]["rescued"], 0)
        self.assertEqual(report["baseline"]["all"]["sign_test_p"], 1.0)
        for variant in ("v0", "v1"):
            self.assertEqual(report[variant]["rankings_moved_by_user_signals"], 0)
            for kind in ("host", "model"):
                self.assertLessEqual(report[variant][kind]["all"]["same_top1"], 1.0)
        self.assertIn("zenzai_score", report["ablation_v1"])
        self.assertNotIn("user_frequency", report["ablation_v1"])

        # Only the v1 model and the receipt are committed, under another receipt name.
        (output / "tiny_reranker_v0.onnx").unlink()
        (output / "receipt.json").rename(output / "tiny_reranker.receipt.json")
        self.assertEqual(set(verify(output)), {"tiny_reranker.onnx"})

        write_jsonl(self.root / "other.jsonl", batches[1:])
        with self.assertRaisesRegex(TrainingError, "differ from the dataset"):
            evaluate(dataset, fixture / "queries.jsonl", self.root / "other.jsonl", self.m52, output)

    def test_rank_counts_only_the_list_the_host_shows(self) -> None:
        import numpy as np

        from training_eval import Case, _rank

        features = np.zeros((10, 12), dtype=np.float32)
        dropped = (True, *(False,) * 9)
        case = Case("fixture", tuple("abcdefghij"), dropped, np.zeros(10), features, "j")
        self.assertEqual(_rank(case, range(10)), 0)  # Cut before the dropped candidate goes.
        self.assertEqual(_rank(case, [9, *range(9)]), 1)
        self.assertEqual(_rank(case, [0, 9, *range(1, 9)]), 1)

    def test_session_rejects_external_tensors(self) -> None:
        from onnx import TensorProto, helper

        from training_models import _session

        tensor = TensorProto(
            name="external", data_type=TensorProto.FLOAT, dims=[1], data_location=TensorProto.EXTERNAL,
        )
        tensor.external_data.add(key="location", value="must-not-be-opened.bin")
        branch = helper.make_graph([helper.make_node("Constant", [], ["out"], value=tensor)], "branch", [], [])
        nested = helper.make_graph([helper.make_node("If", [], ["out"], then_branch=branch)], "nested", [], [])
        sparse = helper.make_sparse_tensor(tensor, helper.make_tensor("i", TensorProto.INT64, [1], [0]), [1])
        with_sparse = helper.make_graph([], "sparse", [], [], sparse_initializer=[sparse])
        for graph in (nested, with_sparse):
            with self.subTest(graph=graph.name):
                path = self.root / f"{graph.name}.onnx"
                model = helper.make_model(graph, ir_version=9, opset_imports=[helper.make_opsetid("", 20)])
                path.write_bytes(model.SerializeToString())
                with self.assertRaisesRegex(TrainingError, "external ONNX weights"):
                    _session(path, "v1", "dataset")

    def test_train_export_ort_and_reproducibility(self) -> None:
        import onnx

        from training_models import _session, verify

        fixture, dataset, output = (self.root / name for name in ("fixture", "dataset", "models"))
        publish(fixture, make_fixture)
        publish(dataset, lambda staging: make_labels(
            fixture / "queries.jsonl", fixture / "candidates.jsonl", self.m52, staging,
        ))
        with patch("tiny_reranker.subprocess.run", wraps=subprocess.run) as run:
            publish(output, lambda staging: check_reproducibility(dataset, staging))
        self.assertEqual([call.args[0][0] for call in run.call_args_list], [sys.executable] * 2)
        self.assertEqual(len({call.kwargs["env"]["PYTHONHASHSEED"] for call in run.call_args_list}), 2)
        hashes = verify(output / "first")
        self.assertEqual(set(hashes), {"tiny_reranker_v0.onnx", "tiny_reranker.onnx"})
        self.assertEqual(hashes, verify(output / "second"))
        self.assertEqual(hashes, json.loads((output / "reproducibility.json").read_bytes())["models"])
        receipt = json.loads((output / "first" / "receipt.json").read_bytes())
        self.assertEqual(receipt["opsets"], {
            "tiny_reranker_v0.onnx": {"ai.onnx": 9, "ai.onnx.ml": 1},
            "tiny_reranker.onnx": {"ai.onnx": 20},
        })
        v0 = onnx.load(output / "first" / "tiny_reranker_v0.onnx")
        opsets = {item.domain or "ai.onnx": item.version for item in v0.opset_import}
        metadata = {item.key: item.value for item in v0.metadata_props}
        self.assertEqual(opsets, receipt["opsets"]["tiny_reranker_v0.onnx"])
        self.assertEqual(json.loads(metadata["opsets"]), opsets)
        self.assertEqual([item.domain for item in v0.opset_import], ["", "ai.onnx.ml"])

        mismatch_path = self.root / "mismatch.onnx"
        v0.opset_import[0].version = 15
        mismatch_path.write_bytes(v0.SerializeToString())
        with self.assertRaisesRegex(TrainingError, "IR or opsets"):
            _session(mismatch_path, "v0", receipt["dataset_sha256"])
        v0.opset_import[0].version = 9
        next(item for item in v0.metadata_props if item.key == "opsets").value = "{}"
        mismatch_path.write_bytes(v0.SerializeToString())
        with self.assertRaisesRegex(TrainingError, "metadata mismatch"):
            _session(mismatch_path, "v0", receipt["dataset_sha256"])
        (output / "first" / "tiny_reranker.onnx").write_bytes(b"wrong")
        with self.assertRaisesRegex(TrainingError, "SHA256 mismatch"):
            verify(output / "first")


if __name__ == "__main__":
    unittest.main(verbosity=2)
