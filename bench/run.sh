#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

# Forward flags directly if the caller passed --server/--wrk/etc.
if [[ "${1:-}" == -* ]]; then
  exec python3 "${SCRIPT_DIR}/bench.py" "$@"
fi

SERVER_BIN="${1:-${ROOT_DIR}/build/faststore}"
WRK_BIN="${2-$(command -v wrk || true)}"
NGINX_BIN="${3-$(command -v nginx || command -v /usr/sbin/nginx || true)}"
SIZE="${4:-5G}"
RUNS="${5:-5}"
OUTPUT="${6:-${ROOT_DIR}/bench/RESULTS.md}"

exec python3 "${SCRIPT_DIR}/bench.py" \
  --server "${SERVER_BIN}" \
  --wrk "${WRK_BIN}" \
  --nginx "${NGINX_BIN}" \
  --size "${SIZE}" \
  --runs "${RUNS}" \
  --output "${OUTPUT}"
