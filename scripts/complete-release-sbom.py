"""Enrich the MSI's Syft SPDX 2.3 document with declared build inputs.

Attribution comes from THIRD_PARTY_LICENSES; versions are never copied here.
Only the canonical release build (FetchContent, locked NuGet, app-local MSVC
runtime, sources committed under third_party/ with a PROVENANCE.json record,
the prebuilt ONNX Runtime pinned in cmake/OnnxRuntime.cmake) is supported. Missing or inconsistent evidence fails before writing output.
"""

import argparse
import base64
import copy
import hashlib
import json
from pathlib import Path
import re
import subprocess


# vcomp140.dll is the OpenMP runtime ggml imports; it ships from a different
# redist directory than the CRT, so the search covers every --runtime-dir.
RUNTIME_FILES = {"msvcp140.dll", "msvcp140_1.dll", "vcruntime140.dll", "vcruntime140_1.dll", "vcomp140.dll"}
BUILD_ONLY = {"Microsoft.Windows.SDK.BuildTools", "Microsoft.Windows.SDK.BuildTools.MSIX"}
# A source committed to the repo records its version and hashes beside it.
VENDORED_RECORD = "PROVENANCE.json"
ONNXRUNTIME = "prebuilt:onnxruntime"
# Each release MSI has its own SBOM (docs/sideload-packaging-spec.md 1.6.3).
# A selector without "packages" belongs to the base MSI only.
PACKAGES = ("base", "vulkan-addon")
ANNOTATIONS = {
    "base": "Declared canonical release build inputs, not an exhaustive binary scan. "
            "GoogleTest and Windows SDK BuildTools are test/build-only and not shipped. "
            "GGUF models, CUDA runtime and the Vulkan add-on are not in the base MSI. "
            "LicenseRef text is attribution from THIRD_PARTY_LICENSES, not a license grant.",
    "vulkan-addon": "Declared canonical build inputs of the Vulkan add-on host, not an exhaustive binary scan. "
                    "The Vulkan loader and GPU drivers come from the GPU vendor and are not shipped; "
                    "the MSVC runtime and ONNX Runtime ship in the base MSI. Vulkan SDK entries are headers compiled "
                    "into the host; the SDK tools are build-only.",
}


def runtime_file(directories, name):
    """Find an app-local runtime DLL across the supplied redist directories."""
    for directory in directories:
        candidate = Path(directory) / name
        if candidate.is_file():
            return candidate
    raise ValueError(f"App-local runtime file not found in any --runtime-dir: {name}")


def read_json(path):
    return json.loads(Path(path).read_text(encoding="utf-8-sig"))


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def inventory(root, package="base"):
    """Read version selectors and licenses from their attribution sections."""
    if package not in PACKAGES:
        raise ValueError(f"Unknown release package: {package}")
    text = (root / "THIRD_PARTY_LICENSES").read_text(encoding="utf-8")
    result = []
    for section in re.split(r"(?m)^## ", text)[1:]:
        markers = re.findall(r"<!-- sbom: (.+?) -->", section)
        if section.startswith("配布物へ同梱する") and len(markers) != 1:
            raise ValueError("Redistributed attribution needs one SBOM selector")
        for marker in markers:
            item = json.loads(marker)
            packages = item.pop("packages", ["base"])
            if not packages or set(packages) - set(PACKAGES):
                raise ValueError(f"Unknown release package in SBOM selector: {packages}")
            if package not in packages:
                continue
            license_line = re.search(r"(?m)^- License: (.+)", section)
            if not license_line:
                raise ValueError("SBOM selector has no attribution license")
            if not item["license"].startswith("LicenseRef-") and not license_line[1].startswith(item["license"]):
                raise ValueError("SPDX identifier differs from attribution license")
            item["attribution"] = re.sub(r"<!-- sbom: .+? -->\n?", "", section).strip()
            result.append(item)
    sources = [item["source"] for item in result]
    if len(sources) != len(set(sources)) or not result:
        raise ValueError("Missing or duplicate SBOM selectors")
    cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    pinned = {"cmake:" + key for key in re.findall(r"set\((AZOOKEY_\w+_GIT_TAG)\s", cmake)}
    pinned |= vendored_sources(root)
    if package == "base":
        if any(source.startswith("vulkan-sdk:") for source in sources):
            raise ValueError("Vulkan SDK attribution belongs to the Vulkan add-on")
        if {source for source in sources if not source.startswith("nuget:")} != pinned | {"runtime", ONNXRUNTIME}:
            raise ValueError("CMake/runtime attribution coverage differs")
    else:
        # The add-on ships one host: the same pinned sources plus Vulkan SDK headers,
        # and neither the MSVC runtime, ONNX Runtime nor NuGet packages (all ship in the base).
        sdk = {source for source in sources if source.startswith("vulkan-sdk:")}
        if not sdk or set(sources) - sdk != pinned:
            raise ValueError("CMake/Vulkan SDK attribution coverage differs")
    return result


