#!/usr/bin/env python3
"""Fail if any piece of the home sidebar's My Files entry has gone missing.

My Files spans this repository and the Control web bundle, and has been lost
before in upstream merges and Control updates (see patch_connect_my_files_nav).
This check runs from the merge hooks in .githooks and before staging in the
build scripts, so a merge that drops a piece is stopped at the merge itself.

With --bundle it also applies the patch, in a temporary folder, to the Control
release pinned in .github/connect-bundle.lock.json. The archive comes from the
build's hash-checked cache and is downloaded there if missing.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import patch_connect_my_files_nav as nav  # noqa: E402


def read(relative: str) -> str:
    path = ROOT / relative
    return path.read_text(encoding="utf-8") if path.is_file() else ""


def wiring_problems() -> list[str]:
    problems = []

    def need(ok: bool, message: str) -> None:
        if not ok:
            problems.append(message)

    show = re.search(r"window\.(\w+)\(\)", nav.SHOW).group(1)
    hide = re.search(r"window\.(\w+)\(\)", nav.HIDE).group(1)
    view = read("src/slic3r/GUI/WebViewDialog.cpp")
    # The overlay runs as a user script at the start of every page, so it does not
    # depend on load events; OnDocumentLoaded installs it again as a fallback.
    need("AddUserScript(make_my_files_overlay_script())" in view,
         "WebViewDialog.cpp: the My Files overlay is no longer added as a user script")
    need("install_my_files_overlay();" in view and "is_gateway_url(m_browser->GetCurrentURL())" in view,
         "WebViewDialog.cpp: OnDocumentLoaded no longer calls install_my_files_overlay() for gateway pages")
    for name in (show, hide, "dispatchMyFilesMessage", "orcaMyFilesRequest", "orcaMyFilesShown"):
        need(f"{name}" in view, f"WebViewDialog.cpp: the injected overlay script no longer defines {name}")
    need("m_button_my_files" not in view and '_L("My Files"))' not in view,
         "WebViewDialog.cpp: a native My Files button is back; My Files belongs in the home sidebar")
    need("install_my_files_overlay" in read("src/slic3r/GUI/WebViewDialog.hpp"),
         "WebViewDialog.hpp: install_my_files_overlay() declaration is missing")
    need("dispatchMyFilesMessage" in read("src/slic3r/GUI/MyFilesLibrary.cpp"),
         "MyFilesLibrary.cpp: thumbnails no longer go through dispatchMyFilesMessage")
    need('"get_my_files"' in read("src/slic3r/GUI/GUI_App.cpp"),
         "GUI_App.cpp: the get_my_files web command is no longer handled")

    page = read("resources/web/myfiles/js/myfiles.js")
    need("orcaMyFilesRequest" in page and "e.data.orcaMyFiles" in page and "orcaMyFilesShown" in page,
         "myfiles.js: the postMessage relay to the home page is missing")
    need(re.search(r"#RightBoard\s*\{\s*min-width:\s*0", read("resources/web/myfiles/css/myfiles.css")) is not None,
         "myfiles.css: #RightBoard min-width override is missing, so the toolbar is cut off beside the sidebar")

    need("--my-files-nav" in read("scripts/packaging/stage_connect_bundle.py"),
         "stage_connect_bundle.py: the --my-files-nav option is missing")
    for script in ("build_release_vs2022.bat", "scripts/packaging/build_windows_installer.ps1"):
        text = read(script)
        need("stage_connect_bundle.py" not in text or "--my-files-nav" in text,
             f"{script}: Control bundle is staged without --my-files-nav")
        need("check_my_files_nav.py" in text, f"{script}: no longer runs check_my_files_nav.py before building")
    return problems


def pinned_archive() -> Path:
    import stage_connect_bundle as stage

    lock = json.loads(read(".github/connect-bundle.lock.json"))
    return stage.prepare_archive(ROOT / "build/connect-bundle-cache", lock["releaseTag"], "windows-x64", lock["sha256"]["windows-x64"])


def bundle_problems(archive: Path) -> list[str]:
    import patch_connect_printer_select as printer_select

    with tempfile.TemporaryDirectory() as temporary:
        with zipfile.ZipFile(archive) as source:
            for name in source.namelist():
                if name.startswith("web/flutter_web/") and not name.endswith("/"):
                    source.extract(name, temporary)
        web = Path(temporary) / "web/flutter_web"
        try:
            printer_select.patch_web(web)
            nav.patch_web(web)
        except RuntimeError as error:
            return [f"{archive.name}: {error}. Update scripts/packaging/patch_connect_my_files_nav.py for this Control release."]
    return []


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bundle", action="store_true", help="also patch the pinned Control release in a temporary folder")
    args = parser.parse_args()
    problems = wiring_problems()
    if args.bundle:
        problems += bundle_problems(pinned_archive())
    if problems:
        print("My Files sidebar entry check failed:", file=sys.stderr)
        for problem in problems:
            print(f"  - {problem}", file=sys.stderr)
        return 1
    print("My Files sidebar entry: all pieces present" + (" and the pinned Control bundle patches cleanly" if args.bundle else ""))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
