#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Host-only tests for the SDK-free part of the phase-1 MatterRuntime wiring:
# EntityRecord -> DeviceDescriptor profile/state mapping.  No connectedhomeip
# headers or SDK build are needed (same toolchain as scripts/test.sh).
#
# This file is deliberately separate from tests/run_host_tests.sh and
# scripts/test.sh: the MatterRuntime work is not part of those fixed runner
# lists yet.
#
# Usage:
#   tests/run_matter_runtime_mapping_test.sh
#   CXX=clang++ tests/run_matter_runtime_mapping_test.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-c++}"
OUT_DIR="${DXH_TEST_OUT_DIR:-${ROOT}/out/tests}"
BINARY="${OUT_DIR}/dxh-matter-runtime-mapping-tests"

mkdir -p "${OUT_DIR}"
echo "Compiling MatterRuntime mapping tests with ${CXX}"
"${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_matter_runtime_mapping.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/model/UnitConversions.cpp" \
    -o "${BINARY}"

"${BINARY}"