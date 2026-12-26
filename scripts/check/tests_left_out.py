#!/usr/bin/env python3
"""Which modules' tests a pull request may leave out: those that build on nothing it changes.

A module's tests can only be reached by a change to the module or to one below it. What a module builds on is
cmake/PpComms.cmake's PP_CAPABILITY_BELOW_<name> table, which check_module_edges.py holds every include to (tests
included) and the build every link. So: the modules changed, and every module with one of them below it, run their tests;
the rest are left out (pp-specs programs/dependency-graph DG011). A file outside modules/<name>/ (pins, the build, scripts,
tools) reaches everything: nothing is left out. Documents reach nothing, as the workflow's `changes` job has it, and
neither does the release commit's change of the root CMakeLists.txt, its project() VERSION lines alone. Tests with no
module's label always run.

Usage: tests_left_out.py < changed files    prints a regular expression of CTest labels, or nothing. A file a line, as
                                            JSON: GitHub's filename, previous_filename (one that moved) and patch
       tests_left_out.py --self-test        checks the rule on the table as it is
"""

from __future__ import annotations

import json
import re
import sys

from check_module_edges import below

# GitHub lists at most this many files of a pull request: with as many, some may be missing.
MOST_LISTED = 3000


VERSION = re.compile(r"(?<=project\(pp-cpp-comms VERSION )\d+\.\d+\.\d+(?= )")


def only_the_version(patch: str) -> bool:
    """The lines `patch` takes out are the ones it puts in, but for the number in project(pp-cpp-comms VERSION …)."""
    lines = patch.splitlines()
    gone = [line[1:] for line in lines if line.startswith("-")]
    come = [line[1:] for line in lines if line.startswith("+")]
    if not gone or not all(VERSION.search(line) for line in gone + come):
        return False
    return [VERSION.sub("", line) for line in gone] == [VERSION.sub("", line) for line in come]


def names_of(files: list[dict]) -> list[str]:
    """The paths of GitHub's `files`, both of one that moved; not the root CMakeLists.txt when only its version changed."""
    paths: list[str] = []
    for one in files:
        if one["filename"] == "CMakeLists.txt" and only_the_version(one.get("patch") or ""):
            continue
        paths += [one["filename"]] + ([one["previous_filename"]] if one.get("previous_filename") else [])
    return paths


def is_document(path: str) -> bool:
    return path.endswith(".md") or path.startswith(("docs/", "projects/")) or path == "LICENSE"


def left_out(files: list[str], table: dict[str, set[str]]) -> list[str]:
    """The modules whose tests no file of `files` reaches; none when there are no files, or one is outside a module."""
    changed: set[str] = set()
    for path in files:
        if is_document(path):
            continue
        parts = path.split("/")
        if len(parts) < 3 or parts[0] != "modules" or parts[1] not in table:
            return []
        changed.add(parts[1])
    if not changed:
        return []
    return sorted(m for m in table if m not in changed and not (table[m] & changed))


def left_out_by(listed: list[dict], table: dict[str, set[str]]) -> list[str]:
    """The same for what GitHub listed: none when it may not be all."""
    return [] if len(listed) >= MOST_LISTED else left_out(names_of(listed), table)


def self_test(table: dict[str, set[str]]) -> int:
    modules = set(table)
    wrong: list[str] = []
    for module in sorted(modules):
        for lower in sorted(table[module] & modules):
            if not table[lower] <= table[module]:
                wrong.append(f"{module} builds on {lower} and does not name all that {lower} builds on")

    def expect(what: str, files: list[str], check) -> None:
        out = set(left_out(files, table))
        if not check(out):
            wrong.append(f"{what}: leaves out {sorted(out)}")

    expect("no files", [], lambda out: not out)
    expect("documents alone", ["docs/BUILD.md", "modules/live/docs/a.md"], lambda out: not out)
    expect("a document beside", ["modules/live/README.md", "modules/content/a.cpp"], lambda out: out == {"live", "media", "calls"})
    expect("a move between halves", ["modules/content/a.cpp", "modules/live/a.cpp"], lambda out: "live" not in out)
    for path in ("cmake/PpPins.cmake", "CMakeLists.txt", "scripts/check/x.sh", "tools/lab/x.cpp", "modules/new/x.cpp", "modules/x.cmake"):
        expect(path, ["modules/content/a.cpp", path], lambda out: not out)
    for module in sorted(modules):
        reached = {module} | {m for m in modules if module in table[module] or module in table[m]}
        expect(module, [f"modules/{module}/a.cpp"], lambda out, reached=reached: out == modules - reached)
    was = "-  project(pp-cpp-comms VERSION 0.1.9 LANGUAGES CXX C)"
    now = "+  project(pp-cpp-comms VERSION 0.2.0 LANGUAGES CXX C)"
    context = "@@ -1,3 +1,3 @@ if(X)\n else()\n"
    for what, patch, counts in (
        ("the version", f"{context}{was}\n{now}", False),
        ("the version on two lines", f"{was}\n{now}\n x\n{was}\n{now}", False),
        ("a line beside the version", f"{was}\n{now}\n+set(X 1)", True),
        ("a language with the version", f"{was}\n{now.replace('CXX C', 'CXX C ASM')}", True),
        ("a language alone", f"{was}\n{was.replace('-', '+', 1).replace('CXX C', 'CXX')}", True),
        ("a project() line more", f"{was}\n{now}\n{now}", True),
        ("a project() line gone", was, True),
        ("no patch", None, True),
    ):
        names = names_of([{"filename": "CMakeLists.txt", "patch": patch}])
        if bool(names) != counts:
            wrong.append(f"{what} of the root CMakeLists.txt: {names}")
    one = {"filename": "modules/content/a.cpp"}
    release = {"filename": "CMakeLists.txt", "patch": f"{was}\n{now}"}
    if not left_out_by([one, release], table) or left_out_by([one] * (MOST_LISTED - 1) + [release], table):
        wrong.append("a list cut off: counted after the release commit's file was dropped")
    if names_of([{"filename": "a", "previous_filename": "b"}]) != ["a", "b"]:
        wrong.append("a file that moved: not both names")
    # What DG011 says, in its own words.
    records = modules - {"live", "media", "calls", "calls_binding", "voice_binding"}
    expect("records alone", [f"modules/{m}/a.cpp" for m in records], lambda out: out == {"live", "media", "calls"})
    expect("live alone", ["modules/live/a.cpp"], lambda out: out >= records)
    expect("calls alone", ["modules/calls/a.cpp"], lambda out: out >= records)
    for side in sorted(modules - {"peer_rpc", "account", "messaging", "net_binding", "voice_binding"}):
        expect(f"{side}, which the binding joins", [f"modules/{side}/a.cpp"], lambda out: "calls_binding" not in out)
    for side in ("messaging", "media", "voice_binding"):
        expect(f"{side}, which the voice binding joins", [f"modules/{side}/a.cpp"], lambda out: "voice_binding" not in out)
    expect("media alone", ["modules/media/a.cpp"], lambda out: out == records)
    for line in wrong:
        print(f"FAIL: {line}")
    if not wrong:
        print(f"tests left out: ok ({len(modules)} modules)")
    return 1 if wrong else 0


def main() -> int:
    table = below()
    if sys.argv[1:] == ["--self-test"]:
        return self_test(table)
    listed = [json.loads(line) for line in sys.stdin if line.strip()]
    out = left_out_by(listed, table)
    print(f"^capability:({'|'.join(out)})$" if out else "")
    return 0


if __name__ == "__main__":
    sys.exit(main())
