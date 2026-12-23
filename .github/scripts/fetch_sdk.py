"""Download the pinned Playground Plugin SDK, verify it and extract it into a new folder.

The version, address and SHA-256 come from .github/plugin-sdk.json.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import stat
import tempfile
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[2]
PIN = ROOT / ".github" / "plugin-sdk.json"
DEFAULT_SDK_DIR = ROOT / "build" / "plugin-sdk"
PACKAGE_CONFIG = "lib/cmake/PlaygroundPluginSDK/PlaygroundPluginSDKConfig.cmake"


def read_pin() -> dict[str, str]:
    return json.loads(PIN.read_text(encoding="utf-8"))


def download(url: str, target: Path) -> None:
    if not url.startswith("https://"):
        raise SystemExit(f"The SDK address must use https: {url}")
    print(f"Downloading {url}", flush=True)
    with urllib.request.urlopen(url, timeout=60) as source, target.open("wb") as output:
        shutil.copyfileobj(source, output)


def verify(archive: Path, expected: str) -> None:
    actual = hashlib.sha256(archive.read_bytes()).hexdigest()
    if actual != expected:
        raise SystemExit(f"SHA-256 mismatch of {archive.name}: expected {expected}, got {actual}")


def check_member(member: zipfile.ZipInfo) -> None:
    """Refuse everything except plain files and folders below the extraction folder."""
    # orig_filename still has the backslashes that ZipInfo replaces on Windows.
    name = member.orig_filename
    parts = name.removesuffix("/").split("/")
    kind = stat.S_IFMT(member.external_attr >> 16)
    if (any(part in ("", ".", "..") for part in parts)
            or any(character in name for character in "\\:\0")
            or kind not in (0, stat.S_IFREG, stat.S_IFDIR)):
        raise SystemExit(f"Unsafe path in the SDK archive: {name!r}")


def extract(archive: Path, output: Path) -> None:
    if output.exists():
        raise SystemExit(f"{output} already exists; remove it to extract the SDK again")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as temporary:
        content = Path(temporary) / "sdk"
        with zipfile.ZipFile(archive) as stream:
            for member in stream.infolist():
                check_member(member)
            stream.extractall(content)
        if not (content / PACKAGE_CONFIG).is_file():
            raise SystemExit(f"{archive.name} has no {PACKAGE_CONFIG}")
        content.rename(output)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=DEFAULT_SDK_DIR, help="folder to create")
    parser.add_argument("--archive", type=Path, help="use this local archive instead of the download")
    parser.add_argument("--sha256", help="expected SHA-256 of --archive instead of the pinned one")
    args = parser.parse_args()
    if args.sha256 and not args.archive:
        parser.error("--sha256 needs --archive")

    pin = read_pin()
    expected = args.sha256 or pin["sha256"]
    if not re.fullmatch(r"[0-9a-f]{64}", expected):
        raise SystemExit(f"Not a SHA-256: {expected!r}; set sha256 in {PIN}")

    output = args.output.resolve()
    with tempfile.TemporaryDirectory() as temporary:
        archive = args.archive
        if archive is None:
            archive = Path(temporary) / pin["url"].rsplit("/", 1)[-1]
            download(pin["url"], archive)
        verify(archive, expected)
        extract(archive, output)
    print(f"Plugin SDK is ready in {output}", flush=True)


if __name__ == "__main__":
    main()
