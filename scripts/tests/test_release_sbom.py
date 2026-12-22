"""Portable release SBOM regression tests; no compiler or downloaded models."""

import copy
import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("release_sbom", ROOT / "scripts/complete-release-sbom.py")
SBOM = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(SBOM)


class ReleaseSbomTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        for name in ("CMakeLists.txt", "cmake/OnnxRuntime.cmake", "THIRD_PARTY_LICENSES",
                     "settings-app/packages.lock.json"):
            target = self.root / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, target)
        # A small stand-in for third_party/sqlite: the real amalgamation is checked
        # against its record once, in test_repository_sqlite_matches_its_record.
        self.vendored = self.root / "third_party" / "sqlite"
        self.vendored.mkdir(parents=True)
        for name in ("sqlite3.c", "sqlite3.h"):
            (self.vendored / name).write_bytes(b"fixture " + name.encode())
        self.vendored_record = {
            "name": "SQLite", "version": "3.0.0",
            "archive": {"url": "https://example.test/sqlite.zip", "sha256": "b" * 64},
            "files": {name: SBOM.sha256(self.vendored / name) for name in ("sqlite3.c", "sqlite3.h")},
        }
        self.write_vendored_record()
        self.build = self.root / "build"
        self.build.mkdir()
        for name in ("llama_cpp", "wil"):
            (self.build / "_deps" / (name + "-src") / ".git").mkdir(parents=True)
        # The pin of the DLL is replaced by the hash of a stand-in for the 20 MB file.
        self.onnxruntime = self.build / "inference-host" / "onnxruntime.dll"
        self.onnxruntime.parent.mkdir()
        self.onnxruntime.write_bytes(b"fixture, not a real DLL")
        self.onnxruntime_cmake = self.root / "cmake/OnnxRuntime.cmake"
        self.onnxruntime_cmake.write_text(
            re.sub(r'(X64_DLL_SHA256\s+")[0-9a-f]{64}', r"\g<1>" + SBOM.sha256(self.onnxruntime),
                   self.onnxruntime_cmake.read_text(encoding="utf-8")), encoding="utf-8")
        self.pins = dict(re.findall(r'set\((AZOOKEY_\w+_GIT_TAG)\s+"([0-9a-f]{40})"',
                                    (self.root / "CMakeLists.txt").read_text(encoding="utf-8")))
        self.cache = self.build / "CMakeCache.txt"
        self.cache.write_text("".join(f"{k}:STRING={v}\n" for k, v in self.pins.items()), encoding="utf-8")
        # The CRT and the OpenMP runtime ship from sibling redist directories,
        # so the fixture keeps them apart and passes both as --runtime-dir.
        self.crt_dir = self.root
        self.openmp_dir = self.root / "openmp"
        self.openmp_dir.mkdir()
        self.runtime_dirs = [self.crt_dir, self.openmp_dir]
        self.runtime = []
        for name in sorted(SBOM.RUNTIME_FILES):
            path = (self.openmp_dir if name.startswith("vcomp") else self.crt_dir) / name
            path.write_bytes(name.encode())
            self.runtime.append({"name": name, "version": "14.44.35211.0", "sha256": SBOM.sha256(path)})
        self.runtime_info = self.root / "runtime.json"
        self.runtime_info.write_text(json.dumps(self.runtime), encoding="utf-8")
        self.msi = self.root / "azooKey-0.0.0-x64.msi"
        self.msi.write_bytes(b"fixture, not a real MSI")
        # Captured from a real WiX MSI with Syft 1.51.1 on Windows. Only the
        # workspace path (including IDs), namespace UUID and timestamp were sanitized.
        self.document = SBOM.read_json(Path(__file__).parent / "fixtures/release-msi.syft.spdx.json")
        package = self.document["packages"][0]
        self.root_id = package["SPDXID"]
        # Portable tests substitute tiny bytes for the binary, preserving Syft's shape.
        package["checksums"][0]["checksumValue"] = SBOM.sha256(self.msi)
        package["versionInfo"] = "sha256:" + SBOM.sha256(self.msi)

    def write_vendored_record(self):
        (self.vendored / SBOM.VENDORED_RECORD).write_text(json.dumps(self.vendored_record), encoding="utf-8")

    def git(self, args, **_):
        if "diff" in args:
            return ""
        key = "AZOOKEY_LLAMA_CPP_GIT_TAG" if "llama_cpp-src" in args[2] else "AZOOKEY_WIL_GIT_TAG"
        return self.pins[key] + "\n"

    def generate(self, runtime_dirs=None):
        with patch.object(SBOM.subprocess, "check_output", side_effect=self.git):
            return SBOM.complete(self.document, self.root, self.build, self.runtime_info,
                                 runtime_dirs or self.runtime_dirs, self.msi, "1.2.3")

    def test_release_inventory_preserves_syft_and_links_dependencies(self):
        before = copy.deepcopy(self.document)
        result = self.generate()
        self.assertEqual(before, self.document)
        self.assertEqual(result["packages"][0]["SPDXID"], before["packages"][0]["SPDXID"])
        self.assertEqual(result["packages"][0]["versionInfo"], "1.2.3")
        self.assertEqual(result["relationships"][0], before["relationships"][0])
        packages = {x["name"]: x for x in result["packages"]}
        self.assertEqual(packages["llama.cpp"]["versionInfo"], self.pins["AZOOKEY_LLAMA_CPP_GIT_TAG"])
        self.assertEqual(packages["WIL"]["versionInfo"], self.pins["AZOOKEY_WIL_GIT_TAG"])
        for entry in self.runtime:
            self.assertEqual(packages[entry["name"]]["versionInfo"], entry["version"])
            self.assertEqual(packages[entry["name"]]["checksums"][0]["checksumValue"], entry["sha256"])
        for name, (version, _) in SBOM.nuget_packages(self.root).items():
            if name in SBOM.BUILD_ONLY:
                self.assertNotIn(name, packages)
            else:
                self.assertEqual(packages[name]["versionInfo"], version)
        self.assertNotIn("GoogleTest", packages)
        self.assertIn("GoogleTest", result["annotations"][0]["comment"])
        self.assertEqual({x["licenseId"] for x in result["hasExtractedLicensingInfos"]},
                         {"LicenseRef-MSVC-runtime", "LicenseRef-Windows-App-SDK"})
        root_id = result["packages"][0]["SPDXID"]
        self.assertEqual(result["packages"][0]["checksums"], before["packages"][0]["checksums"])
        dependencies = {x["relatedSpdxElement"] for x in result["relationships"] if x["spdxElementId"] == root_id}
        self.assertEqual(dependencies, {x["SPDXID"] for x in result["packages"][1:]})

    def test_vendored_source_declares_record_version_and_archive_hash(self):
        result = self.generate()
        package = next(x for x in result["packages"] if x["name"] == "SQLite")
        self.assertEqual(package["versionInfo"], "3.0.0")
        self.assertEqual(package["downloadLocation"], "https://example.test/sqlite.zip")
        self.assertEqual(package["checksums"], [{"algorithm": "SHA256", "checksumValue": "b" * 64}])
        self.assertEqual(package["licenseDeclared"], "blessing")

    def test_onnxruntime_declares_the_pinned_archive(self):
        cmake = self.onnxruntime_cmake.read_text(encoding="utf-8")
        version = re.search(r'ONNXRUNTIME_VERSION "([^"]+)"', cmake)[1]
        archive = re.search(r'X64_ZIP_SHA256\s+"([^"]+)"', cmake)[1]
        package = next(x for x in self.generate()["packages"] if x["name"] == "ONNX Runtime")
        self.assertEqual(package["versionInfo"], version)
        self.assertEqual(package["downloadLocation"], "https://github.com/microsoft/onnxruntime/releases/"
                         f"download/v{version}/onnxruntime-win-x64-{version}.zip")
        self.assertEqual(package["checksums"], [{"algorithm": "SHA256", "checksumValue": archive}])
        self.assertEqual(package["licenseDeclared"], "MIT")

    def test_onnxruntime_attribution_names_the_pins(self):
        cmake = (ROOT / "cmake/OnnxRuntime.cmake").read_text(encoding="utf-8")
        version = re.search(r'ONNXRUNTIME_VERSION "([^"]+)"', cmake)[1]
        item = next(x for x in SBOM.inventory(ROOT) if x["source"] == SBOM.ONNXRUNTIME)
        for arch in ("x64", "arm64"):
            self.assertIn(f"/v{version}/onnxruntime-win-{arch}-{version}.zip", item["attribution"])
        for name in ("X64_ZIP", "ARM64_ZIP", "NOTICES"):
            self.assertIn(re.search(name + r'_SHA256\s+"([^"]+)"', cmake)[1], item["attribution"])

    def test_onnxruntime_changed_missing_and_unpinned_are_rejected(self):
        original = self.onnxruntime.read_bytes()
        self.onnxruntime.write_bytes(original + b"changed")
        with self.assertRaisesRegex(ValueError, "onnxruntime.dll differs from its pin"):
            self.generate()
        self.onnxruntime.unlink()
        with self.assertRaises(FileNotFoundError):
            self.generate()
        self.onnxruntime.write_bytes(original)
        cmake = self.onnxruntime_cmake.read_text(encoding="utf-8")
        self.onnxruntime_cmake.write_text(re.sub(r'(X64_ZIP_SHA256\s+")[^"]+', r"\g<1>" + "0" * 64, cmake),
                                          encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "attribution differs from its pin"):
            self.generate()
        self.onnxruntime_cmake.write_text(cmake.replace("ONNXRUNTIME_X64_ZIP_SHA256", "ONNXRUNTIME_X64_ZIP"),
                                          encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "Missing ONNX Runtime pin"):
            self.generate()

    def test_vendored_change_unrecorded_file_and_missing_attribution_are_rejected(self):
        source = self.vendored / "sqlite3.c"
        original = source.read_bytes()
        source.write_bytes(original + b"\n")
        with self.assertRaisesRegex(ValueError, "differs from its record"):
            self.generate()
        source.write_bytes(original)
        (self.vendored / "shell.c").write_bytes(b"unrecorded")
        with self.assertRaisesRegex(ValueError, "files and their record differ"):
            self.generate()
        (self.vendored / "shell.c").unlink()
        for key, value in (("version", "latest"), ("archive", {"url": "http://example.test/a.zip", "sha256": "b" * 64})):
            with self.subTest(key=key):
                saved = self.vendored_record[key]
                self.vendored_record[key] = value
                self.write_vendored_record()
                with self.assertRaises(ValueError):
                    self.generate()
                self.vendored_record[key] = saved
                self.write_vendored_record()
        # A selector whose directory lost its record is not covered either.
        (self.vendored / SBOM.VENDORED_RECORD).unlink()
        with self.assertRaisesRegex(ValueError, "coverage differs"):
            self.generate()
        self.write_vendored_record()
        path = self.root / "THIRD_PARTY_LICENSES"
        path.write_text(re.sub(r"## 配布物へ同梱する SQLite.*?(?=\n## )", "", path.read_text(encoding="utf-8"),
                               flags=re.S), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "coverage differs"):
            self.generate()

    def test_repository_sqlite_matches_its_record(self):
        version, url, checksums = SBOM.vendored(ROOT, "third_party/sqlite")
        self.assertTrue(url.startswith("https://www.sqlite.org/"))
        self.assertEqual(len(checksums), 1)
        header = (ROOT / "third_party/sqlite/sqlite3.h").read_text(encoding="utf-8")
        self.assertRegex(header, r'(?m)^#define SQLITE_VERSION\s+"' + re.escape(version) + '"$')

    def test_cache_pin_mismatch_is_rejected(self):
        self.cache.write_text("", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "cache differs"):
            self.generate()

    def test_checkout_mismatch_and_dirty_source_are_rejected(self):
        for response in ("0" * 40, " M include/test.h"):
            with self.subTest(response=response), patch.object(SBOM.subprocess, "check_output", return_value=response):
                with self.assertRaisesRegex(ValueError, "source differs"):
                    SBOM.cmake_pin(self.root, self.build, "AZOOKEY_WIL_GIT_TAG")

    def test_local_source_override_is_rejected(self):
        with self.cache.open("a", encoding="utf-8") as stream:
            stream.write(f"AZOOKEY_WIL_SOURCE_DIR:PATH={self.root.as_posix()}\n")
        with self.assertRaisesRegex(ValueError, "local source override"):
            self.generate()

    def test_missing_checkout_and_failed_git_are_actionable(self):
        shutil.rmtree(self.build / "_deps/wil-src")
        with self.assertRaisesRegex(ValueError, "Missing FetchContent checkout"):
            SBOM.cmake_pin(self.root, self.build, "AZOOKEY_WIL_GIT_TAG")
        (self.build / "_deps/wil-src/.git").mkdir(parents=True)
        with patch.object(SBOM.subprocess, "check_output", side_effect=subprocess.CalledProcessError(128, "git")):
            with self.assertRaisesRegex(ValueError, "Cannot inspect FetchContent checkout"):
                SBOM.cmake_pin(self.root, self.build, "AZOOKEY_WIL_GIT_TAG")

    def test_new_cmake_pin_resolves_its_fetchcontent_name(self):
        key, pin = "AZOOKEY_EXAMPLE_GIT_TAG", "a" * 40
        with (self.root / "CMakeLists.txt").open("a", encoding="utf-8") as stream:
            stream.write(f'\nset({key} "{pin}" CACHE STRING "test")\nFetchContent_Declare(example_lib GIT_REPOSITORY https://example.test/lib.git GIT_TAG ${{{key}}})\n')
        with self.cache.open("a", encoding="utf-8") as stream:
            stream.write(f"{key}:STRING={pin}\n")
        (self.build / "_deps/example_lib-src/.git").mkdir(parents=True)
        def git(args, **_):
            self.assertIn("example_lib-src", args[2])
            return "" if "diff" in args else pin
        with patch.object(SBOM.subprocess, "check_output", side_effect=git):
            self.assertEqual(SBOM.cmake_pin(self.root, self.build, key), pin)

    def test_missing_fetchcontent_declaration_is_actionable(self):
        path = self.root / "CMakeLists.txt"
        path.write_text(path.read_text(encoding="utf-8").replace("${AZOOKEY_WIL_GIT_TAG}", "main"), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "one FetchContent declaration"):
            SBOM.cmake_pin(self.root, self.build, "AZOOKEY_WIL_GIT_TAG")

    def test_document_describes_and_relationships_reuse_one_root(self):
        self.document["documentDescribes"] = [self.root_id]
        for relationships in (self.document["relationships"], []):
            self.document["relationships"] = relationships
            result = self.generate()
            self.assertEqual(result["documentDescribes"], [self.root_id])
            self.assertEqual(sum(p["name"].endswith(self.msi.name) for p in result["packages"]), 1)
            self.assertEqual(len(result["packages"]), 17)
            self.assertEqual(sum(r["relationshipType"] == "DESCRIBES" for r in result["relationships"]), len(relationships))
            self.assertTrue(all(r["spdxElementId"] == self.root_id for r in result["relationships"] if r["relationshipType"] == "DEPENDS_ON"))

    def test_ambiguous_root_wrong_artifact_and_bad_version_fail(self):
        for version in ("sha256:abc", "256.0.0", "1.2", "1.02.3"):
            with self.subTest(version=version), self.assertRaises(ValueError):
                SBOM.msi_root(copy.deepcopy(self.document), self.msi, version)
        self.document["documentDescribes"] = ["SPDXRef-other"]
        with self.assertRaisesRegex(ValueError, "one described"):
            self.generate()
        del self.document["documentDescribes"]
        self.document["packages"][0]["name"] = "another.msi"
        with self.assertRaisesRegex(ValueError, "supplied MSI"):
            self.generate()
        self.document["packages"][0]["name"] = self.msi.name
        self.document["packages"][0]["checksums"] = [{"algorithm": "SHA256", "checksumValue": "0" * 64}]
        with self.assertRaisesRegex(ValueError, "checksum differs"):
            self.generate()

    def test_missing_changed_and_duplicate_runtime_are_rejected(self):
        for entries in (self.runtime[:2], [self.runtime[0]] * len(SBOM.RUNTIME_FILES)):
            self.runtime_info.write_text(json.dumps(entries), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "app-local MSVC runtime DLLs"):
                self.generate()
        self.runtime_info.write_text(json.dumps(self.runtime), encoding="utf-8")
        (self.crt_dir / self.runtime[0]["name"]).write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "CRT changed"):
            self.generate()

    def test_runtime_outside_every_runtime_dir_is_rejected(self):
        openmp = next(x["name"] for x in self.runtime if x["name"].startswith("vcomp"))
        self.assertTrue((self.openmp_dir / openmp).is_file())
        with self.assertRaisesRegex(ValueError, "not found in any --runtime-dir"):
            self.generate(runtime_dirs=[self.crt_dir])

    def test_missing_version_is_rejected(self):
        self.runtime[0]["version"] = ""
        self.runtime_info.write_text(json.dumps(self.runtime), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "numeric CRT"):
            self.generate()

    def test_unknown_nuget_dependency_is_rejected(self):
        path = self.root / "settings-app/packages.lock.json"
        data = SBOM.read_json(path)
        next(iter(data["dependencies"].values()))["Unreviewed.Package"] = {"resolved": "1.0", "contentHash": ""}
        path.write_text(json.dumps(data), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "coverage differ"):
            self.generate()

    def test_missing_attribution_is_rejected(self):
        path = self.root / "THIRD_PARTY_LICENSES"
        text = path.read_text(encoding="utf-8")
        text = re.sub(r'<!-- sbom: .*?"name":"WIL".*? -->', "", text)
        path.write_text(text, encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "one SBOM selector"):
            self.generate()

    def test_removed_section_and_license_drift_are_rejected(self):
        path = self.root / "THIRD_PARTY_LICENSES"
        original = path.read_text(encoding="utf-8")
        path.write_text(re.sub(r"## 配布物へ同梱する WIL.*?(?=\n## )", "", original, flags=re.S), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "coverage differs"):
            self.generate()
        path.write_text(original.replace("- License: MIT License", "- License: Apache-2.0", 1), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "attribution license"):
            self.generate()

    def test_unknown_spdx_version_and_repeated_completion_are_rejected(self):
        self.document = self.generate()
        with self.assertRaisesRegex(ValueError, "Duplicate SBOM"):
            self.generate()
        self.document["spdxVersion"] = "SPDX-3.0"
        with self.assertRaisesRegex(ValueError, "SPDX-2.3"):
            self.generate()

    def test_workflow_completes_before_attestation_and_upload(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        self.assertLess(workflow.index("Complete SBOM with release dependencies"), workflow.index("- name: Attest SBOM"))
        self.assertIn("--input azooKey.syft.spdx.json --output azooKey.spdx.json", workflow)
        self.assertIn("git diff --exit-code -- settings-app/packages.lock.json", workflow)
        self.assertIn("sbom-path: ${{ github.workspace }}\\azooKey.spdx.json", workflow)
        self.assertIn('--version "$env:MSI_VERSION"', workflow)
        self.assertIn("python-version: '3.12'", workflow)

    def test_addon_workflow_completes_before_attestation_and_upload(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        base, addon = workflow.split("\n  vulkan-addon:\n")
        addon, attach = addon.split("\n  attach-vulkan-addon:\n")
        complete = addon.index("Complete Vulkan add-on SBOM with release dependencies")
        self.assertLess(complete, addon.index("- name: Attest build provenance"))
        self.assertLess(complete, addon.index("- name: Attest SBOM"))
        self.assertLess(complete, addon.index("- name: Save Vulkan add-on assets"))
        self.assertIn("--input azooKey-vulkan-addon.syft.spdx.json --output azooKey-vulkan-addon.spdx.json", addon)
        self.assertIn('sbom-path: ${{ github.workspace }}\\azooKey-vulkan-addon.spdx.json', addon)
        self.assertIn('--package vulkan-addon --vulkan-sdk "$env:VULKAN_SDK"', addon)
        self.assertNotIn("--runtime-info", addon)
        self.assertNotIn("--runtime-dir", addon)
        # Base and add-on must use the identical version calculation.
        def version_step(job):
            return job.split("      - name: Resolve MSI version\n", 1)[1].split("      - name:", 1)[0]
        self.assertEqual(version_step(base), version_step(addon))
        self.assertIn("needs.release.result == 'success'", attach)
        windows = (ROOT / ".github/workflows/windows.yml").read_text(encoding="utf-8")
        for key in ("VULKAN_SDK_VERSION", "VULKAN_SDK_SHA256"):
            pin = next(line.strip() for line in addon.splitlines() if line.strip().startswith(key + ":"))
            self.assertIn(pin, windows)

    def make_vulkan_sdk(self):
        sdk = self.root / "VulkanSDK" / "1.4.357.0"
        for relative in ("Include/vulkan/vulkan_core.h", "Include/spirv/unified1/spirv.hpp"):
            (sdk / relative).parent.mkdir(parents=True, exist_ok=True)
            (sdk / relative).write_bytes(relative.encode())
        with self.cache.open("a", encoding="utf-8") as stream:
            stream.write(f"Vulkan_INCLUDE_DIR:PATH={(sdk / 'Include').as_posix()}\n")
        return sdk

    def generate_addon(self, sdk):
        with patch.object(SBOM.subprocess, "check_output", side_effect=self.git):
            return SBOM.complete(self.document, self.root, self.build, None, None, self.msi, "1.2.3",
                                 "vulkan-addon", sdk)

    def test_vulkan_addon_declares_host_sources_and_sdk_headers_only(self):
        sdk = self.make_vulkan_sdk()
        result = self.generate_addon(sdk)
        packages = {x["name"]: x for x in result["packages"][1:]}
        self.assertEqual(set(packages), {"llama.cpp", "WIL", "SQLite", "Vulkan-Headers", "SPIRV-Headers"})
        self.assertEqual(packages["llama.cpp"]["versionInfo"], self.pins["AZOOKEY_LLAMA_CPP_GIT_TAG"])
        self.assertEqual(packages["Vulkan-Headers"]["versionInfo"], "1.4.357.0")
        self.assertEqual(packages["Vulkan-Headers"]["licenseDeclared"], "Apache-2.0 OR MIT")
        self.assertEqual(packages["SPIRV-Headers"]["licenseDeclared"], "MIT")
        self.assertEqual(packages["SPIRV-Headers"]["checksums"][0]["checksumValue"],
                         SBOM.sha256(sdk / "Include/spirv/unified1/spirv.hpp"))
        self.assertNotIn("hasExtractedLicensingInfos", {k for k, v in result.items() if v})
        self.assertIn("Vulkan loader", result["annotations"][0]["comment"])

    def test_base_sbom_excludes_vulkan_addon_attribution(self):
        result = self.generate()
        self.assertFalse({x["name"] for x in result["packages"]} & {"Vulkan-Headers", "SPIRV-Headers"})
        self.assertIn("Vulkan add-on", result["annotations"][0]["comment"])

    def test_vulkan_addon_rejects_another_sdk_and_missing_headers(self):
        sdk = self.make_vulkan_sdk()
        other = self.root / "VulkanSDK" / "1.4.300.0"
        (other / "Include").mkdir(parents=True)
        with self.assertRaisesRegex(ValueError, "did not use the supplied Vulkan SDK"):
            self.generate_addon(other)
        (sdk / "Include/spirv/unified1/spirv.hpp").unlink()
        with self.assertRaisesRegex(ValueError, "header not found"):
            self.generate_addon(sdk)
        with self.assertRaisesRegex(ValueError, "named by its version"):
            self.generate_addon(self.root / "VulkanSDK")

    def test_package_arguments_and_selector_scope_are_enforced(self):
        sdk = self.make_vulkan_sdk()
        with self.assertRaisesRegex(ValueError, "only for, the Vulkan add-on"):
            SBOM.complete(self.document, self.root, self.build, self.runtime_info, self.runtime_dirs,
                          self.msi, "1.2.3", "base", sdk)
        with self.assertRaisesRegex(ValueError, "only for, the base MSI"):
            SBOM.complete(self.document, self.root, self.build, self.runtime_info, self.runtime_dirs,
                          self.msi, "1.2.3", "vulkan-addon", sdk)
        path = self.root / "THIRD_PARTY_LICENSES"
        original = path.read_text(encoding="utf-8")
        path.write_text(original.replace('"packages":["vulkan-addon"]}', '"packages":["base","vulkan-addon"]}', 1),
                        encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "belongs to the Vulkan add-on"):
            SBOM.inventory(self.root)
        path.write_text(original.replace('"packages":["vulkan-addon"]}', '"packages":["cuda-addon"]}', 1),
                        encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "Unknown release package"):
            SBOM.inventory(self.root)
        # The add-on must declare the SDK headers and every pinned source it links.
        without_sdk = re.sub(r"## 配布物へ同梱する Vulkan-Headers.*?(?=\n## 配布物へ同梱する MSVC)", "",
                             original, flags=re.S)
        without_wil = original.replace(
            '"name":"WIL","license":"MIT","packages":["base","vulkan-addon"]}', '"name":"WIL","license":"MIT"}')
        for text in (without_sdk, without_wil):
            path.write_text(text, encoding="utf-8")
            with self.subTest(text=len(text)), self.assertRaisesRegex(ValueError, "Vulkan SDK attribution coverage"):
                SBOM.inventory(self.root, "vulkan-addon")

    def test_cli_rejects_package_argument_mismatch_as_usage_error(self):
        sdk = self.make_vulkan_sdk()
        common = [sys.executable, str(ROOT / "scripts/complete-release-sbom.py"), "--root", str(self.root),
                  "--build-dir", str(self.build), "--msi", str(self.msi), "--input", str(self.msi),
                  "--output", str(self.root / "unused.json"), "--version", "1.2.3"]
        runtime = ["--runtime-info", str(self.runtime_info), "--runtime-dir", str(self.crt_dir)]
        for extra in ([], ["--vulkan-sdk", str(sdk)] + runtime, ["--package", "vulkan-addon"],
                      ["--package", "vulkan-addon", "--vulkan-sdk", str(sdk)] + runtime):
            with self.subTest(extra=extra):
                result = subprocess.run(common + extra, capture_output=True, text=True)
                self.assertEqual(result.returncode, 2, result.stderr)
        self.assertFalse((self.root / "unused.json").exists())

    def test_attribution_does_not_copy_nuget_versions(self):
        text = (ROOT / "THIRD_PARTY_LICENSES").read_text(encoding="utf-8")
        self.assertNotRegex(text, r"`Microsoft\.[^`]+`(?: NuGet package)? \d+\.\d+")

    def test_cli_with_real_git_checkouts_and_rejected_write(self):
        # Exercise Git, argument quoting, UTF-8 JSON, and the file-output boundary.
        cmake = self.root / "CMakeLists.txt"
        text = cmake.read_text(encoding="utf-8")
        for key, dependency in (("AZOOKEY_LLAMA_CPP_GIT_TAG", "llama_cpp"), ("AZOOKEY_WIL_GIT_TAG", "wil")):
            directory = self.build / "_deps" / (dependency + "-src")
            directory.mkdir(parents=True, exist_ok=True)
            def git(*args):
                return subprocess.check_output(["git", "-C", str(directory), *args], text=True, stderr=subprocess.STDOUT).strip()
            git("init")
            git("config", "core.autocrlf", "true")
            (directory / "CMakeLists.txt").write_text("# Test source\n", encoding="utf-8")
            git("add", "CMakeLists.txt")
            git("-c", "user.name=SBOM Test", "-c", "user.email=sbom@example.test", "-c", "commit.gpgsign=false", "commit", "-m", "fixture")
            pin = git("rev-parse", "HEAD")
            # A CRLF checkout of a normalized LF blob must not look dirty.
            (directory / "CMakeLists.txt").write_bytes(b"# Test source\r\n")
            text = text.replace(self.pins[key], pin)
            self.pins[key] = pin
        cmake.write_text(text, encoding="utf-8")
        self.cache.write_text("".join(f"{k}:STRING={v}\n" for k, v in self.pins.items()), encoding="utf-8")
        source = self.root / "syft.json"
        source.write_text(json.dumps(self.document), encoding="utf-8")
        output = self.root / "output.json"
        args = [sys.executable, str(ROOT / "scripts/complete-release-sbom.py"), "--root", str(self.root),
                "--build-dir", str(self.build), "--runtime-info", str(self.runtime_info),
                "--runtime-dir", str(self.crt_dir), "--runtime-dir", str(self.openmp_dir),
                "--msi", str(self.msi), "--input", str(source), "--output", str(output), "--version", "1.2.3"]
        good = subprocess.run(args, capture_output=True, text=True)
        self.assertEqual(good.returncode, 0, good.stderr)
        before = output.read_bytes()
        self.assertIn("WIL", {p["name"] for p in SBOM.read_json(output)["packages"]})
        (self.crt_dir / self.runtime[0]["name"]).write_bytes(b"changed")
        bad = subprocess.run(args, capture_output=True, text=True)
        self.assertNotEqual(bad.returncode, 0)
        self.assertEqual(output.read_bytes(), before)
        tracked = self.build / "_deps/wil-src/CMakeLists.txt"
        tracked.write_bytes(b"# Actual source change\r\n")
        with self.assertRaisesRegex(ValueError, "source differs"):
            SBOM.cmake_pin(self.root, self.build, "AZOOKEY_WIL_GIT_TAG")
        subprocess.check_call(["git", "-C", str(tracked.parent), "add", "CMakeLists.txt"])
        with self.assertRaisesRegex(ValueError, "source differs"):
            SBOM.cmake_pin(self.root, self.build, "AZOOKEY_WIL_GIT_TAG")


if __name__ == "__main__":
    unittest.main()
