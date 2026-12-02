#!/usr/bin/env python3
"""Stop Print Preprocessing from pre-selecting an arbitrary printer.

The staged Control web app picks the printer that matches the currently
connected device. When none matches, it falls back to the first printer in the
list. That printer is never loaded, so its filaments are not mapped, yet the
"Select Printer" dropdown shows it as if it were active. This patch removes the
fallback so the dropdown keeps its "Select Printer" placeholder until the user
chooses a printer, which then connects and loads it as usual.

Only known bundles are patched; unknown builds are rejected before any write.
New content gets new URLs, including the bootstrap, so immutable HTTP caches
cannot serve the old script. This does not alter the signed Control executable.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
from pathlib import Path


# sha256 of main.dart.js -> list of (original, replacement), each expected exactly once.
SUPPORTED = {
    # snapmaker_control v1.10.0 (web 1.10.0+20261116160427)
    "ce43ba92ca43a629850829cc26eb2b9e6559168d5de0e255f1139729452fbfc1": [
        # Initial load after reading the device list.
        ("if(n.Q==null&&J.ic(i))n.Q=J.kq(i).a\n", "\n"),
        # Device list refresh while the dialog is open.
        ("if(p.Q==null&&p.z.length!==0)p.Q=B.b.gP(p.z).a}", "}"),
    ],
}
MANIFEST = "orca-printer-select-patch.json"


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def patch_bundle(data: bytes) -> bytes:
    replacements = SUPPORTED.get(digest(data))
    if replacements is None:
        raise RuntimeError("Unsupported Control web bundle; review the printer selection before applying this patch")
    text = data.decode("utf-8")
    for original, replacement in replacements:
        if text.count(original) != 1:
            raise RuntimeError("Unexpected printer selection layout")
        text = text.replace(original, replacement)
    return text.encode("utf-8")


def patch_web(root: Path) -> dict:
    root = root.resolve()
    if (root / MANIFEST).exists():
        raise RuntimeError("Printer selection patch already applied")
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
    manifest = {
        "version": 1,
        "original_main": main_name,
        "original_sha256": digest(main),
        "original_bootstrap": bootstrap_name,
        "patched_hashes": {name: digest(content) for name, content in outputs.items()},
    }
    for name, content in outputs.items():
        (root / name).write_bytes(content)
    (root / MANIFEST).write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("web_dir", type=Path)
    print(json.dumps(patch_web(parser.parse_args().web_dir), indent=2))
