#!/usr/bin/env bash
# cmake/PpCppAmp.cmake and cmake/PpCppMesh.cmake add pp-cpp-amp and pp-cpp-mesh, which pp-cpp-core added until v3.0.0.
# They are the serving node's files (pp-node, fetched below) byte for byte: an app's module path holds its own,
# pp-cpp-core's, this repo's and the node's cmake/, so whichever copy it loads must be the same file. comms pins no
# node tag (it builds on nothing of the node's), so the node commit compared against is named here; move it when the
# node changes either file (the node first, then this copy and this ref).
#
#   ./scripts/check/check_node_cmake_copies.sh                       # against PP_NODE_REF below (fetched)
#   PP_NODE_DIR=../pp-node ./scripts/check/check_node_cmake_copies.sh   # against a checkout's working tree
set -euo pipefail
cd "$(dirname "$0")/../.."
modules=(PpCppAmp PpCppMesh)
# The node's main, 2026-12-09: the files as the node loads them.
PP_NODE_REF=378d701dffcea742d4b27f3fad745db0dbd1595c

tmp=""
if [ -n "${PP_NODE_DIR:-}" ]; then
  node_file() { cat "${PP_NODE_DIR}/cmake/$1.cmake"; }
  where="${PP_NODE_DIR}"
else
  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' EXIT
  git -C "$tmp" init -q
  git -C "$tmp" -c core.autocrlf=false fetch -q --depth 1 https://github.com/people-post/pp-node.git "${PP_NODE_REF}"
  node_file() { git -C "$tmp" show "FETCH_HEAD:cmake/$1.cmake"; }
  where="pp-node ${PP_NODE_REF:0:7}"
fi

failed=0
for m in "${modules[@]}"; do
  if ! diff -u <(node_file "$m") "cmake/$m.cmake" > /dev/null; then
    echo "FAIL: cmake/$m.cmake differs from ${where}'s:"
    diff -u <(node_file "$m") "cmake/$m.cmake" | head -40 || true
    failed=1
  fi
done
[ "$failed" -eq 0 ] && echo "pp-node cmake copies: ok (${where})"
exit "$failed"
