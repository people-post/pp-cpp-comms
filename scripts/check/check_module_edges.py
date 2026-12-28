#!/usr/bin/env python3
"""Each module includes only what it builds on.

A module's files (modules/<name>/, tests included) may include its own headers, the modules below it, pp-cpp-core's
capabilities below it, and pp-cpp-common and -crypto. pp-cpp-media (media/) is for the modules PP_COMMS_ON_MEDIA names
in cmake/PpComms.cmake. Amp and the mesh (amp/, mesh/, mesh/types/) are the binding modules' (net_binding, peer_rpc, live); elsewhere no file includes amp/ or the mesh proper (the records' list and calls'
closed empty, projects/records-off-network and projects/calls-through-live), and an include of mesh/types/ must be on
[mesh-types] of scripts/check/network_includes.txt, which only shrinks: an entry its file no longer includes fails, so
does an include not on it. There is never another list: a new file that needs either goes into a binding module, or the
design changes first. One header is a shared word, on no list: the media channel byte (mesh/types/MediaChannel.h),
which pp-cpp-media labels its packets with, live carries and calls read (projects/calls-through-live CT005). Of
core/product/, one header: the host's mesh settings (HOST_SETTINGS). SDL
(<SDL3/…>) is pp-cpp-media's alone: no file here includes it (pp-specs cpp-source-layout CS022). What a
module builds on is cmake/PpComms.cmake's PP_CAPABILITY_BELOW_<name> table, read here, so the two cannot drift. The
links are held by the build itself (a module linking a pp_* target above it fails its configure). An include in angle
brackets is held to the same rules when its first folder is a module, pp-cpp-core or the network: modules/ is on every
module's include path, so it compiles just as well.

The two halves (pp-specs programs/dependency-graph DG011): the records build on nothing of the realtime half, and the
realtime half on nothing of the records, their tests with them. Two modules join them, and they alone include both
(JOIN): calls_binding, of calls its vocabulary and its ports and never calls/hub/, so that no rule of a call moves there;
and voice_binding, messaging's voice on pp-cpp-media's devices, of messaging its voice/ alone. Their tests may include more.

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
# pp-cpp-media's include folder.
MEDIA = "media"
BINDING = {"net_binding", "peer_rpc", "live"}
LISTS = {"mesh-types"}
# A mesh header a module may include by name (CT005): one word with no behaviour, the same in every module that has it.
SHARED_WORDS = {"mesh/types/MediaChannel.h": {"calls"}}
# The one header of core/product/ a module may include, by name: the host's mesh settings as values, which the app hands
# to the modules that run on its mesh (pp-specs programs/dependency-graph DG008, 2.4). The rest of product/ is the apps'.
HOST_SETTINGS = {"core/product/MeshConfig.h": {"live", "messaging", "calls"}}

# The parts' owner's key, and the files that count as headers for it. Its own file aside, no header includes it, by
# whatever path (beside it, with ..).
OWNER_KEY = "delivery/hub/OwnerKey.h"
HEADER = (".h", ".hh", ".hpp", ".hxx", ".inc", ".inl", ".ipp")


REALTIME = {"live", "calls"}
# Knows both halves, and is part of neither: what each may include of the module whose ports it answers, tests left out.
JOIN = {
    "calls_binding": ("calls", re.compile(r"^calls/(?!hub/)"), "of calls it takes the vocabulary and the ports alone"),
    "voice_binding": ("messaging", re.compile(r"^messaging/(voice|types)/"), "of messaging it takes voice/ alone"),
}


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


def on_media() -> set[str]:
    """The modules that may include pp-cpp-media: some of the realtime half and of what joins the halves, no other."""
    named = re.search(r"^set\(PP_COMMS_ON_MEDIA\s+([^)]*)\)", (ROOT / "cmake" / "PpComms.cmake").read_text(encoding="utf-8"), re.M)
    if not named:
        sys.exit("cmake/PpComms.cmake: no PP_COMMS_ON_MEDIA")
    modules = set(named.group(1).split())
    if other := sorted(modules - REALTIME - set(JOIN)):
        sys.exit(f"cmake/PpComms.cmake: PP_COMMS_ON_MEDIA names {', '.join(other)}: the records build on nothing of media")
    return modules


def across_the_halves(table: dict[str, set[str]]) -> list[str]:
    """What the table may not say: a half on the other half, or any module, a joining one too, on a joining one."""
    records = set(table) - REALTIME - set(JOIN)
    wrong = []
    for one in sorted(table):
        other = set() if one in JOIN else records if one in REALTIME else REALTIME
        if on := sorted(table[one] & (other | set(JOIN))):
            wrong.append(f"{one} is said to build on {', '.join(on)}")
    return wrong


def includes_of(text: str, modules: set[str]) -> list[str]:
    """The includes of `text` the rules hold: every quoted one, and one in <…> whose first folder is one of ours."""
    ours = modules | NETWORK | {"core", MEDIA}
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
        ("tools/lab/Bed.hpp", key, True),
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
        ('#include <media/a.h>\n#include "media/types/b.h"', ["media/types/b.h", "media/a.h"]),
        ("#include <vector>\n#include <gtest/gtest.h>\n#include <contents/a.h>", []),
        ("// #include <content/a.h>", []),
    ):
        got = includes_of(text, {"content"})
        if got != want:
            print(f"FAIL: {text!r} is held to {got}, not {want}")
            wrong = 1
    table = below()
    if across_the_halves(table):
        print(f"FAIL: the table as it is: {across_the_halves(table)}")
        wrong = 1
    joining = sorted(JOIN)
    for one, on in (
        ("messaging", "live"),
        ("net_binding", "live"),
        ("content", "calls"),
        ("calls", "content"),
        ("live", "conversation"),
        *((one, on) for one in ("messaging", "calls", "live") for on in joining),
        *((one, on) for one in joining for on in joining if one != on),
    ):
        if across_the_halves(table | {one: table[one] | {on}}) != [f"{one} is said to build on {on}"]:
            print(f"FAIL: a table that says {one} builds on {on} is let through")
            wrong = 1
    if not wrong:
        print("module edges self-test: ok")
    return wrong


def main() -> int:
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    table = below()
    modules = set(table)
    if across := across_the_halves(table):
        sys.exit("cmake/PpComms.cmake: " + "; ".join(across) + ": neither half builds on the other, and nothing on what joins them")
    media_users = on_media()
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
            wrong.append(f"{rel}: {own} includes <{header}> (SDL is pp-cpp-media's: reach the platform through media)")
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
            if top == MEDIA:
                if own not in media_users:
                    wrong.append(f"{rel}: {own} includes {header} (it is not on pp-cpp-media: PP_COMMS_ON_MEDIA)")
                continue
            if top in modules:
                if top not in allowed:
                    wrong.append(f"{rel}: {own} includes {header} ({top} is not below {own})")
                elif own in JOIN and top == JOIN[own][0] and not JOIN[own][1].match(header) and "/tests/" not in rel:
                    wrong.append(f"{rel}: {own} includes {header} ({JOIN[own][2]})")
                continue
            if top == "core":
                folder = rest.split("/", 1)[0]
                if own in HOST_SETTINGS.get(header, set()):
                    continue
                if not any(folder in CORE[c] for c in allowed if c in CORE):
                    wrong.append(f"{rel}: {own} includes {header} (core/{folder} is not below {own})")
                continue
            wrong.append(f"{rel}: {own} includes {header} (not a module, pp-cpp-core, pp-cpp-media or a pinned library)")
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
