#!/usr/bin/env bash
# Run comms' lab: tools/lab/run.sh <pp-comms-lab-node> [--old-node <older pp-comms-lab-node>] [--repeat N] [scenario ...]
# (all when none named). Its machinery is pp-cpp-amp's (tools/lab there: the container, netlab.py, labnode.py): LAB_LIB,
# by default the copy a build fetched (BUILD_DIR, default build/: _deps/pp_cpp_amp-src/tools/lab). Needs Docker. Logs,
# the call-control inboxes and summary.json: LAB_OUT (./lab-out).
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "${here}/../.." && pwd)"
lib="${LAB_LIB:-${BUILD_DIR:-${repo}/build}/_deps/pp_cpp_amp-src/tools/lab}"
if [ ! -f "${lib}/netlab.py" ]; then
  echo "no netlab.py in ${lib}: configure the build first, or set LAB_LIB to pp-cpp-amp's tools/lab" >&2
  exit 2
fi
lib="$(realpath "${lib}")"
node="$(realpath "$1")"
shift
mounts=(-v "${node}:/lab/bin/node:ro")
args=(--node /lab/bin/node)
if [ "${1:-}" = "--old-node" ]; then
  mounts+=(-v "$(realpath "$2"):/lab/bin/old-node:ro")
  args+=(--old-node /lab/bin/old-node)
  shift 2
fi
base="${LAB_BASE_IMAGE:-$(. /etc/os-release && echo "${ID}:${VERSION_ID}")}"
docker build -q -t pp-lab --build-arg "BASE=${base}" "${lib}" >/dev/null
# Comms' layer: the libraries the node links that the base image lacks.
docker build -q -t pp-comms-lab "${here}" >/dev/null
out="${LAB_OUT:-${PWD}/lab-out}"
mkdir -p "${out}"
exec docker run --rm --privileged -e PYTHONPATH=/lab/lib:/lab/tools "${mounts[@]}" \
  -v "${lib}:/lab/lib:ro" -v "${here}:/lab/tools:ro" -v "${out}:/lab/out" \
  pp-comms-lab "${args[@]}" --out /lab/out "$@"
