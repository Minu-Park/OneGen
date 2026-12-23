"""Check the staged Playground plugin package of OneGen."""

from __future__ import annotations

import json
from pathlib import Path
import platform
import re
import subprocess

# System -> key in the manifest, plugin library, pattern of a GenICam library.
SYSTEMS = {
    "Windows": ("windows", "OneGenPlugin.dll", r"{}_MD_VC\d+_v\d+_\d+\.dll"),
    "Darwin": ("macos", "OneGenPlugin.so", r"lib{}_clang\d+_v\d+_\d+\.dylib"),
    "Linux": ("linux", "OneGenPlugin.so", r"lib{}_gcc\d+_v\d+_\d+\.so"),
}
GENICAM_LIBRARIES = ("GCBase", "GenApi", "Log", "MathParser", "NodeMapData", "XmlParser")
# The GenICam license, its notice, and the licenses of the third-party code that the notice lists
# for these libraries.
GENICAM_LICENSES = (
    "License_ReadMe.txt",
    "GenICam_License.pdf",
    "MIT_License.txt",
    "expat-COPYING.txt",
    "genx-LICENSE.txt",
    "miniz_LICENSE.txt",
    "xxhash_License.txt",
)


def require(condition: object, message: str) -> None:
    if not condition:
        raise SystemExit(f"Plugin package check failed: {message}")


def library_paths(library: Path) -> tuple[list[str], list[str]]:
    """Return the runtime search paths and the needed libraries of a macOS or Linux library."""
    if platform.system() == "Darwin":
        output = subprocess.check_output(["otool", "-l", str(library)], text=True)
        rpaths = re.findall(r"cmd LC_RPATH\n.*\n\s+path (.+) \(offset", output)
        needed = re.findall(r"cmd LC_LOAD(?:_WEAK)?_DYLIB\n.*\n\s+name (.+) \(offset", output)
    else:
        output = subprocess.check_output(["readelf", "-dW", str(library)], text=True)
        entries = re.findall(r"\((?:RPATH|RUNPATH)\).*\[(.*)\]", output)
        rpaths = [path for entry in entries for path in entry.split(":")]
        needed = re.findall(r"\(NEEDED\).*\[(.*)\]", output)
    return rpaths, needed


def check_library_paths(library: Path) -> None:
    """A package can be moved, so its libraries may only name places inside it or of the system."""
    rpaths, needed = library_paths(library)
    require(needed, f"no needed libraries found in {library.name}")
    for path in rpaths:
        inside = re.match(r"(@loader_path|\$ORIGIN|\$\{ORIGIN\})(/|$)", path)
        require(inside and ".." not in path.split("/"), f"{library.name} has the external rpath {path!r}")
    for name in needed:
        require("/" not in name or name.startswith(("@rpath/", "@loader_path/", "/usr/lib/", "/System/")),
                f"{library.name} needs {name} by its path")


def check_package(package: Path, version: str, sdk_version: str) -> None:
    system = platform.system()
    platform_key, plugin, genicam_pattern = SYSTEMS[system]
    require((package / "plugin.json").is_file(), f"no plugin.json in {package}")
    paths = list(package.rglob("*"))
    for path in paths:
        name = path.relative_to(package).as_posix()
        require(not path.is_symlink(), f"{name} is a symbolic link")
        require(not re.match(r"(lib)?qt", path.name, re.IGNORECASE), f"{name} belongs to Qt")

    manifest = json.loads((package / "plugin.json").read_text(encoding="utf-8"))
    expected = {
        "id": "onegen",
        "version": version,
        "sdkCoreVersion": sdk_version,
        "minimumCoreVersion": sdk_version,
        "icon": "icon.png",
    }
    for key, value in expected.items():
        require(manifest.get(key) == value, f"{key} is {manifest.get(key)!r}, expected {value!r}")
    runtime = manifest.get("runtime", {})
    require(runtime.get("module") == {platform_key: plugin}, f"module is {runtime.get('module')!r}")
    require(runtime.get("libraryDirectories") == ["runtime"],
            f"libraryDirectories is {runtime.get('libraryDirectories')!r}")

    require((package / plugin).is_file(), f"no {plugin}")
    icon = package / "icon.png"
    require(icon.is_file() and icon.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"), "icon.png is no PNG image")
    names = [path.name for path in (package / "runtime").glob("*")]
    for library in GENICAM_LIBRARIES:
        found = [name for name in names if re.fullmatch(genicam_pattern.format(library), name)]
        require(len(found) == 1, f"expected one GenICam library {library} in runtime, found {found}")
    for license_file in GENICAM_LICENSES:
        require(license_file in names, f"no {license_file} in runtime, which the GenICam license requires")

    # Windows libraries hold no search paths.
    if system != "Windows":
        for path in paths:
            if path.suffix in (".so", ".dylib"):
                check_library_paths(path)
    print(f"Verified the plugin package {package}", flush=True)
