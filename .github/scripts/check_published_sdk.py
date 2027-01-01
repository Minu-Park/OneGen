"""Independently build and test OneGen against the pinned public Plugin SDK release."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import shutil
import stat
import sys
import urllib.error
import urllib.request
import zipfile

from check_core import EXPECTED_COMMON_TESTS, EXPECTED_WINDOWS_EXTRA_TESTS, ROOT, check_results, read_cmake_cache, run

# Upgrade only by a reviewed source change, never by resolving "latest".
SDK_VERSION = "1.0.0"
SDK_TAG = f"v{SDK_VERSION}-sdk"
REPOSITORY = "Minu-Park/Basler-Playground"
RELEASE_API = f"https://api.github.com/repos/{REPOSITORY}/releases/tags/{SDK_TAG}"
MANIFEST_NAME = "sdk-artifacts.json"
ARCHIVE_NAME = f"PlaygroundPluginSDK-v{SDK_VERSION}.zip"
SDK_METADATA = "share/PlaygroundPluginSDK/sdk-build.json"
SDK_CONTENT = "share/PlaygroundPluginSDK/sdk-content.json"
SDK_DIR = "lib/cmake/PlaygroundPluginSDK"
EXPECTED_PLUGIN_TESTS = {
    "onegen_graphics_frame_adapter_test", "onegen_canonical_source_views",
    "test_plugin_capture_ChunkImageDescriptor", "test_plugin_capture_ChunkImageDeclared",
    "test_plugin_capture_ChunkImageRangeShort", "test_plugin_capture_ChunkNoImage",
    "test_plugin_devices", "test_plugin_devices_gev",
}


def asset_url(name: str) -> str:
    return f"https://github.com/{REPOSITORY}/releases/download/{SDK_TAG}/{name}"


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def valid_hex(value: object, size: int) -> bool:
    return isinstance(value, str) and re.fullmatch(rf"[0-9a-f]{{{size}}}", value) is not None


def read_json(path: Path) -> dict:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError(f"Expected a JSON object: {path.name}")
    return data


def validate_release(release: dict) -> None:
    if (release.get("tag_name") != SDK_TAG or release.get("draft") is not False
            or release.get("prerelease") is not False):
        raise ValueError(f"{SDK_TAG} must be a stable published release, not a draft or prerelease")
    assets = release.get("assets", [])
    if sorted(asset.get("name", "") for asset in assets) != sorted([MANIFEST_NAME, ARCHIVE_NAME]):
        raise ValueError("Unexpected SDK release asset roster")
    for asset in assets:
        if asset.get("state") != "uploaded" or asset.get("browser_download_url") != asset_url(asset["name"]):
            raise ValueError("Unexpected SDK release asset URL or state")


def validate_manifest(document: dict) -> dict:
    expected = {"schemaVersion": 1, "sdkVersion": SDK_VERSION, "tag": SDK_TAG,
                "fileName": ARCHIVE_NAME, "url": asset_url(ARCHIVE_NAME)}
    if any(document.get(key) != value for key, value in expected.items()):
        raise ValueError("SDK manifest does not match the pinned release/version/archive URL")
    if not valid_hex(document.get("playgroundCommit"), 40):
        raise ValueError("SDK manifest must identify an exact Playground commit")
    if not all(valid_hex(document.get(key), 64) for key in ("sha256", "contentSha256")):
        raise ValueError("SDK manifest must contain archive and content SHA-256")
    if not isinstance(document.get("graphicsEngineVersion"), str) or not document["graphicsEngineVersion"].strip():
        raise ValueError("SDK manifest missing GraphicsEngine version")
    return document


def anonymous_get(url: str):
    # No private repo, GitHub credential, or draft-release download fallback.
    return urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "OneGen-SDK-consumer"}), timeout=60)


def download_expected(directory: Path) -> None:
    try:
        with anonymous_get(RELEASE_API) as stream:
            validate_release(json.load(stream))
    except urllib.error.HTTPError as exc:
        if exc.code == 404:
            raise ValueError(f"{SDK_TAG} is not publicly available; wait for release approval") from exc
        raise
    for name in (MANIFEST_NAME, ARCHIVE_NAME):
        with anonymous_get(asset_url(name)) as source, (directory / name).open("xb") as destination:
            shutil.copyfileobj(source, destination)
        if name == MANIFEST_NAME:
            validate_manifest(read_json(directory / name))


def extract_verified(directory: Path, prefix: Path) -> dict:
    document = validate_manifest(read_json(directory / MANIFEST_NAME))
    archive = directory / ARCHIVE_NAME
    if digest(archive) != document["sha256"]:
        raise ValueError("SDK archive SHA-256 mismatch")
    prefix.mkdir()  # fresh destination; do not combine SDKs
    with zipfile.ZipFile(archive) as stream:
        members = stream.infolist()
        names = [member.filename for member in members]
        if len(names) != len(set(names)):
            raise ValueError("SDK archive contains duplicate member names")
        for member in members:
            name = member.filename
            if (PurePosixPath(name).is_absolute() or any(part in ("", ".", "..") for part in name.split("/"))
                    or "\\" in name or ":" in name or stat.S_ISLNK(member.external_attr >> 16) or member.is_dir()):
                raise ValueError(f"Invalid SDK archive member: {name}")
        stream.extractall(prefix)
    identity = read_json(prefix / SDK_METADATA)
    expected = {"schema": 1, "configuration": "Release", "sourceClean": True,
                "sdkVersion": SDK_VERSION, "graphicsEngineVersion": document["graphicsEngineVersion"],
                "contentSha256": document["contentSha256"]}
    if any(identity.get(key) != value for key, value in expected.items()):
        raise ValueError("Extracted SDK identity differs from manifest or clean Release requirements")
    revisions = identity.get("sourceRevisions", {})
    if (not isinstance(revisions, dict) or revisions.get("Playground") != document["playgroundCommit"]
            or not valid_hex(revisions.get("modules/GraphicsEngine"), 40)):
        raise ValueError("Extracted SDK source revisions differ from manifest")
    index_path = prefix / SDK_CONTENT
    if digest(index_path) != document["contentSha256"]:
        raise ValueError("SDK content index SHA-256 mismatch")
    actual = {name: digest(prefix / name) for name in names if name not in (SDK_METADATA, SDK_CONTENT)}
    if actual != read_json(index_path):
        raise ValueError("SDK archive contents differ from its content index")
    for package in ("PlaygroundPluginSDK", "GraphicsEngine"):
        if not (prefix / f"lib/cmake/{package}/{package}Config.cmake").is_file():
            raise ValueError(f"SDK missing CMake package: {package}")
    print(f"Verified SDK {SDK_TAG}: archive={document['sha256']} content={document['contentSha256']} source={document['playgroundCommit']}", flush=True)
    return identity


def verify_package(package: Path, identity: dict) -> None:
    manifest = read_json(package / "plugin.json")
    if (manifest.get("schemaVersion") != 3 or manifest.get("id") != "onegen"
            or manifest.get("sdkCoreVersion") != SDK_VERSION or manifest.get("minimumCoreVersion") != SDK_VERSION):
        raise ValueError("Staged OneGen manifest does not derive both Core versions from the pinned SDK")
    if read_json(package / "sdk-build.json") != identity:
        raise ValueError("Staged package SDK build identity differs from verified SDK")
    os_key = {"Windows": "windows", "Darwin": "macos", "Linux": "linux"}[platform.system()]
    module = manifest.get("runtime", {}).get("module", {}).get(os_key)
    if not isinstance(module, str) or not (package / module).is_file():
        raise ValueError("Staged package missing its declared native module")
    if not (package / "icon.png").is_file():
        raise ValueError("Staged package missing icon")
    # The plugin CMake already requires these files in the EMVA input. Check
    # they actually reached the package; this does not authorize redistribution.
    for name in ("License_ReadMe.txt", "GenICam_License.pdf", "MIT_License.txt", "expat-COPYING.txt",
                 "genx-LICENSE.txt", "miniz_LICENSE.txt", "xxhash_License.txt"):
        if not (package / "runtime" / name).is_file():
            raise ValueError(f"Staged package missing GenICam runtime license: {name}")
    for path in package.rglob("*"):
        if re.match(r"^(?:lib)?Qt6?.*\.(?:dll|so(?:\..*)?|dylib|framework)$", path.name, re.IGNORECASE):
            raise ValueError(f"Staged package contains private Qt runtime: {path.name}")
    print(f"Verified staged package {package}: minimum Core {SDK_VERSION}", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build" / "published-sdk")
    parser.add_argument("--qt-prefix", default=os.environ.get("CMAKE_PREFIX_PATH", ""))
    parser.add_argument("--local-release-dir", type=Path, help="Offline candidate evidence only; not a public-release run")
    args = parser.parse_args()
    if args.local_release_dir and os.environ.get("GITHUB_ACTIONS") == "true":
        raise ValueError("Hosted published SDK validation must download the actual public release")
    if not args.qt_prefix:
        raise ValueError("A Qt kit is required for the complete OneGen owner test suite (--qt-prefix)")
    root = args.build_dir.resolve()
    root.mkdir(parents=True)  # prevent old SDK/plugin output masquerading as this run
    directory = root / "download"
    directory.mkdir()
    if args.local_release_dir:
        print("LOCAL CANDIDATE ONLY (not a published SDK validation)", flush=True)
        for name in (MANIFEST_NAME, ARCHIVE_NAME):
            shutil.copyfile(args.local_release_dir / name, directory / name)
    else:
        download_expected(directory)
    prefix = root / "sdk"
    identity = extract_verified(directory, prefix)
    build = root / "plugin"
    run(["cmake", "-S", str(ROOT), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
         "-DONEGEN_BUILD_TESTS=ON", "-DONEGEN_BUILD_PLAYGROUND_ADAPTER=ON", "-DONEGEN_BUILD_PLAYGROUND_PLUGIN=ON",
         f"-DPlaygroundPluginSDK_DIR={prefix / SDK_DIR}", f"-DCMAKE_PREFIX_PATH={prefix};{args.qt_prefix}",
         f"-DGraphicsEngine_DIR={prefix / 'lib/cmake/GraphicsEngine'}"])
    cache = read_cmake_cache(build)
    for key, expected in {"CMAKE_BUILD_TYPE": "Release", "ONEGEN_BUILD_TESTS": "ON", "ONEGEN_BUILD_PLAYGROUND_ADAPTER": "ON",
                          "ONEGEN_BUILD_PLAYGROUND_PLUGIN": "ON", "PlaygroundPluginSDK_DIR": str(prefix / SDK_DIR),
                          "GraphicsEngine_DIR": str(prefix / "lib/cmake/GraphicsEngine")}.items():
        actual = cache.get(key)
        if key.endswith("_DIR"):
            if actual and Path(actual).resolve() == Path(expected).resolve():
                continue
        elif actual == expected:
            continue
        raise ValueError(f"Unexpected CMake cache entry: {key}={actual!r}, expected {expected!r}")
    run(["cmake", "--build", str(build), "--parallel"])
    report = build / "ctest-junit.xml"
    run(["ctest", "--test-dir", str(build), "--no-tests=error", "--output-on-failure", "--output-junit", str(report)],
        env={**os.environ, "QT_QPA_PLATFORM": "offscreen"}, log_path=build / "ctest.log")
    expected_tests = EXPECTED_COMMON_TESTS | EXPECTED_PLUGIN_TESTS
    if platform.system() == "Windows":
        expected_tests |= EXPECTED_WINDOWS_EXTRA_TESTS
    check_results(report, expected_tests)
    verify_package(build / "packages/Release/plugins/onegen/current", identity)
    print(f"Verified {len(expected_tests)} OneGen tests against {'local candidate' if args.local_release_dir else SDK_TAG}.", flush=True)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, zipfile.BadZipFile) as exc:
        sys.exit(str(exc))
