"""Compare the v0/v1 models with the original candidate order on the holdout split."""

from __future__ import annotations

from collections.abc import Callable, Sequence
from dataclasses import dataclass
import hashlib
import json
import math
from pathlib import Path
from typing import cast

import numpy as np
from numpy.typing import NDArray
import onnxruntime as ort

from training_corpus import TrainingError, json_bytes, sha256_file
from training_data import FEATURES, build_exclusions, feature_vector, normalize, read_jsonl, synthesize
from training_models import INPUT, MODEL_NAMES, OUTPUT, SEED, _session, _training_inputs, fit_v1, verify


# The Host adds this weight times the clamped score to the best candidates (spec section 9).
HOST_WEIGHT = 0.15
HOST_LIMIT = 30
SHOWN = 9
USER_COLUMNS = (FEATURES.index("user_frequency"), FEATURES.index("recency_score"))
Predict = Callable[[NDArray[np.float32]], NDArray[np.float32]]


@dataclass(frozen=True)
class Case:
    corpus: str
    surfaces: tuple[str, ...]  # The candidate pool, before the list is cut.
    dropped: tuple[bool, ...]  # The Host's last filter removes these after the cut.
    scores: NDArray[np.float64]  # Host score before the tiny reranker.
    features: NDArray[np.float32]
    chosen: str


def host_order(scores: NDArray[np.float64], rerank: NDArray[np.float32]) -> list[int]:
    """Mirror TinyRerankerRuntime: boost the top candidates by score, then sort stably."""
    boosted = scores.copy()
    for index in np.argsort(-scores, kind="stable")[:HOST_LIMIT]:
        boosted[index] += HOST_WEIGHT * min(max(float(rerank[index]), 0.0), 1.0)
    return cast("list[int]", np.argsort(-boosted, kind="stable").tolist())


def shown_list(case: Case, order: Sequence[int]) -> list[int]:
    """What the Host answers for this order: it cuts the list, then filters it."""
    return [index for index in order[:SHOWN] if not case.dropped[index]]


def model_order(case: Case, rerank: NDArray[np.float32]) -> list[int]:
    """The model alone, over the originally shown candidates."""
    return sorted(shown_list(case, range(len(case.surfaces))), key=lambda index: -float(rerank[index]))


def _top(case: Case, order: Sequence[int]) -> str:
    shown = shown_list(case, order)
    return case.surfaces[shown[0]] if shown else ""


def _rank(case: Case, order: Sequence[int]) -> int:
    """Rank of the choice in the list the Host would show; 0 when it is not there."""
    surfaces = list(dict.fromkeys(case.surfaces[index] for index in shown_list(case, order)))
    return surfaces.index(case.chosen) + 1 if case.chosen in surfaces else 0


def _runner(model: bytes) -> ort.InferenceSession:
    options = ort.SessionOptions()
    options.intra_op_num_threads = 1
    options.inter_op_num_threads = 1
    return ort.InferenceSession(model, sess_options=options, providers=["CPUExecutionProvider"])


def _predictor(model: bytes) -> Predict:
    session = _runner(model)

    def predict(features: NDArray[np.float32]) -> NDArray[np.float32]:
        return cast("NDArray[np.float32]", session.run([OUTPUT], {INPUT: features})[0].reshape(-1))

    return predict


def sign_test_p(wins: int, losses: int) -> float:
    """Two-sided exact sign test: how likely a split this uneven is when both sides are even."""
    total = wins + losses
    tail = sum(math.comb(total, count) for count in range(min(wins, losses) + 1))
    return min(1.0, 2 * tail / 2**total)


def _summary(ranks: list[int], baseline: list[int]) -> dict[str, float | int]:
    pairs = list(zip(ranks, baseline))
    rescued = sum(rank == 1 and before != 1 for rank, before in pairs)
    harmed = sum(rank != 1 and before == 1 for rank, before in pairs)
    return {
        "top1": sum(rank == 1 for rank in ranks) / len(ranks),
        "mrr": sum(1.0 / rank for rank in ranks if rank) / len(ranks),
        "rescued": rescued,
        "harmed": harmed,
        "sign_test_p": sign_test_p(rescued, harmed),
    }


def _by_corpus(
    cases: list[Case], ranks: list[int], baseline: list[int]
) -> dict[str, dict[str, float | int]]:
    result = {}
    for corpus in ("all", *sorted({case.corpus for case in cases})):
        rows = [i for i, case in enumerate(cases) if corpus in ("all", case.corpus)]
        result[corpus] = _summary([ranks[i] for i in rows], [baseline[i] for i in rows])
    return result


