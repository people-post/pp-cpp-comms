#!/usr/bin/env python3
"""Each module includes only what it builds on.

A module's files (modules/<name>/, tests included) may include its own headers, the modules below it, pp-cpp-core's
capabilities below it, and pp-cpp-common and -crypto. Amp and the mesh (amp/, mesh/, mesh/types/) are the binding
modules' (net_binding, peer_rpc, live); elsewhere no file includes amp/ or the mesh proper (the records' list and calls'
closed empty, projects/records-off-network and projects/calls-through-live), and an include of mesh/types/ must be on
[mesh-types] of scripts/check/network_includes.txt, which only shrinks: an entry its file no longer includes fails, so
does an include not on it. There is never another list: a new file that needs either goes into a binding module, or the
design changes first. One header is a shared word, on no list: the media channel byte (mesh/types/MediaChannel.h),
which media labels its packets with, live carries and calls read (projects/calls-through-live CT005). Of core/product/,
one header: the host's mesh settings (HOST_SETTINGS). SDL
(<SDL3/…>) is media's alone: only its device backend includes it (pp-specs cpp-source-layout CS022). What a
module builds on is cmake/PpComms.cmake's PP_CAPABILITY_BELOW_<name> table, read here, so the two cannot drift. The
links are held by the build itself (a module linking a pp_* target above it fails its configure). An include in angle
brackets is held to the same rules when its first folder is a module, pp-cpp-core or the network: modules/ is on every
module's include path, so it compiles just as well.

The two halves (pp-specs programs/dependency-graph DG011): the records build on nothing of the realtime half, but for
messaging's voice, which takes its microphone and speaker from media (VOICE) until it has a port of its own. Calls' includes of
the records are scripts/check/calls_records_includes.txt, which only shrinks until calls reaches them through its own
ports; tests are left out of that list. calls_binding joins the two: it alone includes both, of calls its vocabulary and
its ports and never calls/hub/, so that no rule of a call moves there.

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
BINDING = {"net_binding", "peer_rpc", "live"}
LISTS = {"mesh-types"}
# A mesh header a module may include by name (CT005): one word with no behaviour, the same in every module that has it.
SHARED_WORDS = {"mesh/types/MediaChannel.h": {"media", "calls"}}
# The one header of core/product/ a module may include, by name: the host's mesh settings as values, which the app hands
# to the modules that run on its mesh (pp-specs programs/dependency-graph DG008, 2.4). The rest of product/ is the apps'.
HOST_SETTINGS = {"core/product/MeshConfig.h": {"live", "messaging", "calls"}}


REALTIME = {"media", "live", "calls"}
# Knows both halves, and is part of neither.
JOIN = {"calls_binding"}
# The records' one door to the realtime half: messaging's voice, its tests and their kit, and the module's list of names.
VOICE = {("messaging", "media")}
VOICE_FILES = re.compile(r"^modules/messaging/(voice/|testing/voice_|types/Names\.h$)")
CALLS_RECORDS = "scripts/check/calls_records_includes.txt"


def calls_records() -> set[tuple[str, str]]:
    """(file under modules/, include) of the list calls' includes of the records are held to."""
    entries: set[tuple[str, str]] = set()
    for n, raw in enumerate((ROOT / CALLS_RECORDS).read_text(encoding="utf-8").splitlines(), 1):
        parts = raw.split("#", 1)[0].split()
        if not parts:
            continue
        if len(parts) != 2 or (parts[0], parts[1]) in entries:
            sys.exit(f"{CALLS_RECORDS}:{n}: an entry is '<file under modules/> <include>', once")
        entries.add((parts[0], parts[1]))
    return entries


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
    table = {m.group(1): set(m.group(2).split()) for m in re.finditer(r"set\(PP_CAPABILITY_BELOW_(\w+)\s+([^)]*)\)", text)}
    if not table:
        sys.exit("cmake/PpComms.cmake: no PP_CAPABILITY_BELOW_<name> table")
    return table


def includes_of(text: str, modules: set[str]) -> list[str]:
    """The includes of `text` the rules hold: every quoted one, and one in <…> whose first folder is one of ours."""
    ours = modules | NETWORK | {"core"}
    return QUOTED.findall(text) + [header for header in ANGLED.findall(text) if header.split("/", 1)[0] in ours]


def self_test() -> int:
    wrong = 0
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
    from_calls = calls_records()
    seen_from_calls: set[tuple[str, str]] = set()
    records = modules - REALTIME - JOIN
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
                if own in BINDING or own in SHARED_WORDS.get(header, set()):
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
                elif own in JOIN and header.startswith("calls/hub/"):
                    wrong.append(f"{rel}: {own} includes {header} (of calls it takes the vocabulary and the ports alone)")
                elif own in records and top in REALTIME and not ((own, top) in VOICE and VOICE_FILES.match(rel)):
                    wrong.append(f"{rel}: {own} includes {header} (the records build on nothing of the realtime half; voice alone, on media)")
                elif own == "calls" and top in records and not re.search(r"/(tests|testing)/", rel):
                    key = (rel[len("modules/"):], header)
                    if key not in from_calls:
                        wrong.append(f"{rel}: calls includes {header}, not on {CALLS_RECORDS}, which only shrinks (a port of calls' own)")
                    seen_from_calls.add(key)
                continue
            if top == "core":
                folder = rest.split("/", 1)[0]
                if own in HOST_SETTINGS.get(header, set()):
                    continue
                if not any(folder in CORE[c] for c in allowed if c in CORE):
                    wrong.append(f"{rel}: {own} includes {header} (core/{folder} is not below {own})")
                continue
            wrong.append(f"{rel}: {own} includes {header} (not a module, pp-cpp-core or a pinned library)")
    for (file, header), section in sorted(listed.items()):
        if (file, header) not in seen:
            wrong.append(f"scripts/check/network_includes.txt [{section}]: modules/{file} no longer includes {header}: take it off the list")
    for file, header in sorted(from_calls - seen_from_calls):
        wrong.append(f"{CALLS_RECORDS}: modules/{file} no longer includes {header}: take it off the list")
    for line in wrong:
        print(f"FAIL: {line}")
    if wrong:
        return 1
    print(f"module edges: ok ({len(modules)} modules)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
