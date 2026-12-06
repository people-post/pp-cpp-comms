#!/usr/bin/env bash
# OS #ifdefs stay in the platform backends: no module's portable file uses one. The backends are the files named
# *_{Win32,Posix,Darwin,Linux,Android,Ios,Apple,Default}.* beside the code they serve (pp-dude
# docs/architecture/PLATFORM_CODE.md). Tests are not checked.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
if ! command -v rg >/dev/null 2>&1; then
  echo "FAIL: ripgrep (rg) is required for check_platform_ifdefs.sh"
  exit 1
fi

# Matches `#if defined(_WIN32)` and `#ifdef __APPLE__` / `#ifndef TARGET_OS_IPHONE`.
PATTERN_DEFINED='#if(ndef)?[[:space:]]+defined[[:space:]]*\([[:space:]]*(_WIN32|WIN32|__APPLE__|__linux__|__ANDROID__|TARGET_OS_IPHONE)'
PATTERN_IFDEF='#ifn?def[[:space:]]+(_WIN32|WIN32|__APPLE__|__linux__|__ANDROID__|TARGET_OS_IPHONE)'
BACKENDS=(--glob '!*_Win32.*' --glob '!*_Posix.*' --glob '!*_Darwin.*' --glob '!*_Linux.*' --glob '!*_Android.*'
          --glob '!*_Ios.*' --glob '!*_Apple.*' --glob '!*_Default.*' --glob '!**/tests/**')
FAIL=0
TREES=(modules)
for tree in "${TREES[@]}"; do
  if rg -q -e "$PATTERN_DEFINED" -e "$PATTERN_IFDEF" "$tree" "${BACKENDS[@]}" 2>/dev/null; then
    echo "FAIL: $tree's portable files use OS #ifdefs"
    rg -n -e "$PATTERN_DEFINED" -e "$PATTERN_IFDEF" "$tree" "${BACKENDS[@]}" || true
    FAIL=1
  fi
done
if [[ "$FAIL" -ne 0 ]]; then
  echo "Move OS-specific code to a *_{Win32,Posix,Darwin,Linux,Android,Ios,Apple,Default} backend beside the module."
  exit 1
fi
echo "OK: platform ifdef locations"
