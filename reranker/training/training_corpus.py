"""Pinned corpus inputs and query extraction from Aozora Bunko and Tatoeba.

A query is one to three consecutive phrases (a content word with the particles and
auxiliaries after it) of the source text: the user types its reading and chooses
its surface. Readings come from Sudachi, overridden by Aozora ruby.
"""

from __future__ import annotations

import bz2
from collections import Counter
from collections.abc import Callable, Iterator
import csv
from dataclasses import asdict, dataclass
import hashlib
from http.client import HTTPMessage
import io
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import tempfile
import time
from typing import IO, BinaryIO, Protocol, cast
import urllib.error
import urllib.parse
import urllib.request
import zipfile


class TrainingError(ValueError):
    """Invalid training input or failed verification."""


TATOEBA_LICENSE = "CC-BY-2.0-FR"
AOZORA_HOST = "https://www.aozora.gr.jp/"
AOZORA_WORKS = 300
AOZORA_QUERIES_PER_WORK = 75
TATOEBA_SENTENCES = 20000
MAX_READING_LENGTH = 30
MAX_LINE_BYTES = 40000  # SudachiPy rejects longer inputs.


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(1 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def json_bytes(value: object) -> bytes:
    return (json.dumps(value, ensure_ascii=False, sort_keys=True, allow_nan=False) + "\n").encode()


@dataclass(frozen=True)
class Asset:
    id: str
    url: str
    revision: str
    sha256: str | None
    license: str
    notice: str
    member: str

    def cache_path(self, cache: Path) -> Path:
        suffix = PurePosixPath(urllib.parse.urlsplit(self.url).path).suffix
        return cache / f"asset-{self.id}{suffix}"


def load_manifest(path: Path) -> tuple[list[Asset], Asset]:
    manifest = json.loads(path.read_bytes())
    if not isinstance(manifest, dict) or manifest.get("schema") != 1:
        raise TrainingError("invalid source manifest schema")
    corpora = manifest.get("corpora")
    if not isinstance(corpora, list):
        raise TrainingError("source manifest requires a corpora list")

    def parse(row: object, licenses: set[str], *, pending_hash: bool = False) -> Asset:
        required = {"id", "url", "revision", "sha256", "license", "notice", "member"}
        if not isinstance(row, dict) or set(row) != required:
            raise TrainingError("invalid source manifest asset fields")
        for key in required - {"sha256"}:
            if not isinstance(row[key], str) or not row[key].strip():
                raise TrainingError(f"invalid source manifest field: {key}")
        digest = row["sha256"]
        if not (digest is None and pending_hash) and (
            not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest)
        ):
            raise TrainingError("source asset requires a lowercase SHA256")
        url = urllib.parse.urlsplit(row["url"])
        if not url.hostname or url.scheme != "https" or url.username or url.password or url.fragment:
            raise TrainingError("source asset requires a plain HTTPS URL")
        if not re.fullmatch(r"[a-z0-9][a-z0-9_-]{0,79}", row["id"]):
            raise TrainingError("invalid source asset id")
        member = PurePosixPath(row["member"])
        if member.is_absolute() or ".." in member.parts or "\\" in row["member"]:
            raise TrainingError("invalid source archive member")
        if row["license"] not in licenses:
            raise TrainingError("source asset license is outside the allowlist")
        return Asset(**row)

    works = [parse(row, {"PD", TATOEBA_LICENSE}) for row in corpora]
    dictionary = parse(manifest.get("reading_dictionary"), {"Apache-2.0"}, pending_hash=True)
    if len({asset.id for asset in [*works, dictionary]}) != len(works) + 1:
        raise TrainingError("duplicate source asset id")
    return works, dictionary


class _HttpsOnly(urllib.request.HTTPRedirectHandler):
    def redirect_request(
        self, req: urllib.request.Request, fp: IO[bytes], code: int, msg: str,
        headers: HTTPMessage, newurl: str,
    ) -> urllib.request.Request | None:
        if urllib.parse.urlsplit(newurl).scheme != "https":
            raise TrainingError("source download redirected outside HTTPS")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def _open_url(url: str) -> BinaryIO:
    return cast(BinaryIO, urllib.request.build_opener(_HttpsOnly()).open(url, timeout=60))


