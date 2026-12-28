#!/usr/bin/env python3
"""Each module includes only what it builds on.

A module's files (modules/<name>/, tests included) may include its own headers, the modules below it, pp-cpp-core's
capabilities below it, and pp-cpp-common and -crypto. Amp and the mesh (amp/, mesh/, mesh/types/) are the binding
modules' (net_binding, peer_rpc); elsewhere no file includes amp/ or the mesh proper (projects/records-off-network), and
an include of mesh/types/ must be on [mesh-types] of scripts/check/network_includes.txt, which only shrinks: an entry its
file no longer includes fails, so does an include not on it. There is never another list: a new file that needs either
goes into a binding module, or the design changes first. Of core/product/, one header: the host's mesh settings
(HOST_SETTINGS). Anything else is refused, devices and calls among it (pp-specs programs/dependency-graph DG011, DG014:
the records build on nothing of the realtime plane; a consumer joins the two).

What a module builds on is cmake/PpComms.cmake's PP_CAPABILITY_BELOW_<name> table, read here, so the two cannot drift. The
links are held by the build itself (a module linking a pp_* target above it fails its configure). An include in angle
brackets is held to the same rules when its first folder is a module, pp-cpp-core or the network: modules/ is on every
module's include path, so it compiles just as well. SDL (<SDL3/…>) is never included here (pp-specs cpp-source-layout
CS022).

The key to what only the owner does to a part (OWNER_KEY) is included by source files alone, in the whole repository: a
header that included it would hand it to every page that reaches that header. What it guards is messaging/hub/tests/
app_headers_test.cpp's.

Usage: scripts/check/check_module_edges.py [--self-test]
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (".h", ".hpp", ".cpp", ".cc", ".mm")
QUOTED = re.compile(r'^\s*#\s*(?:include|import)\s*"([^"]+)"', re.M)
ANGLED = re.compile(r'^\s*#\s*(?:include|import)\s*<([^>]+)>', re.M)
SDL = re.compile(r'^\s*#\s*(?:include|import)\s*<(SDL3(?:_image)?/[^>]+)>', re.M)
# pp-cpp-core's capabilities and their include folders (core/<folder>/…).
CORE = {
    "base": {"types", "base", "error", "runtime", "diagnostics", "sockets", "tls", "crypto"},
    "people": {"directory", "people"},
    "payment": {"payment"},
    "net": {"net"},
}
# The pinned libraries every module may include: pp-cpp-common, pp-cpp-crypto.
LIBRARIES = {"common", "crypto"}
# Amp and the mesh: the binding modules include them freely; any other file only by an entry of network_includes.txt.
NETWORK = {"amp", "mesh"}
BINDING = {"net_binding", "peer_rpc"}
LISTS = {"mesh-types"}
# The one header of core/product/ a module may include, by name: the host's mesh settings as values, which the app hands
# to the modules that run on its mesh (pp-specs programs/dependency-graph DG008, 2.4). The rest of product/ is the apps'.
HOST_SETTINGS = {"core/product/MeshConfig.h": {"messaging"}}

# The parts' owner's key, and the files that count as headers for it. Its own file aside, no header includes it, by
# whatever path (beside it, with ..).
OWNER_KEY = "delivery/hub/OwnerKey.h"
HEADER = (".h", ".hh", ".hpp", ".hxx", ".inc", ".inl", ".ipp")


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
                sys.exit(f"{path.name}:{n}: [{section}] is no list (lists: {', '.join(sorted(LISTS))}; never another)")
            continue
        parts = line.split()
        if not section or len(parts) != 2:
            sys.exit(f"{path.name}:{n}: an entry is '<file under modules/> <include>' under a list")
        if (parts[0], parts[1]) in entries:
            sys.exit(f"{path.name}:{n}: listed twice")
        entries[(parts[0], parts[1])] = section
    return entries


def network_list_for(header: str) -> str:
    """The list an include of Amp or the mesh by a module outside the binding ones belongs on ("": none may hold it)."""
    return "mesh-types" if header.startswith("mesh/types/") else ""


def below() -> dict[str, set[str]]:
    text = (ROOT / "cmake" / "PpComms.cmake").read_text(encoding="utf-8")
    table = {m.group(1): set(m.group(2).replace('"', "").split()) for m in re.finditer(r"set\(PP_CAPABILITY_BELOW_(\w+)\s+([^)]*)\)", text)}
    if not table:
        sys.exit("cmake/PpComms.cmake: no PP_CAPABILITY_BELOW_<name> table")
    return table


def includes_of(text: str, modules: set[str]) -> list[str]:
    """The includes of `text` the rules hold: every quoted one, and one in <…> whose first folder is one of ours."""
    ours = modules | NETWORK | {"core"}
    return QUOTED.findall(text) + [header for header in ANGLED.findall(text) if header.split("/", 1)[0] in ours]


def hands_out_the_key(rel: str, text: str) -> bool:
    """The file `rel` is a header that includes the owner's key."""
    if not rel.endswith(HEADER) or rel == f"modules/{OWNER_KEY}":
        return False
    name = OWNER_KEY.rsplit("/", 1)[1]
    return any(h.rsplit("/", 1)[-1] == name for h in QUOTED.findall(text) + ANGLED.findall(text))


