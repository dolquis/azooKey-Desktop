"""Build labeled exposures from offline queries and candidate features."""

from __future__ import annotations

from collections import Counter, defaultdict
from collections.abc import Iterable, Iterator
from dataclasses import dataclass
import hashlib
import json
import math
from pathlib import Path
import struct
from typing import TypedDict
import unicodedata

from training_corpus import TrainingError, json_bytes, sha256_file, to_hiragana


FEATURES = (
    "zenzai_score", "dictionary_score", "user_frequency", "recency_score", "typo_confidence",
    "app_profile_score", "candidate_length", "segment_count", "is_named_entity", "is_user_dict",
    "is_neologism", "is_typo_corrected",
)
SHOWN_LIMIT = 9
NEGATIVE_LIMIT = 8
FLOAT32_MAX = 3.4028234663852886e38


def _to_feature_float(value: float) -> float:
    if abs(value) > FLOAT32_MAX:
        return math.copysign(math.inf, value)
    return struct.unpack("<f", struct.pack("<f", value))[0]


def extract_features_v1(
    surface: str,
    *,
    zenzai_avg_logprob: float | None = None,
    dictionary_score: float | None = None,
    user_frequency: float = 0.0,
    recency_score: float = 0.0,
    typo_confidence: float | None = None,
    lattice_segment_count: int | None = None,
    is_named_entity: bool = False,
    is_user_dict: bool = False,
    is_neologism: bool = False,
    is_typo_corrected: bool = False,
) -> list[float]:
    """Mirror C++ ExtractFeaturesV1 for candidate surfaces decoded from UTF-8."""
    return [
        _to_feature_float(-10.0 if zenzai_avg_logprob is None else zenzai_avg_logprob),
        _to_feature_float(0.0 if dictionary_score is None else dictionary_score),
        _to_feature_float(user_frequency),
        _to_feature_float(recency_score),
        _to_feature_float(0.0 if typo_confidence is None else typo_confidence),
        0.0,  # M48 tag boosts are applied after reranking.
        _to_feature_float(len(surface)),
        _to_feature_float(1 if lattice_segment_count is None else lattice_segment_count),
        float(is_named_entity),
        float(is_user_dict),
        float(is_neologism),
        float(is_typo_corrected),
    ]


def write_jsonl(path: Path, rows: Iterable[object]) -> None:
    with path.open("wb") as stream:
        for row in rows:
            stream.write(json_bytes(row))


def read_jsonl(path: Path) -> Iterator[dict[str, object]]:
    with path.open("r", encoding="utf-8") as stream:
        for number, line in enumerate(stream, 1):
            try:
                row = json.loads(line)
            except ValueError as exc:
                raise TrainingError(f"invalid JSON: {path.name}:{number}") from exc
            if not isinstance(row, dict):
                raise TrainingError(f"expected an object: {path.name}:{number}")
            yield row


def field(row: dict[str, object], key: str, *, allow_empty: bool = False) -> str:
    value = row.get(key)
    if not isinstance(value, str) or (not allow_empty and not value.strip()):
        raise TrainingError(f"invalid text field: {key}")
    return value


def normalize(text: str) -> str:
    return " ".join(unicodedata.normalize("NFKC", text).split())


def _reading_key(text: str) -> str:
    return to_hiragana(normalize(text)).casefold()


def _fingerprint(kind: str, *parts: str) -> str:
    return hashlib.sha256(json_bytes([kind, *parts])).hexdigest()


def exclusion_keys(context: str, readings: Iterable[str], surfaces: Iterable[str]) -> set[str]:
    left = normalize(context)
    surface_keys = list(map(normalize, surfaces))
    keys: set[str] = set()
    for reading in readings:
        kana = _reading_key(reading)
        if left:
            keys.add(_fingerprint("context-reading", left, kana))
        keys.update(_fingerprint("reading-surface", kana, surface) for surface in surface_keys)
    return keys


def _opportunity_keys(context: str, reading: str, surfaces: Iterable[str]) -> set[str]:
    return exclusion_keys(context, (reading,), surfaces) | {
        _fingerprint("mixed-reading", _reading_key(reading)),
    }


def _text_list(value: object, name: str) -> list[str]:
    if not isinstance(value, list) or any(not isinstance(s, str) or not s.strip() for s in value):
        raise TrainingError(f"invalid text list: {name}")
    return value


class Exclusions(TypedDict):
    schema: int
    datasets: dict[str, str]
    keys: list[str]