def verify_cached(asset: Asset, cache: Path) -> Path:
    path = asset.cache_path(cache)
    if asset.sha256 is None:
        raise TrainingError(f"source hash awaits approval: {asset.id}")
    if not path.is_file() or sha256_file(path) != asset.sha256:
        raise TrainingError(f"missing cache or SHA256 mismatch: {asset.id}")
    return path


def fetch_asset(
    asset: Asset, cache: Path, *, offline: bool, opener: Callable[[str], BinaryIO] = _open_url,
) -> Path:
    path = asset.cache_path(cache)
    if asset.sha256 is None or offline or path.exists():
        return verify_cached(asset, cache)
    cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=cache) as scratch:
        staged = Path(scratch) / "source"
        with opener(asset.url) as stream, staged.open("wb") as output:
            shutil.copyfileobj(stream, output)
        if sha256_file(staged) != asset.sha256:
            raise TrainingError(f"source SHA256 mismatch: {asset.id}")
        staged.replace(path)
    return path


def _work_rank(row: dict[str, str]) -> str:
    return hashlib.sha256(f"aozora:{row['作品ID']}".encode()).hexdigest()


def select_works(list_zip: Path, count: int = AOZORA_WORKS) -> list[dict[str, str]]:
    """Pick public-domain works from the Aozora person-and-work list, one per author.

    Eligible: every person of the work has no copyright on either flag, modern kana
    usage, and a ruby text archive on the Aozora site. Order is a hash of the work id.
    """
    with zipfile.ZipFile(list_zip) as archive:
        name = next(name for name in archive.namelist() if name.endswith(".csv"))
        rows = list(csv.DictReader(io.StringIO(archive.read(name).decode("utf-8-sig"))))
    works: dict[str, list[dict[str, str]]] = {}
    for row in rows:
        works.setdefault(row["作品ID"], []).append(row)
    eligible = [
        people for people in works.values()
        if all(
            row["作品著作権フラグ"] == "なし" and row["人物著作権フラグ"] == "なし"
            and row["文字遣い種別"] == "新字新仮名" for row in people
        )
        and people[0]["テキストファイルURL"].startswith(AOZORA_HOST)
        and "_ruby_" in people[0]["テキストファイルURL"]
        and people[0]["テキストファイルURL"].endswith(".zip")
    ]
    selected: list[dict[str, str]] = []
    authors: set[str] = set()
    for people in sorted(eligible, key=lambda people: _work_rank(people[0])):
        author = next((row for row in people if row["役割フラグ"] == "著者"), people[0])
        if author["人物ID"] in authors:
            continue
        authors.add(author["人物ID"])
        credits = "、".join(f"{row['役割フラグ']} {row['姓']}{row['名']}" for row in people)
        first = people[0]
        selected.append({
            "id": f"aozora-{first['作品ID']}", "url": first["テキストファイルURL"],
            "notice": (
                f"青空文庫「{first['作品名']}」{credits}。底本: {first['底本名1']}。"
                f"入力: {first['入力者']}、校正: {first['校正者']}。"
            ),
        })
        if len(selected) == count:
            break
    return selected


def pin_works(
    selected: list[dict[str, str]], cache: Path, revision: str,
    *, opener: Callable[[str], BinaryIO] | None = None, delay: float = 1.0,
) -> list[dict[str, str | None]]:
    """Download the selected archives once and return their manifest rows."""
    cache.mkdir(parents=True, exist_ok=True)
    rows = []
    for work in selected:
        asset = Asset(work["id"], work["url"], revision, None, "PD", work["notice"], "pending")
        path = asset.cache_path(cache)
        if not path.is_file():
            with (opener or _open_url)(asset.url) as stream:
                data = stream.read()
            path.write_bytes(data)
            time.sleep(delay)
        with zipfile.ZipFile(path) as archive:
            members = [name for name in archive.namelist() if name.lower().endswith(".txt")]
        if len(members) != 1:
            raise TrainingError(f"expected one text in the archive: {asset.id}")
        rows.append({**asdict(asset), "sha256": sha256_file(path), "member": members[0]})
    return rows