def self_test() -> int:
    wrong = 0
    key = f'#include "{OWNER_KEY}"'
    for rel, text, want in (
        ("modules/messaging/hub/ConversationsHub.h", key, True),
        ("modules/net_binding/HubMeshBinding.h", f"#pragma once\n  #  include <{OWNER_KEY}>  // why", True),
        ("modules/delivery/hub/RelayAccess.h", '#include "OwnerKey.h"', True),
        ("modules/account/hub/OwnAccount.h", '#include "../../delivery/hub/OwnerKey.h"', True),
        ("tools/Bed.hpp", key, True),
        ("modules/messaging/hub/ConversationsHub.cpp", key, False),
        (f"modules/{OWNER_KEY}", '#include "delivery/types/Names.h"', False),
        ("modules/delivery/hub/RelayAccess.h", "struct OwnerKey;\n// " + key, False),
        ("modules/delivery/hub/RelayAccess.h", '#include "delivery/hub/NotTheOwnerKey.h"', False),
    ):
        if hands_out_the_key(rel, text) != want:
            print(f"FAIL: {rel} with {text!r} is {'let through' if want else 'refused'}")
            wrong = 1
    for text, want in (
        ('#include "content/a.h"', ["content/a.h"]),
        ('#include"content/a.h"', ["content/a.h"]),
        ("#include <content/a.h>", ["content/a.h"]),
        ("  #  include <content/types/a.h>  // why", ["content/types/a.h"]),
        ("#import <content/a.h>", ["content/a.h"]),
        ("#include<mesh/a.h>\n#include <core/base/a.h>", ["mesh/a.h", "core/base/a.h"]),
        ("#include <vector>\n#include <gtest/gtest.h>\n#include <contents/a.h>", []),
        ("// #include <content/a.h>", []),
    ):
        got = includes_of(text, {"content"})
        if got != want:
            print(f"FAIL: {text!r} is held to {got}, not {want}")
            wrong = 1
    if not wrong:
        print("module edges self-test: ok")
    return wrong


def main() -> int:
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    table = below()
    modules = set(table)
    listed = network_lists()
    seen: set[tuple[str, str]] = set()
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
        for header in SDL.findall(text):
            wrong.append(f"{rel}: {own} includes <{header}> (no file here includes SDL)")
        for header in includes_of(text, modules):
            if "/" not in header:
                continue  # beside the file
            if ".." in header.split("/"):
                wrong.append(f"{rel}: {own} includes {header} (name a header by its path under modules/, not by ..)")
                continue
            top, rest = header.split("/", 1)
            if top == own or top in LIBRARIES:
                continue
            if top in NETWORK:
                if own in BINDING:
                    continue
                key = (rel[len("modules/"):], header)
                want = network_list_for(header)
                if key not in listed:
                    wrong.append(
                        f"{rel}: {own} includes {header}, on no list: Amp and the mesh are the binding modules' "
                        "(scripts/check/network_includes.txt only shrinks, and holds mesh/types/ alone)"
                    )
                elif listed[key] != want:
                    wrong.append(f"{rel}: {header} is on [{listed[key]}]: " + (f"belongs on [{want}]" if want else "no list may hold it"))
                seen.add(key)
                continue
            if top in modules:
                if top not in allowed:
                    wrong.append(f"{rel}: {own} includes {header} ({top} is not below {own})")
                continue
            if top == "core":
                folder = rest.split("/", 1)[0]
                if own in HOST_SETTINGS.get(header, set()):
                    continue
                if not any(folder in CORE[c] for c in allowed if c in CORE):
                    wrong.append(f"{rel}: {own} includes {header} (core/{folder} is not below {own})")
                continue
            wrong.append(f"{rel}: {own} includes {header} (not a module here, pp-cpp-core or a pinned library)")
    everything = subprocess.run(["git", "ls-files"], cwd=ROOT, check=True, capture_output=True, text=True).stdout.splitlines()
    for rel in everything:
        if rel.endswith(HEADER) and hands_out_the_key(rel, (ROOT / rel).read_text(encoding="utf-8", errors="ignore")):
            wrong.append(f"{rel}: a header includes {OWNER_KEY}: every page that reaches it would hold the owner's key (source files alone include it)")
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
