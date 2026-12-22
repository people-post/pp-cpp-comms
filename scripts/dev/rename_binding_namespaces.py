#!/usr/bin/env python3
"""The binding modules' namespaces follow their modules (records-off-network R4; pp-specs CS002: `pp::<module>`).

peer_rpc's files leave `pp::delivery` for `pp::peer_rpc`; net_binding's leave `pp::delivery` and `pp::messaging` for
`pp::net_binding`. Each module gets its `types/Names.h` (the names its code reads unqualified, as every module has).
Every renamed file reads its module's names. A qualified name that moved (`delivery::PeerPorts`) takes its new
namespace. The old names of the public headers' declarations (each module's interface.txt) live on for one release as
aliases, one header per public header (`<module>/deprecated/<Header>.h`), which that header includes at its end;
removing them is deleting `deprecated/` and those include lines.

Run once from the repository root; the commit it makes has no hand edits. It is kept for the record:

  python3 scripts/dev/rename_binding_namespaces.py
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MODULES = ROOT / "modules"

# Each module's public headers and the old namespace of each (as before the rename).
PUBLIC = {
    "peer_rpc": {"PeerPort.h": "delivery", "PeerRpc.h": "delivery"},
    "net_binding": {
        "MessagingShellPorts.h": "messaging",
        "HubMeshOwner.h": "messaging",
        "MeshRecordsNetwork.h": "messaging",
        "AmpDirectChatTransport.h": "delivery",
    },
}
OLD = {"peer_rpc": ("delivery",), "net_binding": ("delivery", "messaging")}

NAMES_H = {
    "peer_rpc": """#pragma once
// The names `pp::peer_rpc` code reads unqualified (transitional): pp-cpp-common's and pp-cpp-core's
// (core/types/CommonNames.h), and the modules below it. Each module carries its own, so none depends on an app's
// namespace bridge; qualifying the names (`delivery::Foo`, CS002) can replace these directives module by module later.
#include "core/types/CommonNames.h"
#include "content/types/Names.h"
#include "delivery/types/Names.h"

namespace pp::peer_rpc {
using namespace ::pp::core;
using namespace ::pp::content;
using namespace ::pp::delivery;
} // namespace pp::peer_rpc
""",
    "net_binding": """#pragma once
// The names `pp::net_binding` code reads unqualified (transitional): pp-cpp-common's and pp-cpp-core's
// (core/types/CommonNames.h), and the modules below it. Each module carries its own, so none depends on an app's
// namespace bridge; qualifying the names (`delivery::Foo`, CS002) can replace these directives module by module later.
#include "core/types/CommonNames.h"
#include "messaging/types/Names.h"
#include "peer_rpc/types/Names.h"

namespace pp::net_binding {
using namespace ::pp::core;
using namespace ::pp::content;
using namespace ::pp::delivery;
using namespace ::pp::pricing;
using namespace ::pp::conversation;
using namespace ::pp::account;
using namespace ::pp::media;
using namespace ::pp::messaging;
using namespace ::pp::peer_rpc;
} // namespace pp::net_binding
""",
}

# A top-level declaration of a public header: (kind, name). A forward declaration (`class X;`) names nothing new.
DECL = re.compile(
    r"^(?:(class|struct|enum class|enum)\s+([A-Za-z_]\w*)\b(?!\s*;)"
    r"|using\s+([A-Za-z_]\w*)\s*="
    r"|(?:[\w:<>,\s*&]+?)\s+[*&]?([A-Za-z_]\w*)\s*\()",
    re.M,
)


def module_files(module: str) -> list[Path]:
    root = MODULES / module
    return sorted(p for p in root.rglob("*") if p.suffix in {".h", ".cpp"} and "compat" not in p.parts)


def declared(header: Path, namespace: str) -> list[tuple[str, str]]:
    """The names a public header declares at its namespace's top level, in order: ("type" | "function", name)."""
    text = header.read_text()
    found: list[tuple[str, str]] = []
    depth = 0
    in_ns = False
    for line in text.split("\n"):
        stripped = line.strip()
        if stripped.startswith(f"namespace pp::{namespace} {{"):
            in_ns, depth = True, 0
            continue
        if in_ns and stripped.startswith(f"}} // namespace pp::{namespace}"):
            in_ns = False
            continue
        if not in_ns:
            continue
        if depth == 0 and line and not line[0].isspace() and not stripped.startswith(("//", "/*", "*", "}")):
            m = DECL.match(line)
            if m:
                if m.group(2):
                    found.append(("type", m.group(2)))
                elif m.group(3):
                    found.append(("type", m.group(3)))
                elif m.group(4):
                    found.append(("function", m.group(4)))
        depth += line.count("{") - line.count("}")
    names: list[tuple[str, str]] = []
    for kind, name in found:
        if (kind, name) not in names and ("type", name) not in names:
            names.append((kind, name))
    return names


