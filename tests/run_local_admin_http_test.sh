#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Host-only unit tests for the local admin HTTP server (SDK-independent).
# Not wired into tests/run_host_tests.sh on purpose; run directly:
#   tests/run_local_admin_http_test.sh
#   CXX=clang++ DXH_TEST_OUT_DIR=/tmp/dxh-admin-tests tests/run_local_admin_http_test.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-c++}"
OUT_DIR="${DXH_TEST_OUT_DIR:-${ROOT}/out/tests}"
BINARY="${OUT_DIR}/dxh-local-admin-http-tests"

mkdir -p "${OUT_DIR}"

echo "Compiling local admin HTTP tests with ${CXX}"
"${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_local_admin_http.cpp" \
    "${ROOT}/src/app/LocalAdminHttp.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    -pthread \
    -o "${BINARY}"

"${BINARY}"
