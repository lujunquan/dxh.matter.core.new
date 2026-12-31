#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Host-only tests for the SDK-independent single-binary OTA module
# (src/platform/OtaManifest.* + OtaInstaller.*): manifest/digest and Ed25519
# trust policy, staging, corrupt/truncated images, atomic activation,
# rollback, boot recovery, and fork-based power-loss fault injection.
#
# Usage:
#   tests/run_ota_test.sh
#   CXX=clang++ tests/run_ota_test.sh
#   OPENSSL_PREFIX=/opt/homebrew/opt/openssl tests/run_ota_test.sh
#   DXH_TEST_OUT_DIR=/tmp/dxh-tests tests/run_ota_test.sh
#
# Exit code: 0 = all checks passed, non-zero = compile/check failure.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-c++}"
OUT_DIR="${DXH_TEST_OUT_DIR:-${ROOT}/out/tests}"
BINARY="${OUT_DIR}/dxh-ota-tests"

mkdir -p "${OUT_DIR}"

source "${ROOT}/tests/lib/common.sh"

# OpenSSL discovery mirrors tests/run_host_tests.sh:
# explicit OPENSSL_PREFIX > pkg-config > common Homebrew / system prefixes.
dxh_detect_openssl

echo "Compiling OTA tests with ${CXX}"
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_ota.cpp" \
    "${ROOT}/src/platform/OtaManifest.cpp" \
    "${ROOT}/src/platform/OtaInstaller.cpp" \
    "${ROOT}/src/platform/OtaBootGate.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    ${OPENSSL_FLAGS} \
    -lcrypto \
    -o "${BINARY}"; then
    echo "error: OTA tests could not be compiled; install OpenSSL libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi

"${BINARY}"