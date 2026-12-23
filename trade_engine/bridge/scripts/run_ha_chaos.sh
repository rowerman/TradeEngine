#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${HA_CHAOS_BUILD_DIR:-${ROOT_DIR}/build-gateway}"

echo "[run_ha_chaos] Building ha_failover_chaos_test in ${BUILD_DIR}"
cmake --build "${BUILD_DIR}" --target ha_failover_chaos_test

echo "[run_ha_chaos] Running HA failover & SIGSTOP/SIGCONT chaos test"
ctest --test-dir "${BUILD_DIR}" -R "^ha_failover_chaos_test$" --output-on-failure --verbose