@dataclass(frozen=True)
class ReadingUnit:
    surface: str
    reading: str
    pos: tuple[str, str] = ("", "")


class _Morpheme(Protocol):
    def surface(self) -> str: ...
    def reading_form(self) -> str: ...
    def part_of_speech(self) -> tuple[str, ...]: ...


def sudachi_reader(dictionary: Asset, cache: Path) -> Callable[[str], list[ReadingUnit]]:
    from sudachipy import dictionary as sudachi_dictionary  # type: ignore[import-untyped]

    archive_path = verify_cached(dictionary, cache)
    with zipfile.ZipFile(archive_path) as archive:
        with archive.open(dictionary.member) as source:
            hasher = hashlib.sha256()
            for chunk in iter(lambda: source.read(1 << 20), b""):
                hasher.update(chunk)
            digest = hasher.hexdigest()
        dic_path = cache / f"sudachi-{digest}.dic"
        if not dic_path.exists():
            with tempfile.TemporaryDirectory(dir=cache) as scratch:
                staged = Path(scratch) / dic_path.name
                with archive.open(dictionary.member) as source, staged.open("wb") as target:
                    shutil.copyfileobj(source, target)
                if sha256_file(staged) != digest:
                    raise TrainingError("Sudachi dictionary SHA256 mismatch during extraction")
                try:
                    staged.rename(dic_path)
                except FileExistsError:
                    # A concurrent prepare already published the dictionary.
                    pass
    if sha256_file(dic_path) != digest:
        raise TrainingError("cached Sudachi dictionary SHA256 mismatch")
    tokenizer = sudachi_dictionary.Dictionary(dict=str(dic_path.resolve())).create()

    def read(text: str) -> list[ReadingUnit]:
        tokens: list[_Morpheme] = tokenizer.tokenize(text)
        units = []
        for token in tokens:
            pos = token.part_of_speech()
            units.append(ReadingUnit(token.surface(), token.reading_form(), (pos[0], pos[1])))
        return units

    return read


_ANNOTATION = re.compile(r"［＃[^］]*］")
_RUBY = re.compile(r"｜([^｜《》\n]+)《([^《》\n]+)》|([一-龯㐀-䶿々〆〇ヶ仝]+)《([^《》\n]+)》")
_KANA = re.compile(r"[ぁ-ゖァ-ヶー]")
_ALNUM = re.compile(r"[0-9A-Za-z０-９Ａ-Ｚａ-ｚ]")
_BREAK_POS = {"補助記号", "空白", "記号"}
_DEPENDENT_POS = {"助詞", "助動詞", "接尾辞"}


def to_hiragana(text: str) -> str:
    return "".join(chr(ord(char) - 0x60) if "ァ" <= char <= "ヶ" else char for char in text)


@dataclass(frozen=True)
class Ruby:
    start: int
    end: int
    reading: str


def aozora_line(line: str) -> tuple[str, list[Ruby]] | None:
    """Strip annotations and ruby, keeping the ruby spans over the plain text.

    None for lines that lose text: gaiji notes, vertical repeat marks, unbalanced ruby.
    """
    if "※［＃" in line or "／＼" in line or "／″＼" in line or len(line.encode()) > MAX_LINE_BYTES:
        return None
    line = _ANNOTATION.sub("", line)
    if any(marker in _RUBY.sub("", line) for marker in "｜《》"):
        return None
    plain = ""
    rubies = []
    offset = 0
    for match in _RUBY.finditer(line):
        plain += line[offset:match.start()]
        base = match[1] or match[3]
        rubies.append(Ruby(len(plain), len(plain) + len(base), match[2] or match[4]))
        plain += base
        offset = match.end()
    return plain + line[offset:], rubies


