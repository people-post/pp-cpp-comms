#!/usr/bin/env python3
"""Each module includes only what it builds on.

A module's files (modules/<name>/, tests included) may include its own headers, the modules below it, pp-cpp-core's
capabilities below it, and the pinned libraries every module may use (pp-cpp-common, -crypto, -amp, -mesh). SDL
(<SDL3/…>) is media's alone: only its device backend includes it (pp-specs cpp-source-layout CS022). What a
module builds on is cmake/PpComms.cmake's PP_CAPABILITY_BELOW_<name> table, read here, so the two cannot drift. The
links are held by the build itself (a module linking a pp_* target above it fails its configure).

Usage: scripts/check/check_module_edges.py
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (".h", ".hpp", ".cpp", ".cc", ".mm")
INCLUDE = re.compile(r'^\s*#\s*(?:include|import)\s+"([^"]+)"', re.M)
SDL = re.compile(r'^\s*#\s*(?:include|import)\s+<(SDL3(?:_image)?/[^>]+)>', re.M)
# pp-cpp-core's capabilities and their include folders (core/<folder>/…).
CORE = {
    "base": {"types", "base", "error", "runtime", "diagnostics", "sockets", "tls", "crypto"},
    "people": {"people"},
    "payment": {"payment"},
    "net": {"net"},
}
# The pinned libraries every module may include: pp-cpp-common, pp-cpp-crypto, pp-cpp-amp, pp-cpp-mesh.
LIBRARIES = {"common", "crypto", "amp", "mesh"}


def below() -> dict[str, set[str]]:
    text = (ROOT / "cmake" / "PpComms.cmake").read_text(encoding="utf-8")
    table = {m.group(1): set(m.group(2).split()) for m in re.finditer(r"set\(PP_CAPABILITY_BELOW_(\w+)\s+([^)]*)\)", text)}
    if not table:
        sys.exit("cmake/PpComms.cmake: no PP_CAPABILITY_BELOW_<name> table")
    return table


def main() -> int:
    table = below()
    modules = set(table)
    files = subprocess.run(["git", "ls-files", "modules"], cwd=ROOT, check=True, capture_output=True, text=True).stdout.split()
    wrong: list[str] = []
    for rel in files:
        if not rel.endswith(SOURCE):
            continue
        own = rel.split("/")[1]
        if own not in modules:
            wrong.append(f"{rel}: modules/{own} is no module of cmake/PpComms.cmake")
            continue
        allowed = table[own]
        text = (ROOT / rel).read_text(encoding="utf-8", errors="ignore")
        if own != "media":
            for header in SDL.findall(text):
                wrong.append(f"{rel}: {own} includes <{header}> (SDL is media's: reach the platform through media)")
        for header in INCLUDE.findall(text):
            if "/" not in header:
                continue  # beside the file
            top, rest = header.split("/", 1)
            if top == own or top in LIBRARIES:
                continue
            if top in modules:
                if top not in allowed:
                    wrong.append(f"{rel}: {own} includes {header} ({top} is not below {own})")
                continue
            if top == "core":
                folder = rest.split("/", 1)[0]
                if not any(folder in CORE[c] for c in allowed if c in CORE):
                    wrong.append(f"{rel}: {own} includes {header} (core/{folder} is not below {own})")
                continue
            wrong.append(f"{rel}: {own} includes {header} (not a module, pp-cpp-core or a pinned library)")
    for line in wrong:
        print(f"FAIL: {line}")
    if wrong:
        return 1
    print(f"module edges: ok ({len(modules)} modules)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
