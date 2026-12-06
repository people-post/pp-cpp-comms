#!/usr/bin/env bash
# Guard the owner runners (pp-dude docs/architecture/THREADING.md § Owner runners).
#
# Each component tree on an owner thread has one runner, its root: the only type in the tree that posts, schedules or
# waits. Every other type in the tree is a passive component: it reports through its OwnerOutbox and gets timers from
# it. Tests and their test libraries (tests/, testing/) are exempt.
#
#   modules/calls/hub  runner: CallStack (with its loop: CallsLoop / CallsExecutor / CallsThread); the UI edge
#                      (CallUiBackend) may post to UI.
#   modules/live/hub   no runner (live-sessions LS006): every part is passive; the products' runners host the sessions
#                      they create.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

python3 - "$ROOT" <<'PY'
import re
import sys
from pathlib import Path

root = Path(sys.argv[1])

# tree -> (runner file stems, UI edge stems)
TREES = {
    "modules/calls/hub": ({"CallsThread", "CallsExecutor", "CallsLoop", "CallStack"}, {"CallUiBackend"}),
    "modules/live/hub": (set(), set()),
}

# Owner-thread machinery, and scheduling / waiting on any thread.
FORBIDDEN = re.compile(
    r"\bCallsThread::|\bOwnerTasks\b|\bCallsOwnerExecutor\s*\(|\bLifetime\b(?!::Token|::Alive|\.h)|"
    r"\bAppRuntime::(PostTo|PostToFront|PostToOwnerOrRun|ScheduleOn|ScheduleCoordinatorOneShot|"
    r"CancelCoordinatorTimer|PostWorker\w*|PostCoordinator\w*|RunAndWait)\b|"
    r"\bstd::thread\b|\bsleep_for\b"
)
UI_POST = re.compile(r"\bAppRuntime::PostUI\b")

fail = 0
for tree, (runner, ui_edge) in TREES.items():
    base = root / tree
    if not base.is_dir():
        print(f"FAIL: {tree} is not a folder: update TREES in scripts/check/check_owner_runners.sh")
        fail = 1
        continue
    for path in sorted(base.rglob("*")):
        parts = path.relative_to(base).parts
        if path.suffix not in (".h", ".cpp") or "tests" in parts or "testing" in parts or path.stem in runner:
            continue
        for n, line in enumerate(path.read_text().splitlines(), 1):
            code = line.split("//", 1)[0]
            hit = FORBIDDEN.search(code)
            if not hit and path.stem not in ui_edge:
                hit = UI_POST.search(code)
            if hit:
                print(f"FAIL: {path.relative_to(root)}:{n}: {hit.group(0)} — only the tree's runner posts / schedules / "
                      "waits; report through the component's OwnerOutbox instead")
                fail = 1

if fail:
    sys.exit(1)
print("check_owner_runners: OK")
PY