def vendored_sources(root):
    """Selectors every third_party/ directory with a provenance record must have."""
    return {"vendored:" + record.parent.relative_to(root).as_posix()
            for record in (root / "third_party").glob("*/" + VENDORED_RECORD)}


def vendored(root, selector):
    """Return the version, archive URL and archive SHA256 of a committed source.

    Every file in the directory must be listed in its record with the SHA256 it
    has, so the build cannot compile bytes the record does not describe.
    """
    base = (root / "third_party").resolve()
    directory = (root / selector).resolve()
    if directory.parent != base:
        raise ValueError(f"Vendored source must be a third_party/ directory: {selector}")
    record = read_json(directory / VENDORED_RECORD)
    version = record.get("version", "")
    archive = record.get("archive") or {}
    url, digest = archive.get("url", ""), archive.get("sha256", "")
    if not re.fullmatch(r"\d+(\.\d+)+", version):
        raise ValueError(f"Vendored source needs a numeric version: {selector}")
    if not url.startswith("https://") or not re.fullmatch(r"[0-9a-f]{64}", digest):
        raise ValueError(f"Vendored source needs an https archive URL and its SHA256: {selector}")
    files = record.get("files") or {}
    present = {path.name for path in directory.iterdir() if path.name != VENDORED_RECORD}
    if not files or set(files) != present:
        raise ValueError(f"Vendored files and their record differ: {selector}")
    for name, expected in sorted(files.items()):
        if sha256(directory / name) != expected:
            raise ValueError(f"Vendored file differs from its record: {selector}/{name}")
    return version, url, [{"algorithm": "SHA256", "checksumValue": digest}]


def onnxruntime(root, build_dir):
    """Return the version, archive URL and archive SHA256 of the pinned x64 prebuilt.

    The DLL beside the built host is the one the MSI ships, so it must be the pinned one.
    """
    cmake = (root / "cmake/OnnxRuntime.cmake").read_text(encoding="utf-8")

    def pin(name, pattern):
        match = re.search(r"set\(AZOOKEY_ONNXRUNTIME_" + name + r'\s+"(' + pattern + r')"\)', cmake)
        if not match:
            raise ValueError(f"Missing ONNX Runtime pin: {name}")
        return match[1]

    version = pin("VERSION", r"\d+(?:\.\d+)+")
    archive = pin("X64_ZIP_SHA256", "[0-9a-f]{64}")
    if sha256(build_dir / "inference-host" / "onnxruntime.dll") != pin("X64_DLL_SHA256", "[0-9a-f]{64}"):
        raise ValueError("Built onnxruntime.dll differs from its pin")
    url = (f"https://github.com/microsoft/onnxruntime/releases/download/v{version}/"
           f"onnxruntime-win-x64-{version}.zip")
    return version, url, [{"algorithm": "SHA256", "checksumValue": archive}]


def nuget_packages(root):
    packages = {}
    for target in read_json(root / "settings-app/packages.lock.json")["dependencies"].values():
        for name, entry in target.items():
            value = (entry["resolved"], entry["contentHash"])
            if name in packages and packages[name] != value:
                raise ValueError(f"Conflicting NuGet resolutions: {name}")
            packages[name] = value
    return packages


