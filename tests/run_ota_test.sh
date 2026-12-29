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

# OpenSSL discovery mirrors tests/run_host_tests.sh:
# explicit OPENSSL_PREFIX > pkg-config > common Homebrew / system prefixes.
OPENSSL_FLAGS=""
if [[ -n "${OPENSSL_PREFIX:-}" ]]; then
    if [[ -f "${OPENSSL_PREFIX}/include/openssl/evp.h" ]]; then
        OPENSSL_FLAGS="-I${OPENSSL_PREFIX}/include -L${OPENSSL_PREFIX}/lib -Wl,-rpath,${OPENSSL_PREFIX}/lib"
    else
        echo "warning: OPENSSL_PREFIX='${OPENSSL_PREFIX}' has no include/openssl/evp.h; trying other paths" >&2
    fi
fi
if [[ -z "${OPENSSL_FLAGS}" ]] && command -v pkg-config >/dev/null 2>&1 && pkg-config --exists libcrypto 2>/dev/null; then
    OPENSSL_FLAGS="$(pkg-config --cflags --libs libcrypto)"
fi
if [[ -z "${OPENSSL_FLAGS}" ]]; then
    for prefix in \
        /opt/homebrew/opt/openssl \
        /opt/homebrew/opt/openssl@3 \
        /usr/local/opt/openssl \
        /usr/local/opt/openssl@3 \
        /usr/local \
        /usr; do
        if [[ -f "${prefix}/include/openssl/evp.h" ]]; then
            OPENSSL_FLAGS="-I${prefix}/include -L${prefix}/lib -Wl,-rpath,${prefix}/lib"
            break
        fi
    done
fi
if [[ -z "${OPENSSL_FLAGS}" ]]; then
    echo "No OpenSSL prefix detected; trying default include/library search path (-lcrypto)."
fi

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
    ${OPENSSL_FLAGS} \
    -lcrypto \
    -o "${BINARY}"; then
    echo "error: OTA tests could not be compiled; install OpenSSL libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi

"${BINARY}"