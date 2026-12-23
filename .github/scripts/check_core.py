"""Build and test OneGen in Release.

By default this builds the standalone core without the Playground adapter or plugin and needs no
Plugin SDK. With --plugin it also builds the adapter, the plugin and its package, with nothing but
the Plugin SDK that fetch_sdk.py extracted and Qt.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import platform
import subprocess
import sys
import xml.etree.ElementTree as ET

from check_package import check_package
from fetch_sdk import DEFAULT_SDK_DIR, read_pin

ROOT = Path(__file__).resolve().parents[2]

EXPECTED_COMMON_TESTS = {
    "test_gentl_init",
    "test_open_query",
    "test_node",
    "test_pinned_acquisition",
    "test_pixel_layout",
    "test_module_guard",
    "test_xml_http",
    "test_direct_lease_sink",
    "test_producer",
    "test_acquisition_stop",
    "test_logging",
}
EXPECTED_WINDOWS_EXTRA_TESTS = {
    "test_concurrent_producers",
}
EXPECTED_PLUGIN_EXTRA_TESTS = {
    "onegen_graphics_frame_adapter_test",
    "test_plugin_devices",
    "test_plugin_devices_gev",
}


def run(command: list[str], *, cwd: Path = ROOT, env: dict[str, str] | None = None,
        log_path: Path | None = None) -> None:
    print("+", *command, flush=True)
    if log_path is None:
        subprocess.run(command, cwd=cwd, env=env, check=True)
        return
    log_path.parent.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(
        command,
        cwd=cwd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    output = result.stdout or b""
    log_path.write_bytes(output)
    sys.stdout.buffer.write(output)
    sys.stdout.flush()
    if result.returncode != 0:
        raise SystemExit(result.returncode)


def read_cmake_cache(build_dir: Path) -> dict[str, str]:
    cache: dict[str, str] = {}
    for line in (build_dir / "CMakeCache.txt").read_text(encoding="utf-8").splitlines():
        if line and not line.startswith(("#", "//")) and "=" in line:
            key, value = line.split("=", 1)
            cache[key.split(":", 1)[0]] = value
    return cache


def check_configuration(cache: dict[str, str], required: dict[str, str]) -> None:
    for key, expected in required.items():
        actual = cache.get(key)
        if actual != expected:
            raise SystemExit(
                f"Unexpected CMake cache entry: {key}={actual!r}, expected {expected!r}"
            )


def check_results(report: Path, expected_tests: set[str]) -> None:
    cases = list(ET.parse(report).iter("testcase"))
    names = {case.get("name") for case in cases}
    if names != expected_tests:
        raise SystemExit(
            "Test roster mismatch: "
            f"missing={sorted(expected_tests - names)} extra={sorted(names - expected_tests)}"
        )
    if len(cases) != len(names) or None in names:
        raise SystemExit("Test results contain duplicate or unnamed test cases")
    for case in cases:
        if any(case.find(tag) is not None for tag in ("skipped", "failure", "error")):
            raise SystemExit(f"Test did not pass: {case.get('name')}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plugin", action="store_true", help="also build the Playground adapter and plugin")
    parser.add_argument("--sdk", type=Path, default=DEFAULT_SDK_DIR, help="extracted Plugin SDK for --plugin")
    parser.add_argument("--build-dir", type=Path, help="default: build/core or build/plugin")
    parser.add_argument("--qt-prefix", default=os.environ.get("CMAKE_PREFIX_PATH", ""))
    args = parser.parse_args()

    name = "plugin" if args.plugin else "core"
    build_dir = (args.build_dir or ROOT / "build" / name).resolve()
    playground = "ON" if args.plugin else "OFF"
    settings = {
        "CMAKE_BUILD_TYPE": "Release",
        "ONEGEN_BUILD_TESTS": "ON",
        "ONEGEN_BUILD_PLAYGROUND_ADAPTER": playground,
        "ONEGEN_BUILD_PLAYGROUND_PLUGIN": playground,
    }
    if args.plugin:
        settings["PlaygroundPluginSDK_DIR"] = (args.sdk.resolve() / "lib/cmake/PlaygroundPluginSDK").as_posix()
    configure = ["cmake", "-S", str(ROOT), "-B", str(build_dir), "-G", "Ninja"]
    configure += [f"-D{key}={value}" for key, value in settings.items()]
    if args.qt_prefix:
        configure.append(f"-DCMAKE_PREFIX_PATH={args.qt_prefix}")

    run(configure)
    # find_package() replaces PlaygroundPluginSDK_DIR when that folder has no SDK.
    cache = read_cmake_cache(build_dir)
    check_configuration(cache, settings)
    run(["cmake", "--build", str(build_dir), "--parallel"])

    report = build_dir / "ctest-junit.xml"
    log = build_dir / "ctest.log"
    test_env = dict(os.environ)
    test_env["QT_QPA_PLATFORM"] = "offscreen"
    if platform.system() == "Windows" and args.qt_prefix:
        test_env["PATH"] = str(Path(args.qt_prefix) / "bin") + os.pathsep + test_env["PATH"]
    run(
        [
            "ctest",
            "--test-dir",
            str(build_dir),
            "--no-tests=error",
            "--output-on-failure",
            "--output-junit",
            str(report),
        ],
        env=test_env,
        log_path=log,
    )

    expected = set(EXPECTED_COMMON_TESTS)
    if platform.system() == "Windows":
        expected |= EXPECTED_WINDOWS_EXTRA_TESTS
    if args.plugin:
        expected |= EXPECTED_PLUGIN_EXTRA_TESTS
    check_results(report, expected)
    print(f"Verified {len(expected)} OneGen {name} tests passed.", flush=True)

    if args.plugin:
        check_package(build_dir / "packages/Release/plugins/onegen/current",
                      version=cache["CMAKE_PROJECT_VERSION"], sdk_version=read_pin()["version"])


if __name__ == "__main__":
    main()