def _score(cases: list[Case], predict: Predict) -> dict[str, object]:
    baseline = [_rank(case, range(len(case.surfaces))) for case in cases]
    outputs = [predict(case.features) for case in cases]
    orders = {
        "host": [host_order(case.scores, output) for case, output in zip(cases, outputs)],
        "model": [model_order(case, output) for case, output in zip(cases, outputs)],
    }
    result: dict[str, object] = {}
    for name, ordered in orders.items():
        ranks = [_rank(case, order) for case, order in zip(cases, ordered)]
        summaries = _by_corpus(cases, ranks, baseline)
        # How far this variant keeps the original first candidate.
        kept = [
            _top(case, order) == _top(case, range(len(case.surfaces)))
            for case, order in zip(cases, ordered)
        ]
        for corpus, summary in summaries.items():
            rows = [same for case, same in zip(cases, kept) if corpus in ("all", case.corpus)]
            summary["same_top1"] = sum(rows) / len(rows)
        result[name] = summaries

    # Values the training data never held must not move the Host ranking.
    random = np.random.default_rng(SEED)
    moved = 0
    for case, output in zip(cases, outputs):
        features = case.features.copy()
        features[:, USER_COLUMNS[0]] = random.uniform(0.0, 5.0, len(features))
        features[:, USER_COLUMNS[1]] = random.uniform(0.0, 1.0, len(features))
        moved += host_order(case.scores, predict(features)) != host_order(case.scores, output)
    result["rankings_moved_by_user_signals"] = moved
    return result


def load_cases(queries: Path, candidates: Path, m52: Path) -> tuple[list[Case], dict[str, object]]:
    """Holdout queries whose choice was shown, split exactly as synthesize splits them."""
    split_of: dict[tuple[str, str], str] = {}
    synthesize(read_jsonl(queries), read_jsonl(candidates), build_exclusions(m52), split_of)
    batches = {cast(str, row["id"]): row for row in read_jsonl(candidates)}
    cases = []
    used: dict[tuple[str, str], tuple[int, set[str]]] = {}
    for query in read_jsonl(queries):
        context, reading = normalize(cast(str, query["left_context"])), cast(str, query["input"])
        split = split_of.get((context, reading))
        rows = cast("list[dict[str, object]]", batches[cast(str, query["id"])]["candidates"])
        surfaces = tuple(cast(str, row["surface"]) for row in rows)  # The shown list.
        chosen = cast(str, query["chosen"])
        if split is None or chosen not in surfaces[:SHOWN]:
            continue
        corpus = cast(str, query["work"]).split("-")[0]
        count, works = used.get((split, corpus), (0, set()))
        works.add(cast(str, query["work"]))
        used[(split, corpus)] = (count + 1, works)
        if split == "holdout":
            pool = cast("list[dict[str, object]]", batches[cast(str, query["id"])]["pool"])
            case = Case(
                corpus, tuple(cast(str, row["surface"]) for row in pool),
                tuple(bool(row.get("dropped")) for row in pool),
                np.asarray([row["score"] for row in pool], dtype=np.float64),
                np.asarray(
                    [feature_vector(row["features"], cast(str, row["surface"])) for row in pool],
                    dtype=np.float32,
                ),
                chosen,
            )
            if tuple(case.surfaces[i] for i in shown_list(case, range(len(pool)))) != surfaces:
                raise TrainingError("a candidate pool does not reproduce its shown list")
            cases.append(case)
    if not cases:
        raise TrainingError("no holdout query shows its choice")
    splits: dict[str, object] = {
        f"{split}_{corpus}": {"queries": count, "works": len(works)}
        for (split, corpus), (count, works) in sorted(used.items())
    }
    return cases, splits


def evaluate(dataset: Path, queries: Path, candidates: Path, m52: Path, models: Path) -> dict[str, object]:
    (raw, labels, weights), (holdout, _, _), dataset_hash, synthesis = _training_inputs(dataset)
    if (synthesis.get("queries_sha256") != sha256_file(queries)
        or synthesis.get("candidates_sha256") != sha256_file(candidates)):
        raise TrainingError("queries or candidates differ from the dataset's")
    exclusions = hashlib.sha256(json_bytes(build_exclusions(m52))).hexdigest()
    if synthesis.get("m52_exclusions_sha256") != exclusions:
        raise TrainingError("the M52 data differs from the dataset's")
    hashes = verify(models)
    for variant, name in MODEL_NAMES.items():
        if name in hashes:  # Each model must have been trained on this dataset.
            _session(models / name, variant, dataset_hash)
    cases, splits = load_cases(queries, candidates, m52)
    baseline = [_rank(case, range(len(case.surfaces))) for case in cases]
    report: dict[str, object] = {
        "dataset_sha256": dataset_hash, "models": hashes, "splits": splits,
        "baseline": _by_corpus(cases, baseline, baseline),
    }
    for variant, name in MODEL_NAMES.items():
        if (models / name).is_file():
            report[variant] = _score(cases, _predictor((models / name).read_bytes()))
    # Ablation: retrain v1 without one of the columns that vary in training.
    ablation = {}
    for column, name in enumerate(FEATURES):
        if raw[:, column].min() == raw[:, column].max():
            continue
        dropped = raw.copy()
        dropped[:, column] = 0.0
        ablation[name] = _score(cases, _predictor(fit_v1(dropped, labels, weights, holdout, dataset_hash)))
    report["ablation_v1"] = ablation
    return cast("dict[str, object]", json.loads(json.dumps(report, default=float)))