def build_exclusions(directory: Path) -> Exclusions:
    files = sorted(directory.glob("*.jsonl"))
    if not {"kana_kanji_eval.jsonl", "typo_eval.jsonl"} <= {file.name for file in files}:
        raise TrainingError("M52 directory must contain the kana-kanji and typo eval sets")
    datasets = {}
    keys: set[str] = set()
    for path in files:
        datasets[path.name] = sha256_file(path)
        for row in read_jsonl(path):
            if "expected" in row:
                context = field(row, "left_context", allow_empty=True)
                readings = [field(row, "input")]
                surfaces = [field(row, "expected"), *_text_list(row.get("acceptable", []), "acceptable")]
            elif "expected_surface" in row:
                context = field(row, "left_context", allow_empty=True)
                readings = [field(row, "observed_reading"), field(row, "intended_reading")]
                if row.get("raw_keys"):
                    readings.append(field(row, "raw_keys"))
                surfaces = [field(row, "expected_surface")]
            elif "expected_english" in row:
                context = ""
                readings = [field(row, "raw_romaji")]
                if "reading" in row:
                    readings.append(field(row, "reading"))
                segments = row["expected_english"]
                if not isinstance(segments, list) or any(not isinstance(segment, dict) for segment in segments):
                    raise TrainingError("invalid mixed-English expected segments")
                surfaces = [field(segment, "surface") for segment in segments]
                keys.update(_fingerprint("mixed-reading", _reading_key(reading)) for reading in readings)
            elif "selected_surface" in row:
                context = ""
                readings = [field(row, "observed_reading"), field(row, "corrected_reading")]
                surfaces = [field(row, "selected_surface")]
            elif "segments" in row:
                segments = row["segments"]
                if (not isinstance(segments, list) or not segments
                    or any(not isinstance(segment, dict) for segment in segments)):
                    raise TrainingError("invalid interaction segments")
                context = field(row, "left_context", allow_empty=True)
                converted, typed = "", ""
                # Each segment is converted after the ones before it; the whole sentence is excluded too.
                for segment in segments:
                    reading, surface = field(segment, "reading"), field(segment, "surface")
                    keys.update(exclusion_keys(context + converted, (reading,), (surface,)))
                    converted, typed = converted + surface, typed + reading
                readings, surfaces = [typed], [converted]
            elif row.get("format") == "azookey-typo-learned-snapshot":
                continue  # Header line of the learned typo snapshot, not a case.
            else:
                raise TrainingError(f"unsupported evaluation case in {path.name}")
            keys.update(exclusion_keys(context, readings, surfaces))
        if sha256_file(path) != datasets[path.name]:
            raise TrainingError(f"M52 evaluation file changed during scanning: {path.name}")
    if not keys:
        raise TrainingError("M52 exclusion manifest would be empty")
    return {"schema": 1, "datasets": datasets, "keys": sorted(keys)}


def feature_vector(value: object, surface: str | None = None) -> tuple[float, ...]:
    if not isinstance(value, list) or len(value) != len(FEATURES) or any(
        not isinstance(number, (int, float)) or isinstance(number, bool)
        or abs(number) > FLOAT32_MAX or not math.isfinite(number) for number in value
    ):
        raise TrainingError("expected 12 finite fp32 features")
    vector = tuple(float(number) for number in value)
    if vector[0] > 0 or not 0 <= vector[4] <= 1 or vector[5] != 0:
        raise TrainingError("invalid Zenzai, typo, or app-profile feature")
    if any(not number.is_integer() or number < 1 for number in vector[6:8]):
        raise TrainingError("invalid candidate length or segment count")
    if surface is not None and vector[6] != len(surface):
        raise TrainingError("candidate length must count Unicode code points")
    if any(flag not in (0, 1) for flag in vector[8:]) or (not vector[11] and vector[4] != 0):
        raise TrainingError("invalid feature flags or non-corrected typo confidence")
    return vector


@dataclass(frozen=True)
class Example:
    work: str
    features: tuple[float, ...]
    label: int
    weight: float


class Label(TypedDict):
    features: list[float]
    label: int
    weight: float
    occurrences: int
    split: str