@dataclass(frozen=True)
class Phrase:
    start: int
    surface: str
    reading: str | None  # None: not usable as a query.


def _group_reading(plain: str, start: int, end: int, rubies: list[Ruby]) -> str | None:
    """Ruby readings where they cover the text, and the kana between them as written."""
    by_start = {ruby.start: ruby for ruby in rubies}
    reading = ""
    position = start
    while position < end:
        ruby = by_start.get(position)
        if ruby is not None:
            reading += ruby.reading
            position = ruby.end
        elif _KANA.fullmatch(plain[position]):
            reading += plain[position]
            position += 1
        else:
            return None
    return reading


def _units(
    plain: str, rubies: list[Ruby], read: Callable[[str], list[ReadingUnit]],
) -> Iterator[tuple[int, int, str | None, list[ReadingUnit]]]:
    """Morphemes, merged where one ruby span crosses their boundary."""
    offset = 0
    group: list[ReadingUnit] = []
    group_start = 0
    for unit in read(plain):
        if not group:
            group_start = offset
        group.append(unit)
        offset += len(unit.surface)
        if any(ruby.start < offset < ruby.end for ruby in rubies):
            continue
        inside = [ruby for ruby in rubies if group_start <= ruby.start and ruby.end <= offset]
        if inside:
            reading = _group_reading(plain, group_start, offset, inside)
        else:
            # Out-of-vocabulary words have no reading; only kana reads as written.
            readings = [
                part.reading or (part.surface if all(map(_KANA.fullmatch, part.surface)) else "")
                for part in group
            ]
            reading = "".join(readings) if all(readings) else None
        yield group_start, offset, reading, group
        group = []
    if group:
        yield group_start, offset, None, group


def _continues(previous: ReadingUnit, unit: ReadingUnit) -> bool:
    pos, sub = unit.pos
    before, before_sub = previous.pos
    if before == "接頭辞" or pos in _DEPENDENT_POS:
        return True
    if sub == "非自立可能":
        return (
            before in {"動詞", "形容詞", "助動詞"} or before_sub == "接続助詞"
            or (before == "名詞" and pos == "動詞" and unit.surface[:1] in ("し", "す", "さ", "せ"))
        )
    return pos == "名詞" and before == "名詞"


def phrase_runs(
    plain: str, rubies: list[Ruby], read: Callable[[str], list[ReadingUnit]], counts: Counter[str],
) -> Iterator[list[Phrase]]:
    """Phrases of a line, in runs that punctuation and spaces separate."""
    run: list[list[tuple[int, int, str | None, list[ReadingUnit]]]] = []

    def finish() -> Iterator[list[Phrase]]:
        phrases = []
        for members in run:
            surface = plain[members[0][0]:members[-1][1]]
            readings = [member[2] for member in members]
            reading = (
                None if any(value is None for value in readings)
                else to_hiragana("".join(value for value in readings if value is not None))
            )
            if members[0][3][0].pos[0] in _DEPENDENT_POS:
                reason = "fragment"
            elif _ALNUM.search(surface):
                reason = "alphanumeric"
            elif reading is None:
                reason = "ruby_unresolved"
            elif not re.fullmatch(r"[ぁ-ゖー]+", reading):
                reason = "non_kana_reading"
            elif len(reading) > MAX_READING_LENGTH:
                reason = "too_long"
            else:
                reason = ""
            counts[f"phrase_{reason or 'usable'}"] += 1
            phrases.append(Phrase(members[0][0], surface, None if reason else reading))
        run.clear()
        if phrases:
            yield phrases

    for member in _units(plain, rubies, read):
        first = member[3][0]
        if first.pos[0] in _BREAK_POS or not first.surface.strip():
            yield from finish()
        elif run and _continues(run[-1][-1][3][-1], first):
            run[-1].append(member)
        else:
            run.append([member])
    yield from finish()


def _rank(identifier: str) -> str:
    return hashlib.sha256(identifier.encode()).hexdigest()


