#!/usr/bin/env bash
# Each module configures alone, with only the modules below it (projects/records-off-network R3: a module's floor is
# what its files need). cmake/PpComms.cmake refuses a pp_* name a module's target links that is no target there, so a
# link to a module that is not below it fails here, in this repository, not in a consumer's build of that module.
#
# Usage: scripts/check/check_module_floors.sh [work dir]   (default: a temporary one; the fetched pins are shared)
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
work="${1:-$(mktemp -d)}"
mkdir -p "$work"
modules=$(sed -n 's/^set(PP_COMMS_MODULES \(.*\))$/\1/p' "$root/cmake/PpComms.cmake")
if [[ -z "$modules" ]]; then
  echo "FAIL: no PP_COMMS_MODULES in cmake/PpComms.cmake" >&2
  exit 1
fi
failed=0
for m in $modules; do
  if cmake -S "$root" -B "$work/$m" -G Ninja -DCMAKE_BUILD_TYPE=Release -DPP_CAPABILITIES="$m" \
       -DFETCHCONTENT_BASE_DIR="$work/_deps" >"$work/$m.log" 2>&1; then
    echo "ok: $m"
  else
    echo "FAIL: $m alone does not configure ($work/$m.log):" >&2
    sed -n '/CMake Error/,/^$/p' "$work/$m.log" | head -20 >&2
    failed=1
  fi
done
if [[ $failed -ne 0 ]]; then
  exit 1
fi
echo "module floors: ok ($(wc -w <<<"$modules") modules, each alone)"