def alias_header(module: str, old: str, names: list[tuple[str, str]], header: str) -> str:
    lines: list[str] = []
    run: list[str] = []  # consecutive using-declarations, sorted as clang-format sorts them
    for kind, name in names:
        if kind == "type":
            lines += sorted(run) + [f"using {name} = ::pp::{module}::{name};"]
            run = []
        else:
            run.append(f"using ::pp::{module}::{name};")
    body = "\n".join(lines + sorted(run))
    return f"""#pragma once
// Deprecated: the old names of {module}/{header}'s declarations in `pp::{old}`, for one release (records-off-network
// R4; pp-specs CS002: a module's namespace is `pp::<module>`). Write `pp::{module}::…`. This header goes in a later
// release; nothing inside comms uses these names (scripts/check/check_module_edges.py). {header} includes it at its
// end, so the names are there for whoever includes {header}.
#include "{module}/{header}"

namespace pp::{old} {{
{body}
}} // namespace pp::{old}
"""


def main() -> int:
    # The names that move, by old namespace, before any file changes; and each public header's own.
    public = {(m, h): declared(MODULES / m / h, o) for m, hs in PUBLIC.items() for h, o in hs.items()}
    moved: dict[str, dict[str, list[tuple[str, str]]]] = {}
    for module, olds in OLD.items():
        for path in module_files(module):
            if path.suffix != ".h":
                continue
            for old in olds:
                for decl in declared(path, old):
                    moved.setdefault(module, {}).setdefault(old, [])
                    if decl not in moved[module][old]:
                        moved[module][old].append(decl)
    # A moved name the old module also declares would be ambiguous to rewrite: stop instead.
    for module, by_old in moved.items():
        for old, decls in by_old.items():
            for path in (MODULES / old).rglob("*.h"):
                for decl in declared(path, old):
                    if decl in decls or ("type", decl[1]) in decls or ("function", decl[1]) in decls:
                        print(f"{decl[1]}: in both {module} and {old} ({path})", file=sys.stderr)
                        return 1

    for module, olds in OLD.items():
        for path in module_files(module):
            text = path.read_text()
            new = text
            for old in olds:
                new = new.replace(f"namespace pp::{old} {{", f"namespace pp::{module} {{")
                new = new.replace(f"}} // namespace pp::{old}", f"}} // namespace pp::{module}")
                new = new.replace(f'#include "{old}/types/Names.h"', f'#include "{module}/types/Names.h"')
            # One include of the module's names where two old ones were, and one where none was.
            include = f'#include "{module}/types/Names.h"\n'
            first = new.find(include)
            if first != -1:
                new = new[: first + len(include)] + new[first + len(include) :].replace(include, "")
            elif new != text and f"namespace pp::{module} {{" in new:
                lines = new.split("\n")
                at = max((i for i, line in enumerate(lines) if line.startswith(("#include", "#pragma once"))), default=-1)
                lines.insert(at + 1, include.rstrip("\n"))
                new = "\n".join(lines)
            # A qualified name that moved: its new namespace, written as qualified as before.
            for other, by_old in moved.items():
                for old, decls in by_old.items():
                    for _, name in decls:
                        new = re.sub(rf"(?<![\w:])((?:::)?(?:pp::)?){old}::{name}\b", rf"\g<1>{other}::{name}", new)
            if new != text:
                path.write_text(new)

    for module, text in NAMES_H.items():
        (MODULES / module / "types").mkdir(exist_ok=True)
        (MODULES / module / "types" / "Names.h").write_text(text)

    for module, headers in PUBLIC.items():
        (MODULES / module / "deprecated").mkdir(exist_ok=True)
        for header, old in headers.items():
            decls = public[(module, header)]
            (MODULES / module / "deprecated" / header).write_text(alias_header(module, old, decls, header))
            path = MODULES / module / header
            text = path.read_text().rstrip("\n")
            path.write_text(f'{text}\n\n#include "{module}/deprecated/{header}" // the old names, one release\n')
            print(f"{module}/deprecated/{header}: {len(decls)} names")
    return 0


if __name__ == "__main__":
    sys.exit(main())
