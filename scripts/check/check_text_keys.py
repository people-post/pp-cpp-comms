#!/usr/bin/env python3
"""Each module's text keys are declared (pp-dude projects/capability-repos CR015, CR030 step 2).

A module names user-facing text by catalog key; the app's catalogs hold the words, through core's Localized() and
the translator the app installs. A module's text_keys.txt lists the keys it names: what any app built on it must
word. Here, without an app's catalog, this fails when a module passes Localized() a key-shaped literal its list does
not declare. The app checks the rest against its catalog: that the lists' keys exist there, and that the modules name
no catalog key they do not declare. A declared `prefix.*` stands for keys built at run time.

Usage: scripts/check/check_text_keys.py
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MODULES = ROOT / "modules"
SOURCE = {".h", ".hpp", ".cpp", ".cc", ".mm"}
LITERAL = re.compile(r'"((?:[^"\\]|\\.)*)"')
KEY_SHAPE = re.compile(r"^[a-z0-9_]+(?:\.[a-z0-9_]+)+$")
LOCALIZED = re.compile(r"\bLocalized\(")
LIST = "text_keys.txt"


def call_args(text: str, open_paren: int) -> str:
    depth = 0
    i = open_paren
    while i < len(text):
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return text[open_paren : i + 1]
        elif c == '"':
            i += 1
            while i < len(text) and text[i] != '"':
                i += 2 if text[i] == "\\" else 1
        i += 1
    return text[open_paren:]


def declared(module: Path) -> list[str]:
    path = module / LIST
    if not path.exists():
        return []
    lines = (line.split("#", 1)[0].strip() for line in path.read_text(encoding="utf-8").splitlines())
    return [line for line in lines if line]


def covered(key: str, entries: list[str]) -> bool:
    return any(key == e or (e.endswith(".*") and key.startswith(e[:-1])) for e in entries)


def main() -> int:
    failed = False
    total = 0
    for module in sorted(p for p in MODULES.iterdir() if (p / "CMakeLists.txt").is_file()):
        entries = declared(module)
        total += len(entries)
        for path in sorted(module.rglob("*")):
            if path.suffix not in SOURCE or "tests" in path.parts or "testing" in path.parts:
                continue
            text = path.read_text(encoding="utf-8", errors="ignore")
            for match in LOCALIZED.finditer(text):
                for literal in LITERAL.findall(call_args(text, match.end() - 1)):
                    if KEY_SHAPE.match(literal) and not covered(literal, entries):
                        print(f"FAIL: {path.relative_to(ROOT)} passes Localized() {literal}, which "
                              f"{module.name}/{LIST} does not declare")
                        failed = True
    if not failed:
        print(f"text keys: ok ({total} declared)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