def cmake_pin(root, build_dir, key):
    cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    match = re.search(r"set\(" + re.escape(key) + r'\s+"([0-9a-f]{40})"', cmake)
    if not match:
        raise ValueError(f"Missing full SHA pin: {key}")
    pin = match[1]
    cache = (build_dir / "CMakeCache.txt").read_text(encoding="utf-8")
    if not re.search(r"(?m)^" + key + ":STRING=" + pin + r"$", cache):
        raise ValueError(f"CMake cache differs from canonical pin: {key}")
    declarations = re.findall(r"FetchContent_Declare\(\s*([\w-]+)\s+([^)]*)\)", cmake, re.I)
    dependencies = {name.lower() for name, body in declarations
                    if re.search(r"GIT_TAG\s+\$\{" + re.escape(key) + r"\}", body)}
    if len(dependencies) != 1:
        raise ValueError(f"Expected one FetchContent declaration using {key}")
    dependency = dependencies.pop()
    source = build_dir / "_deps" / (dependency + "-src")
    # Reject local-source overrides: they take precedence over FetchContent.
    for variable in (key.replace("GIT_TAG", "SOURCE_DIR"), "FETCHCONTENT_SOURCE_DIR_" + dependency.upper()):
        value = re.search(r"(?m)^" + variable + r":[^=]+=(.*)$", cache)
        if value and value[1] and (Path(value[1]) / "CMakeLists.txt").exists():
            if Path(value[1]).resolve() != source.resolve():
                raise ValueError(f"Unsupported local source override: {variable}")
    # Verify the fetched checkout too: a cache variable alone is not build evidence.
    if not (source / ".git").exists():
        raise ValueError(f"Missing FetchContent checkout: {source}; canonical release build required")
    try:
        actual = subprocess.check_output(["git", "-C", str(source), "rev-parse", "HEAD"], text=True, stderr=subprocess.PIPE).strip()
        # Use the checkout's Git attributes / CRLF normalization, and compare both
        # staged and unstaged tracked changes. Do not override clone-time settings.
        dirty = subprocess.check_output(["git", "-C", str(source), "diff", "--name-only", "HEAD", "--"], text=True, stderr=subprocess.PIPE)
    except subprocess.CalledProcessError as error:
        raise ValueError(f"Cannot inspect FetchContent checkout: {source}") from error
    if actual != pin or dirty:
        raise ValueError(f"Fetched source differs from pin: {dependency}")
    return pin


def vulkan_sdk_header(build_dir, sdk, relative):
    """Return the SDK version and SHA256 of a header the Vulkan build compiled in."""
    version = sdk.name
    if not re.fullmatch(r"\d+\.\d+\.\d+\.\d+", version):
        raise ValueError("Vulkan SDK directory must be named by its version: " + version)
    cache = (build_dir / "CMakeCache.txt").read_text(encoding="utf-8")
    include = re.search(r"(?m)^Vulkan_INCLUDE_DIR:[^=]+=(.*)$", cache)
    if not include or Path(include[1]).resolve() != (sdk / "Include").resolve():
        raise ValueError("CMake cache did not use the supplied Vulkan SDK")
    header = (sdk / relative).resolve()
    if not header.is_relative_to(sdk.resolve()) or not header.is_file():
        raise ValueError(f"Vulkan SDK header not found: {relative}")
    return version, sha256(header)


