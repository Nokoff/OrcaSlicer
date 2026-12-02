#!/usr/bin/env python3
"""Add a "My Files" entry to the Control home page's side navigation.

The home page sidebar (Recent Files, Online Models, My Devices, Print history)
is drawn by the compiled Flutter bundle shipped with snapmaker_control, so Orca
cannot add a native widget to it. Earlier fixes patched the bundle by hand and
were silently lost each time a new Control release replaced it; the fallback
native "My Files" button then landed above or below the web view instead.

This patch inserts My Files directly below Recent Files, with its own icon.
Selecting it calls window.orcaShowMyFiles(), which WebViewPanel injects into the
page to show Orca's My Files page over the content area while the sidebar stays
in place. Switching to any other page calls window.orcaHideMyFiles().

Minified names change with every Control build, so the code is located by its
structure: the "Recent Files" entry, its tap handler, and the page switch method
of the same sidebar class. Each piece must match exactly once, otherwise nothing
is written and staging fails, so a Control update can never silently drop the
entry. Apply it after patch_connect_printer_select when both are used. New
content gets new URLs, including the bootstrap, so immutable HTTP caches cannot
serve the old script. This does not alter the signed Control executable.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
from pathlib import Path


ICON_ASSET = "assets/svgs/orcaMyFiles.svg"
ICON_SVG = """<svg width="20" height="20" viewBox="0 0 20 20" fill="none" xmlns="http://www.w3.org/2000/svg">
<path d="M7.2 2.7H12.4L16.3 6.6V14.6C16.3 15.37 15.67 16 14.9 16H7.2C6.43 16 5.8 15.37 5.8 14.6V4.1C5.8 3.33 6.43 2.7 7.2 2.7Z" stroke="#242424" stroke-width="1.4" stroke-linejoin="round"/>
<path d="M12.2 2.9V6.8H16.1" stroke="#242424" stroke-width="1.4" stroke-linejoin="round"/>
<path d="M3.7 6.2V16.2C3.7 16.97 4.33 17.6 5.1 17.6H12.6" stroke="#242424" stroke-width="1.4" stroke-linecap="round"/>
</svg>
"""
TRANSLATIONS = {"en.json": "My Files", "zh-CN.json": "我的文件"}

SHOW = "window.orcaShowMyFiles&&window.orcaShowMyFiles()"
HIDE = "window.orcaHideMyFiles&&window.orcaHideMyFiles()"
MANIFEST = "orca-my-files-nav-patch.json"
# My Files uses page index -1, which no Control page uses.
PAGE = -1


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def only(pattern: str, text: str, what: str, flags: int = 0) -> re.Match:
    matches = list(re.finditer(pattern, text, flags))
    if len(matches) != 1:
        raise RuntimeError(f"Unsupported Control web bundle: expected one {what}, found {len(matches)}")
    return matches[0]


def patch_text(text: str) -> str:
    if SHOW in text:
        raise RuntimeError("My Files navigation is already in this bundle")

    # 1. The sidebar entry list starts with Recent Files:
    #    s=A.c([A.<item>(<icon>,new A.<handler>(<state>),A.v("Recent Files",k,k),k)],t.<list>)
    entry = only(
        r'(\w)=A\.c\(\[A\.(\w+)\((B\.\w+),new A\.(\w+)\((\w)\),A\.v\("Recent Files",(\w),\6\),\6\)\],(t\.\w+)\)',
        text,
        "Recent Files sidebar entry",
    )
    item, icon, handler, state, null = entry.group(2), entry.group(3), entry.group(4), entry.group(5), entry.group(6)

    # Build the My Files icon like Recent Files' icon, with our SVG in place of its SVG.
    icon_def = only(rf"^{re.escape(icon)}=new A\.(\w+)\(([^\n]*),(B\.\w+),null\)$", text, "sidebar icon", re.M)
    children = only(rf"^{re.escape(icon_def.group(3))}=\w+\(\[(B\.\w+),(B\.\w+)\],(t\.\w+)\)$", text, "sidebar icon children", re.M)
    svg = only(
        rf'^{re.escape(children.group(2))}=new A\.(\w+)\("assets/svgs/recentDocuments\.svg",([^\n]*)\)$',
        text,
        "Recent Files icon",
        re.M,
    )
    my_icon = (
        f"new A.{icon_def.group(1)}({icon_def.group(2)},A.c([{children.group(1)},"
        f'new A.{svg.group(1)}("{ICON_ASSET}",{svg.group(2)})],{children.group(3)}),null)'
    )
    my_entry = f'A.{item}({my_icon},new A.{handler}({state}),A.v("My Files",{null},{null}),{null})'

    # 2. The class holding that list maps menu positions to pages in a list
    #    built just before it: s=A.c([0],t.Y) then if(a)s.push(1) for Online Models.
    class_start = text.rfind(".prototype={", 0, entry.start())
    class_end = re.compile(r"\nA\.[\w$]+\.prototype=").search(text, entry.end())
    if class_start < 0 or class_end is None:
        raise RuntimeError("Unsupported Control web bundle: cannot find the sidebar class")
    body = text[class_start : class_end.start()]
    page_map = only(r"(\w)=A\.c\(\[0\],(t\.\w+)\)\nif\((\w)\)\1\.push\(1\)", body, "sidebar page map")

    # 3. Recent Files' tap handler ends by calling the page switch method, which
    #    every entry goes through: s.<switch>(r)}},$S:...
    handler_body = only(rf"\nA\.{re.escape(handler)}\.prototype=\{{\n(.*?)\n\$S:", text, "Recent Files tap handler", re.S)
    switch = only(r"\w\.(\w+)\(\w\)\}\},?$", handler_body.group(1), "page switch call").group(1)
    switch_def = only(rf"\n{re.escape(switch)}\(a\)\{{(this\.a\.\w+\(a\))\}}", body, "page switch method")

    edits = [
        (page_map, page_map.group(0).replace("[0]", f"[0,{PAGE}]", 1)),
        (switch_def, f"\n{switch}(a){{if(a==={PAGE}){{{SHOW}\nreturn}}{HIDE}\n{switch_def.group(1)}}}"),
    ]
    # Apply from the end so earlier offsets stay valid, whichever comes first.
    for match, replacement in sorted(edits, key=lambda edit: edit[0].start(), reverse=True):
        body = body[: match.start()] + replacement + body[match.end() :]
    if body.count(entry.group(0)) != 1:
        raise RuntimeError("Unsupported Control web bundle: Recent Files entry is outside the sidebar class")
    body = body.replace(entry.group(0), entry.group(0)[: -len(f"],{entry.group(7)})")] + f",{my_entry}],{entry.group(7)})", 1)
    return text[:class_start] + body + text[class_end.start() :]


def patch_bundle(data: bytes) -> bytes:
    return patch_text(data.decode("utf-8")).encode("utf-8")


def add_translation(path: Path, value: str) -> bytes:
    text = path.read_text(encoding="utf-8")
    if '"My Files"' in text:
        return text.encode("utf-8")
    anchor = re.search(r'^(\s*)"Recent Files": "[^"\n]*",\n', text, re.MULTILINE)
    if anchor is None:
        raise RuntimeError(f"Cannot place the My Files translation in {path.name}")
    line = f'{anchor.group(1)}"My Files": {json.dumps(value, ensure_ascii=False)},\n'
    text = text[: anchor.end()] + line + text[anchor.end() :]
    json.loads(text)
    return text.encode("utf-8")


def patch_web(root: Path) -> dict:
    root = root.resolve()
    if (root / MANIFEST).exists():
        raise RuntimeError("My Files navigation patch already applied")
    index = (root / "index.html").read_bytes()
    bootstrap_names = re.findall(rb'src="(flutter_bootstrap(?:\.[a-f0-9]+)?\.js)"', index)
    if len(bootstrap_names) != 1:
        raise RuntimeError("Expected exactly one Flutter bootstrap")
    bootstrap_name = bootstrap_names[0].decode()
    bootstrap = (root / bootstrap_name).read_bytes()
    main_names = re.findall(rb'"mainJsPath":"(main\.(?:[a-f0-9]+|dart)\.js)"', bootstrap)
    if len(main_names) != 1:
        raise RuntimeError("Expected exactly one JavaScript entrypoint")
    main_name = main_names[0].decode()
    main = (root / main_name).read_bytes()
    patched_main = patch_bundle(main)
    new_main_name = f"main.{digest(patched_main)[:16]}.js"
    patched_bootstrap = bootstrap.replace(f'"mainJsPath":"{main_name}"'.encode(), f'"mainJsPath":"{new_main_name}"'.encode())
    new_bootstrap_name = f"flutter_bootstrap.{digest(patched_bootstrap)[:16]}.js"
    patched_index = index.replace(f'src="{bootstrap_name}"'.encode(), f'src="{new_bootstrap_name}"'.encode())
    if patched_bootstrap == bootstrap or patched_index == index:
        raise RuntimeError("Could not redirect the Flutter entrypoints")
    outputs = {new_main_name: patched_main, new_bootstrap_name: patched_bootstrap, "index.html": patched_index}
    outputs["assets/" + ICON_ASSET] = ICON_SVG.encode("utf-8")
    for name, value in TRANSLATIONS.items():
        relative = f"assets/assets/i10n/{name}"
        if (root / relative).is_file():
            outputs[relative] = add_translation(root / relative, value)
    manifest = {
        "version": 2,
        "original_main": main_name,
        "original_sha256": digest(main),
        "original_bootstrap": bootstrap_name,
        "patched_hashes": {name: digest(content) for name, content in outputs.items()},
    }
    for name, content in outputs.items():
        (root / name).parent.mkdir(parents=True, exist_ok=True)
        (root / name).write_bytes(content)
    (root / MANIFEST).write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("web_dir", type=Path)
    print(json.dumps(patch_web(parser.parse_args().web_dir), indent=2))