def synthesize(
    queries: Iterable[dict[str, object]], batches: Iterable[dict[str, object]], exclusions: Exclusions,
    split_of: dict[tuple[str, str], str] | None = None,
) -> tuple[list[Label], dict[str, int]]:
    """Label shown candidates. split_of receives the split of each opportunity that is used."""
    indexed: dict[str, dict[str, object]] = {}
    for candidate_batch in batches:
        query_id = field(candidate_batch, "id")
        if query_id in indexed:
            raise TrainingError("duplicate candidate batch id")
        indexed[query_id] = candidate_batch
    denied = set(exclusions["keys"])
    counts = Counter({
        "queries": 0, "deadline_skipped": 0, "degraded_skipped": 0, "chosen_not_shown": 0, "tied_labels": 0, "no_negatives": 0,
    })
    groups: dict[tuple[str, str, str], list[Example]] = defaultdict(list)
    m52_overlaps: set[tuple[str, str]] = set()
    for query in sorted(queries, key=lambda item: field(item, "id")):
        counts["queries"] += 1
        batch = indexed.pop(field(query, "id"), None)
        if batch is None or not isinstance(batch.get("candidates"), list):
            raise TrainingError("a query is missing its unique candidate batch")
        # The dumper left out a conversion that was cut off or fell back.
        skipped = [flag for flag in ("deadline_skipped", "degraded_skipped") if batch.get(flag)]
        if skipped:
            counts[skipped[0]] += 1
            continue
        work = field(query, "work")
        context = normalize(field(query, "left_context", allow_empty=True))
        reading = field(query, "input")
        chosen = field(query, "chosen")
        shown: dict[str, tuple[float, ...]] = {}
        candidates = batch["candidates"]
        assert isinstance(candidates, list)
        for candidate in candidates[:SHOWN_LIMIT]:
            if not isinstance(candidate, dict):
                raise TrainingError("candidate must be an object")
            surface = field(candidate, "surface")
            vector = feature_vector(candidate.get("features"), surface)
            shown.setdefault(surface, vector)
        if denied & _opportunity_keys(context, reading, [chosen, *shown]):
            m52_overlaps.add((context, reading))
            continue
        if chosen not in shown:
            counts["chosen_not_shown"] += 1
            continue
        negatives = [surface for surface in shown if surface != chosen][:NEGATIVE_LIMIT]
        if not negatives:
            counts["no_negatives"] += 1
            continue
        for surface, label, weight in [
            (chosen, 1, 1.0), *((surface, 0, 1.0 / len(negatives)) for surface in negatives),
        ]:
            key = (context, reading, surface)
            groups[key].append(Example(work, shown[surface], label, weight))
    if indexed:
        raise TrainingError("candidate batches contain ids without a query")

    counts["m52_overlaps"] = len(m52_overlaps)
    groups = {key: rows for key, rows in groups.items() if key[:2] not in m52_overlaps}
    works = sorted({row.work for rows in groups.values() for row in rows}, key=lambda work: (
        _fingerprint("work-split", work), work,
    ))
    if len(works) < 2:
        raise TrainingError("synthesis needs usable exposures from at least two works")
    holdout = set(works[:max(1, len(works) // 5)])
    splits_by_opportunity: dict[tuple[str, str], set[str]] = defaultdict(set)
    for (context, reading, _), examples in groups.items():
        splits_by_opportunity[(context, reading)].update(
            "holdout" if row.work in holdout else "train" for row in examples
        )
    counts["cross_split_opportunities"] = sum(len(splits) > 1 for splits in splits_by_opportunity.values())

    labels: list[Label] = []
    for (context, reading, surface), rows in sorted(groups.items()):
        splits = splits_by_opportunity[(context, reading)]
        if len(splits) > 1:
            continue
        split = next(iter(splits))
        if split_of is not None:
            split_of[(context, reading)] = split
        votes = sum(row.label for row in rows)
        if votes * 2 == len(rows):
            counts["tied_labels"] += 1
            continue
        label = int(votes * 2 > len(rows))
        agreed = [row for row in rows if row.label == label]
        if denied & _opportunity_keys(context, reading, (surface,)):
            raise TrainingError("M52 overlap remains in final dataset")
        labels.append({
            "features": list(agreed[0].features), "label": label, "split": split,
            "weight": math.fsum(row.weight for row in agreed) / len(agreed), "occurrences": len(rows),
        })
    return labels, dict(counts)


def fixture_rows() -> Iterator[tuple[dict[str, object], dict[str, object]]]:
    """Artificial examples exercising both choice outcomes without corpus data."""
    for work in range(5):
        for number in range(12):
            query_id = f"fixture-{work}-{number}"
            good = "架空甲" if number % 2 else "架空乙"
            surfaces = [good, "架空乙" if good == "架空甲" else "架空甲", "架空丙"]
            candidates = []
            for index, surface in enumerate(surfaces):
                corrected = (index + number) % 5 == 0
                features = extract_features_v1(
                    surface,
                    zenzai_avg_logprob=None if (index + number) % 7 == 0 else -0.4 - index - number * 0.02,
                    dictionary_score=0.8 - index * 0.2,
                    user_frequency=number * 0.03,
                    recency_score=0.5 / (1 + index),
                    typo_confidence=0.85 if corrected else None,
                    lattice_segment_count=1 + (number % 3),
                    is_named_entity=index == 0 and number % 2 == 0,
                    is_user_dict=index == 1 and number % 4 == 0,
                    is_neologism=index == 2 and number % 3 == 0,
                    is_typo_corrected=corrected,
                )
                candidates.append({"surface": surface, "features": features})
            if number % 2 == 0:
                candidates.reverse()
            yield (
                {"id": query_id, "work": f"fixture-{work}", "left_context": f"合成 {work}-{number}",
                 "input": "ふぃくすちゃ", "chosen": good},
                {"id": query_id, "candidates": candidates},
            )