def line_queries(
    prefix: str, work: str, context: str, plain: str, rubies: list[Ruby],
    read: Callable[[str], list[ReadingUnit]], counts: Counter[str],
) -> Iterator[dict[str, str]]:
    """One query per usable phrase start, spanning one (60%), two (30%) or three phrases."""
    for run in phrase_runs(plain, rubies, read, counts):
        for index, first in enumerate(run):
            if first.reading is None:
                continue
            query_id = f"{prefix}:{first.start}"
            draw = int(_rank(query_id)[:8], 16) % 10
            surface, reading = first.surface, first.reading
            for phrase in run[index + 1:index + 1 + (draw >= 6) + (draw >= 9)]:
                if phrase.reading is None or len(reading + phrase.reading) > MAX_READING_LENGTH:
                    break
                surface += phrase.surface
                reading += phrase.reading
            yield {
                "id": query_id, "work": work,
                "left_context": (context + plain[:first.start])[-200:],
                "input": reading, "chosen": surface,
            }


def _body(text: str) -> list[str]:
    lines = text.partition("\n底本：")[0].splitlines()
    separators = [i for i, line in enumerate(lines[:40]) if re.fullmatch(r"-{10,}", line)]
    if len(separators) >= 2:
        return lines[separators[1] + 1:]
    for i, line in enumerate(lines):
        if not line.strip():
            return lines[i + 1:]
    raise TrainingError("Aozora text does not have a header boundary")


def read_work(
    asset: Asset, cache: Path, read: Callable[[str], list[ReadingUnit]], counts: Counter[str],
) -> Iterator[dict[str, str]]:
    """A fixed sample of the queries of one Aozora work, in text order."""
    with zipfile.ZipFile(verify_cached(asset, cache)) as archive:
        text = archive.read(asset.member).decode("cp932").replace("\r\n", "\n")
    queries: list[dict[str, str]] = []
    context = ""
    for line_no, line in enumerate(_body(text), 1):
        if not line.strip():
            context = ""
            continue
        parsed = aozora_line(line)
        if parsed is None:
            counts["lines_dropped"] += 1
            context = ""
            continue
        plain, rubies = parsed
        queries.extend(line_queries(
            f"{asset.id}:{line_no}", asset.id, context, plain, rubies, read, counts,
        ))
        context = (context + plain + "\n")[-200:]
    chosen = {query["id"] for query in sorted(queries, key=lambda q: _rank(q["id"]))[:AOZORA_QUERIES_PER_WORK]}
    yield from (query for query in queries if query["id"] in chosen)


def read_tatoeba(
    asset: Asset, cache: Path, read: Callable[[str], list[ReadingUnit]], counts: Counter[str],
    contributors: dict[str, str],
) -> Iterator[dict[str, str]]:
    """One query from each of a fixed sample of owned sentences.

    Records the contributor of every sentence a query comes from: CC BY needs the
    author, so ownerless sentences are left out.
    """
    with bz2.open(verify_cached(asset, cache), "rt", encoding="utf-8") as stream:
        rows = [line.rstrip("\n").split("\t") for line in stream]
    owned = []
    for row in rows:
        if len(row) != 6 or row[1] != "jpn":
            raise TrainingError("unexpected Tatoeba export row")
        if row[3] in ("", "\\N"):
            counts["sentences_without_owner"] += 1
        else:
            owned.append((row[0], row[2], row[3]))
    used = 0
    for sentence_id, sentence, owner in sorted(owned, key=lambda row: _rank(f"{asset.id}:{row[0]}")):
        if used == TATOEBA_SENTENCES:
            return
        queries = list(line_queries(
            f"{asset.id}:{sentence_id}", f"tatoeba-{sentence_id}", "", sentence, [], read, counts,
        ))
        if not queries:
            counts["sentences_without_query"] += 1
            continue
        used += 1
        contributors[sentence_id] = owner
        yield min(queries, key=lambda q: _rank(q["id"]))
