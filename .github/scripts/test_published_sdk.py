"""Manifest, exact release and extracted-package checks without network or SDK downloads."""
import hashlib
import json
from pathlib import Path
import platform
import tempfile
import unittest
import zipfile

import check_published_sdk as sdk


def digest(data):
    return hashlib.sha256(data).hexdigest()


def data(value):
    return json.dumps(value).encode()


class PublishedSdkTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.identity = {"schema": 1, "configuration": "Release", "sourceClean": True,
                         "sdkVersion": sdk.SDK_VERSION, "graphicsEngineVersion": "1.0.0",
                         "sourceRevisions": {"Playground": "a" * 40, "modules/GraphicsEngine": "b" * 40}}
        self.members = {f"lib/cmake/{name}/{name}Config.cmake": b"# fixture" for name in ("PlaygroundPluginSDK", "GraphicsEngine")}
        self.members[sdk.SDK_CONTENT] = data({name: digest(content) for name, content in self.members.items()})
        self.identity["contentSha256"] = digest(self.members[sdk.SDK_CONTENT])
        self.members[sdk.SDK_METADATA] = data(self.identity)
        self.manifest = {"schemaVersion": 1, "sdkVersion": sdk.SDK_VERSION, "tag": sdk.SDK_TAG,
                         "playgroundCommit": "a" * 40, "fileName": sdk.ARCHIVE_NAME,
                         "url": sdk.asset_url(sdk.ARCHIVE_NAME), "graphicsEngineVersion": "1.0.0",
                         "contentSha256": self.identity["contentSha256"]}
        self.write_archive()

    def tearDown(self):
        self.temp.cleanup()

    def write_archive(self):
        archive = self.root / sdk.ARCHIVE_NAME
        with zipfile.ZipFile(archive, "w") as stream:
            for name, content in self.members.items():
                stream.writestr(name, content)
        self.manifest["sha256"] = sdk.digest(archive)
        (self.root / sdk.MANIFEST_NAME).write_bytes(data(self.manifest))

    def test_exact_stable_release_only(self):
        release = {"tag_name": sdk.SDK_TAG, "draft": False, "prerelease": False,
                   "assets": [{"name": name, "state": "uploaded", "browser_download_url": sdk.asset_url(name)}
                              for name in (sdk.MANIFEST_NAME, sdk.ARCHIVE_NAME)]}
        sdk.validate_release(release)
        for change in ({"draft": True}, {"prerelease": True}, {"tag_name": "v1.1.0-sdk"}, {"assets": []}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                sdk.validate_release({**release, **change})

    def test_manifest_requires_exact_tag_and_archive_url(self):
        sdk.validate_manifest(self.manifest)
        for key, value in (("tag", "v1.1.0-sdk"), ("sdkVersion", "1.1.0"),
                           ("fileName", "other.zip"), ("url", "https://example.com/other.zip"), ("sha256", "")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                sdk.validate_manifest({**self.manifest, key: value})

    def test_extract_verified_candidate(self):
        extracted = self.root / "sdk"
        self.assertEqual(sdk.extract_verified(self.root, extracted), self.identity)
        with self.assertRaises(FileExistsError):
            sdk.extract_verified(self.root, extracted)

    def test_transport_hash_mismatch_does_not_extract(self):
        self.manifest["sha256"] = "0" * 64
        (self.root / sdk.MANIFEST_NAME).write_bytes(data(self.manifest))
        destination = self.root / "sdk"
        with self.assertRaisesRegex(ValueError, "archive SHA-256"):
            sdk.extract_verified(self.root, destination)
        self.assertFalse(destination.exists())

    def test_payload_index_mismatch_refuses(self):
        self.members["lib/cmake/GraphicsEngine/GraphicsEngineConfig.cmake"] = b"different bytes"
        self.write_archive()
        with self.assertRaisesRegex(ValueError, "content index"):
            sdk.extract_verified(self.root, self.root / "sdk")

    def test_clean_release_identity_required(self):
        self.members[sdk.SDK_METADATA] = data({**self.identity, "sourceClean": False})
        self.write_archive()
        with self.assertRaisesRegex(ValueError, "clean Release"):
            sdk.extract_verified(self.root, self.root / "sdk")

    def test_staged_minimum_core_and_identity(self):
        package = self.root / "package"
        package.mkdir()
        os_key = {"Windows": "windows", "Darwin": "macos", "Linux": "linux"}[platform.system()]
        manifest = {"schemaVersion": 3, "id": "onegen", "sdkCoreVersion": sdk.SDK_VERSION,
                    "minimumCoreVersion": sdk.SDK_VERSION, "runtime": {"module": {os_key: "module"}}}
        for name in ("module", "icon.png"):
            (package / name).touch()
        (package / "runtime").mkdir()
        for name in ("License_ReadMe.txt", "GenICam_License.pdf", "MIT_License.txt", "expat-COPYING.txt",
                     "genx-LICENSE.txt", "miniz_LICENSE.txt", "xxhash_License.txt"):
            (package / "runtime" / name).touch()
        (package / "sdk-build.json").write_bytes(data(self.identity))
        (package / "plugin.json").write_bytes(data(manifest))
        sdk.verify_package(package, self.identity)
        for wrong in ({"minimumCoreVersion": "0.9.0"}, {"sdkCoreVersion": "1.1.0"}):
            (package / "plugin.json").write_bytes(data({**manifest, **wrong}))
            with self.assertRaisesRegex(ValueError, "both Core versions"):
                sdk.verify_package(package, self.identity)
        (package / "plugin.json").write_bytes(data(manifest))
        (package / "runtime" / "Qt6Core.dll").touch()
        with self.assertRaisesRegex(ValueError, "private Qt runtime"):
            sdk.verify_package(package, self.identity)
        (package / "runtime" / "Qt6Core.dll").unlink()
        (package / "runtime" / "License_ReadMe.txt").unlink()
        with self.assertRaisesRegex(ValueError, "missing GenICam runtime license"):
            sdk.verify_package(package, self.identity)


if __name__ == "__main__":
    unittest.main()