def msi_root(document, msi, version):
    """Reuse the single MSI package described by Syft; reject ambiguous input."""
    if not re.fullmatch(r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)", version):
        raise ValueError("Expected release version MAJOR.MINOR.PATCH")
    if any(int(part) > limit for part, limit in zip(version.split("."), (255, 255, 65535))):
        raise ValueError("Release version exceeds MSI limits")
    described = set(document.get("documentDescribes", []))
    described.update(r["relatedSpdxElement"] for r in document.get("relationships", [])
                     if r["spdxElementId"] == document["SPDXID"] and r["relationshipType"] == "DESCRIBES")
    roots = [p for p in document.get("packages", []) if p["SPDXID"] in described]
    if len(described) != 1 or len(roots) != 1:
        raise ValueError("Expected one described MSI package in Syft output")
    package = roots[0]
    # Accept portable filenames and Windows/POSIX source paths from Syft.
    if package["name"].replace("\\", "/").rsplit("/", 1)[-1] != msi.name:
        raise ValueError("Syft root does not describe the supplied MSI")
    digest = sha256(msi)
    checksums = package.setdefault("checksums", [])
    for checksum in checksums:
        if checksum["algorithm"] == "SHA256" and checksum["checksumValue"].lower() != digest:
            raise ValueError("Syft MSI checksum differs from supplied artifact")
    if not any(c["algorithm"] == "SHA256" for c in checksums):
        checksums.append({"algorithm": "SHA256", "checksumValue": digest})
    package["versionInfo"] = version
    return package["SPDXID"]


