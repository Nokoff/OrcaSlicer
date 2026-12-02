import importlib.util
import json
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).parents[2]
sys.path.insert(0, str(ROOT / "scripts/packaging"))
import check_my_files_nav as check  # noqa: E402
import patch_connect_my_files_nav as patch  # noqa: E402
import patch_connect_printer_select as printer_select  # noqa: E402

# Control releases are downloaded at staging time, not committed. Each one seen
# so far is tested when cached; v1.10.5 renamed every minified symbol.
CACHE = ROOT / "build/connect-bundle-cache"
ARCHIVES = [CACHE / f"snapmaker_control-{version}-windows-x64.zip" for version in ("1.10.0", "1.10.5")]


def extract_web(archive: Path, target: Path) -> Path:
    with zipfile.ZipFile(archive) as source:
        for name in source.namelist():
            if name.startswith("web/flutter_web/") and not name.endswith("/"):
                source.extract(name, target)
    return target / "web/flutter_web"


class MyFilesNavPatchTest(unittest.TestCase):
    def test_unknown_bundle_rejected_without_writes(self):
        with tempfile.TemporaryDirectory() as temporary:
            target = Path(temporary)
            (target / "main.dart.js").write_text("unknown", encoding="utf-8")
            (target / "flutter_bootstrap.js").write_text('{"mainJsPath":"main.dart.js"}', encoding="utf-8")
            (target / "index.html").write_text('<script src="flutter_bootstrap.js"></script>', encoding="utf-8")
            before = {p.name: p.read_bytes() for p in target.iterdir()}
            with self.assertRaisesRegex(RuntimeError, "Unsupported"):
                patch.patch_web(target)
            self.assertEqual(before, {p.name: p.read_bytes() for p in target.iterdir()})

    def test_cached_control_releases(self):
        available = [archive for archive in ARCHIVES if archive.is_file()]
        if not available:
            self.skipTest("no Control archive cached")
        for archive in available:
            for with_printer_select in (False, True):
                with self.subTest(archive=archive.name, with_printer_select=with_printer_select), tempfile.TemporaryDirectory() as temporary:
                    web = extract_web(archive, Path(temporary))
                    if with_printer_select:
                        printer_select.patch_web(web)
                    original = (web / "main.dart.js").read_text(encoding="utf-8")
                    manifest = patch.patch_web(web)
                    for name, sha in manifest["patched_hashes"].items():
                        self.assertEqual(patch.digest((web / name).read_bytes()), sha)
                    main_name = next(n for n in manifest["patched_hashes"] if n.startswith("main."))
                    main = (web / main_name).read_text(encoding="utf-8")
                    self.assertEqual(main.count(patch.SHOW), 1)
                    self.assertEqual(main.count(patch.HIDE), 1)
                    self.assertEqual(main.count('A.v("My Files"'), 1)
                    self.assertIn(patch.ICON_ASSET, main)
                    # My Files sits right after Recent Files, and nothing else in the bundle moves.
                    self.assertLess(main.index('A.v("Recent Files"'), main.index('A.v("My Files"'))
                    self.assertLess(len(main) - len(original), 400 if not with_printer_select else 1000)
                    self.assertTrue((web / "assets" / patch.ICON_ASSET).is_file())
                    en = json.loads((web / "assets/assets/i10n/en.json").read_text(encoding="utf-8"))
                    self.assertEqual(en["My Files"], "My Files")
                    with self.assertRaisesRegex(RuntimeError, "already applied"):
                        patch.patch_web(web)


class MyFilesNavWiringTest(unittest.TestCase):
    def test_current_tree_is_complete(self):
        self.assertEqual(check.wiring_problems(), [])

    def test_merge_that_drops_a_piece_is_caught(self):
        real = check.read

        def without(relative, needle):
            return lambda path: real(path).replace(needle, "") if path == relative else real(path)

        cases = [
            ("src/slic3r/GUI/WebViewDialog.cpp", "install_my_files_overlay();"),
            ("resources/web/myfiles/js/myfiles.js", "orcaMyFilesRequest"),
            ("build_release_vs2022.bat", " --my-files-nav"),
            ("scripts/packaging/build_windows_installer.ps1", " --my-files-nav"),
        ]
        for relative, needle in cases:
            with self.subTest(relative=relative), mock.patch.object(check, "read", without(relative, needle)):
                self.assertTrue(any(relative.rsplit("/", 1)[-1] in p for p in check.wiring_problems()))

    def test_native_button_coming_back_is_caught(self):
        real = check.read
        added = lambda path: real(path) + '\nm_button_my_files = new wxButton(this, wxID_ANY, _L("My Files"));' if path.endswith("WebViewDialog.cpp") else real(path)
        with mock.patch.object(check, "read", added):
            self.assertTrue(any("native My Files button" in p for p in check.wiring_problems()))


if __name__ == "__main__":
    unittest.main()
