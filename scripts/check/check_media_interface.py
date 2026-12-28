#!/usr/bin/env python3
"""What this repository includes of pp-cpp-media is its public surface: its types/, what its src/media/interface.txt
names, and from tests and the lab alone its testing/ and that file's [testing] section. Anything else of it may change
without notice, and would break here at a pin.

Usage: scripts/check/check_media_interface.py <pp-cpp-media's source tree at its pin>
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (".h", ".hpp", ".cpp", ".cc", ".mm")
INCLUDE = re.compile(r'^\s*#\s*(?:include|import)\s*["<]media/([^">]+)[">]', re.M)


def for_tests(rel: str) -> bool:
    return rel.startswith("tools/") or bool({"tests", "testing"} & set(rel.split("/")))


def main() -> int:
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    interface = Path(sys.argv[1]) / "src" / "media" / "interface.txt"
    if not interface.is_file():
        sys.exit(f"{interface}: no such file (pp-cpp-media's source tree?)")
    named: dict[str, str] = {}
    section = ""
    for raw in interface.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if line.startswith("["):
            section = line
        elif line:
            named[line] = section
    files = subprocess.run(["git", "ls-files", "modules", "tools"], cwd=ROOT, check=True, capture_output=True, text=True).stdout.splitlines()
    seen, wrong = 0, []
    for rel in files:
        if not rel.endswith(SOURCE):
            continue
        for header in INCLUDE.findall((ROOT / rel).read_text(encoding="utf-8", errors="ignore")):
            seen += 1
            if header.startswith("testing/") or named.get(header) == "[testing]":
                if not for_tests(rel):
                    wrong.append(f"{rel}: media/{header} (pp-cpp-media has it for tests alone)")
            elif not header.startswith("types/") and header not in named:
                wrong.append(f"{rel}: media/{header} is not in pp-cpp-media's interface.txt")
    for line in wrong:
        print(f"FAIL: {line}")
    if not seen:
        print("FAIL: no include of media/ found (its modules moved?)")
        return 1
    if not wrong:
        print(f"media's interface: ok ({seen} includes)")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