def complete(document, root, build_dir, runtime_info, runtime_dirs, msi, version,
             package="base", vulkan_sdk=None):
    if (package == "vulkan-addon") != (vulkan_sdk is not None):
        raise ValueError("--vulkan-sdk is required for, and only for, the Vulkan add-on")
    if (package == "base") != (runtime_info is not None and bool(runtime_dirs)):
        raise ValueError("--runtime-info and --runtime-dir are required for, and only for, the base MSI")
    if document.get("spdxVersion") != "SPDX-2.3":
        raise ValueError("Expected a Syft SPDX-2.3 document")
    result = copy.deepcopy(document)
    result["creationInfo"]["creators"].append("Tool: azookey-complete-release-sbom")
    packages = result.setdefault("packages", [])
    relationships = result.setdefault("relationships", [])
    licenses = result.setdefault("hasExtractedLicensingInfos", [])
    ids = {document["SPDXID"]} | {x["SPDXID"] for field in ("packages", "files") for x in result.get(field, [])}

    def add(name, version, license_id, comment, download="NOASSERTION", checksums=None):
        identifier = "SPDXRef-azookey-" + hashlib.sha256(name.encode()).hexdigest()[:20]
        if identifier in ids:
            raise ValueError(f"Duplicate SBOM package: {name}")
        ids.add(identifier)
        package = {"SPDXID": identifier, "name": name, "versionInfo": version,
                   "downloadLocation": download, "filesAnalyzed": False,
                   "licenseConcluded": "NOASSERTION", "licenseDeclared": license_id,
                   "copyrightText": "NOASSERTION", "comment": comment}
        if checksums:
            package["checksums"] = checksums
        packages.append(package)
        return identifier

    root_id = msi_root(result, msi, version)
    # The add-on ships no settings app and no MSVC runtime; both come with the base.
    locked = nuget_packages(root) if package == "base" else {}
    covered = set()
    runtime = []
    if package == "base":
        runtime = read_json(runtime_info)
        if len(runtime) != len(RUNTIME_FILES) or {x["name"] for x in runtime} != RUNTIME_FILES:
            raise ValueError("Expected exactly the app-local MSVC runtime DLLs: "
                             + ", ".join(sorted(RUNTIME_FILES)))
    for item in inventory(root, package):
        source, _, selector = item["source"].partition(":")
        license_id = item["license"]
        if license_id.startswith("LicenseRef-"):
            if any(x["licenseId"] == license_id for x in licenses):
                raise ValueError(f"Duplicate extracted license: {license_id}")
            licenses.append({"licenseId": license_id, "name": item["name"], "extractedText": item["attribution"]})
        entries = []
        if source == "cmake":
            version = cmake_pin(root, build_dir, selector)
            url = re.search(r"https://github.com/[^`\s）]+\.git", item["attribution"])
            if not url:
                raise ValueError("CMake attribution needs its upstream Git URL")
            entries.append((item["name"], version, "git+" + url[0] + "@" + version, None))
        elif source == "nuget":
            for name, (version, content_hash) in sorted(locked.items()):
                if name == selector or (selector.endswith(".") and name.startswith(selector)):
                    if name in covered:
                        raise ValueError(f"Duplicate NuGet attribution: {name}")
                    covered.add(name)
                    digest = base64.b64decode(content_hash, validate=True)
                    if len(digest) != 64:
                        raise ValueError("Invalid NuGet SHA512")
                    entries.append((name, version, f"https://www.nuget.org/api/v2/package/{name}/{version}",
                                    [{"algorithm": "SHA512", "checksumValue": digest.hex()}]))
        elif source == "runtime":
            for entry in runtime:
                if not re.fullmatch(r"\d+\.\d+\.\d+\.\d+", entry["version"]) or entry["version"] == "0.0.0.0":
                    raise ValueError("Missing numeric CRT file version")
                digest = sha256(runtime_file(runtime_dirs, entry["name"]))
                if digest != entry["sha256"]:
                    raise ValueError("CRT changed after version capture")
                entries.append((entry["name"], entry["version"], "NOASSERTION",
                                [{"algorithm": "SHA256", "checksumValue": digest}]))
        elif source == "vendored":
            version, download, checksums = vendored(root, selector)
            entries.append((item["name"], version, download, checksums))
        elif item["source"] == ONNXRUNTIME:
            version, download, checksums = onnxruntime(root, build_dir)
            if any(pin not in item["attribution"] for pin in (download, checksums[0]["checksumValue"])):
                raise ValueError("ONNX Runtime attribution differs from its pin")
            entries.append((item["name"], version, download, checksums))
        elif source == "vulkan-sdk":
            sdk_version, digest = vulkan_sdk_header(build_dir, vulkan_sdk, selector)
            entries.append((item["name"], sdk_version, "NOASSERTION",
                            [{"algorithm": "SHA256", "checksumValue": digest}]))
        else:
            raise ValueError(f"Unknown SBOM source: {source}")
        if not entries:
            raise ValueError(f"Attribution selector matches no dependency: {item['source']}")
        for name, version, download, checksums in entries:
            identifier = add(name, version, license_id, item["attribution"], download, checksums)
            relationships.append({"spdxElementId": root_id, "relationshipType": "DEPENDS_ON", "relatedSpdxElement": identifier})
    if package == "base" and set(locked) - covered != BUILD_ONLY:
        raise ValueError("NuGet lock and THIRD_PARTY_LICENSES coverage differ")
    result.setdefault("annotations", []).append({
        "annotationDate": result["creationInfo"]["created"], "annotationType": "OTHER",
        "annotator": "Tool: azookey-complete-release-sbom",
        "comment": ANNOTATIONS[package]})
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("input", "output", "build-dir", "msi"):
        parser.add_argument("--" + flag, required=True, type=Path)
    parser.add_argument("--package", choices=PACKAGES, default="base")
    # Base only. The CRT and the OpenMP runtime live in sibling redist directories.
    parser.add_argument("--runtime-info", type=Path)
    parser.add_argument("--runtime-dir", type=Path, action="append")
    # Vulkan add-on only: the SDK root the build configured against.
    parser.add_argument("--vulkan-sdk", type=Path)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--version", required=True)
    args = parser.parse_args()
    # Usage errors keep argparse's exit status 2; complete() re-checks for library callers.
    if args.package == "base" and (args.runtime_info is None or not args.runtime_dir):
        parser.error("--runtime-info and --runtime-dir are required for the base MSI")
    if (args.package == "vulkan-addon") != (args.vulkan_sdk is not None):
        parser.error("--vulkan-sdk is required for, and only for, --package vulkan-addon")
    if args.package == "vulkan-addon" and (args.runtime_info is not None or args.runtime_dir):
        parser.error("--runtime-info and --runtime-dir are not used for --package vulkan-addon")
    try:
        result = complete(read_json(args.input), args.root, args.build_dir, args.runtime_info, args.runtime_dir,
                          args.msi, args.version, args.package, args.vulkan_sdk)
    except (ValueError, OSError) as error:
        parser.exit(1, f"Release SBOM error: {error}\n")
    args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"Completed release SBOM: {len(result['packages'])} packages")


if __name__ == "__main__":
    main()
