#!/usr/bin/env python3
"""Each module includes only what it builds on.

A module's files (modules/<name>/, tests included) may include its own headers, the modules below it, pp-cpp-core's
capabilities below it, and pp-cpp-common and -crypto. Amp and the mesh (amp/, mesh/, mesh/types/) are the binding
modules' (net_binding, peer_rpc, live); elsewhere an include of them must be on a list of scripts/check/
network_includes.txt, and every list only shrinks: an entry its file no longer includes fails, so does an include on no
list. There is never a fourth list: a new file that needs Amp or the mesh goes into a binding module, or the design
changes first (projects/records-off-network R3). SDL
(<SDL3/…>) is media's alone: only its device backend includes it (pp-specs cpp-source-layout CS022). What a
module builds on is cmake/PpComms.cmake's PP_CAPABILITY_BELOW_<name> table, read here, so the two cannot drift. The
links are held by the build itself (a module linking a pp_* target above it fails its configure).

A module's `deprecated/` headers keep old names for one release (aliases into the module's namespace, records-off-network
R4). Only their own public header includes them, and nothing inside comms writes an old name (`delivery::PeerPorts`):
they are for code outside, and go in a later release. An old name read unqualified would need its header, and the
modules whose namespace the old names are in sit below the module that declares them, so they cannot include it.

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
# The pinned libraries every module may include: pp-cpp-common, pp-cpp-crypto.
LIBRARIES = {"common", "crypto"}
# Amp and the mesh: the binding modules include them freely; any other file only by an entry of network_includes.txt.
NETWORK = {"amp", "mesh"}
BINDING = {"net_binding", "peer_rpc", "live"}
LISTS = {"calls", "mesh-types", "records"}
# An alias of a deprecated/ header: `using Name = ::pp::<module>::Name;` or `using ::pp::<module>::Name;`.
ALIAS = re.compile(r"^using\s+(?:([A-Za-z_]\w*)\s*=\s*)?::pp::\w+::([A-Za-z_]\w*)\s*;", re.M)
OLD_NAMESPACE = re.compile(r"^namespace pp::(\w+) \{", re.M)


def network_lists() -> dict[tuple[str, str], str]:
    """(file under modules/, include) → the list it is on."""
    path = ROOT / "scripts" / "check" / "network_includes.txt"
    entries: dict[tuple[str, str], str] = {}
    section = ""
    for n, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        if line.startswith("["):
            section = line.strip("[]")
            if section not in LISTS:
                sys.exit(f"{path.name}:{n}: [{section}] is no list (lists: {', '.join(sorted(LISTS))}; never a fourth)")
            continue
        parts = line.split()
        if not section or len(parts) != 2:
            sys.exit(f"{path.name}:{n}: an entry is '<file under modules/> <include>' under a list")
        if (parts[0], parts[1]) in entries:
            sys.exit(f"{path.name}:{n}: listed twice")
        entries[(parts[0], parts[1])] = section
    return entries


def network_list_for(own: str, header: str) -> str:
    """The list an include of Amp or the mesh by a module outside the binding ones belongs on."""
    if header.startswith("mesh/types/"):
        return "mesh-types"
    return "calls" if own == "calls" else "records"


def deprecated_names(files: list[str]) -> tuple[dict[str, str], list[tuple[str, str]]]:
    """Each deprecated/ header → the public header that may include it; and every (old namespace, name) it keeps."""
    owners: dict[str, str] = {}
    names: list[tuple[str, str]] = []
    for rel in files:
        parts = rel.split("/")
        if len(parts) != 4 or parts[2] != "deprecated" or not rel.endswith(".h"):
            continue
        owners[f"{parts[1]}/deprecated/{parts[3]}"] = f"modules/{parts[1]}/{parts[3]}"
        text = (ROOT / rel).read_text(encoding="utf-8")
        olds = OLD_NAMESPACE.findall(text)
        if len(olds) != 1:
            sys.exit(f"{rel}: a deprecated/ header keeps the names of one old namespace")
        names += [(olds[0], alias or name) for alias, name in ALIAS.findall(text)]
    return owners, names


def below() -> dict[str, set[str]]:
    text = (ROOT / "cmake" / "PpComms.cmake").read_text(encoding="utf-8")
    table = {m.group(1): set(m.group(2).split()) for m in re.finditer(r"set\(PP_CAPABILITY_BELOW_(\w+)\s+([^)]*)\)", text)}
    if not table:
        sys.exit("cmake/PpComms.cmake: no PP_CAPABILITY_BELOW_<name> table")
    return table


def main() -> int:
    table = below()
    modules = set(table)
    listed = network_lists()
    seen: set[tuple[str, str]] = set()
    files = subprocess.run(["git", "ls-files", "modules"], cwd=ROOT, check=True, capture_output=True, text=True).stdout.split()
    wrong: list[str] = []
    owners, old_names = deprecated_names(files)
    old_use = (
        re.compile(
            r"(?<![\w:])(?:::)?(?:pp::)?(?:"
            + "|".join(f"{old}::{name}" for old, name in old_names)
            + r")\b"
        )
        if old_names
        else None
    )
    for rel in files:
        if not rel.endswith(SOURCE):
            continue
        if "/deprecated/" not in rel:
            text = (ROOT / rel).read_text(encoding="utf-8", errors="ignore")
            for header in INCLUDE.findall(text):
                if header in owners and owners[header] != rel:
                    wrong.append(f"{rel}: includes {header} (only {owners[header]} does; it keeps old names)")
            if old_use:
                for m in old_use.finditer(text):
                    line = text.count("\n", 0, m.start()) + 1
                    wrong.append(f"{rel}:{line}: {m.group(0)} is an old name (deprecated/): write the module's own")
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
            if top in NETWORK:
                if own in BINDING:
                    continue
                key = (rel[len("modules/"):], header)
                want = network_list_for(own, header)
                if key not in listed:
                    wrong.append(
                        f"{rel}: {own} includes {header}, on no list: Amp and the mesh are the binding modules' "
                        "(scripts/check/network_includes.txt only shrinks)"
                    )
                elif listed[key] != want:
                    wrong.append(f"{rel}: {header} is on [{listed[key]}], belongs on [{want}]")
                seen.add(key)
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
    for (file, header), section in sorted(listed.items()):
        if (file, header) not in seen:
            wrong.append(f"scripts/check/network_includes.txt [{section}]: modules/{file} no longer includes {header}: take it off the list")
    for line in wrong:
        print(f"FAIL: {line}")
    if wrong:
        return 1
    print(f"module edges: ok ({len(modules)} modules)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
