#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Standalone host-only test for the v2 composition-root first phase's durable
# endpoint publication seam: HostRuntime::LoadEndpointPublications /
# SaveEndpointPublication / SetEndpointPublicationActive, and the
# publication -> EndpointIdAllocator recovery order that
# BridgeEndpointManager::RestoreEndpointPublication + AddDevice rely on.
#
# SDK-free; needs sqlite3 and OpenSSL libssl+libcrypto (like the HostRuntime
# suite) because HostRuntime/CloudApi/HostConfig sources are linked.
#
# This file is intentionally NOT wired into tests/run_host_tests.sh (owned by
# the test engineer); run it directly as an independent suite:
#
#   tests/run_endpoint_publication_recovery_test.sh
#   CXX=clang++ OPENSSL_PREFIX=/opt/homebrew/opt/openssl tests/run_endpoint_publication_recovery_test.sh
#   SQLITE_PREFIX=/opt/homebrew/opt/sqlite tests/run_endpoint_publication_recovery_test.sh
#
# Exit code: 0 = all checks passed, non-zero = compile/check failure.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-c++}"
OUT_DIR="${DXH_TEST_OUT_DIR:-${ROOT}/out/tests}"
BINARY="${OUT_DIR}/dxh-endpoint-publication-recovery-tests"

mkdir -p "${OUT_DIR}"

# OpenSSL discovery: same order as tests/run_host_tests.sh.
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

# sqlite3 discovery: same order as tests/run_host_tests.sh.
SQLITE_FLAGS=""
if [[ -n "${SQLITE_PREFIX:-}" ]] && [[ -f "${SQLITE_PREFIX}/include/sqlite3.h" ]]; then
    SQLITE_FLAGS="-I${SQLITE_PREFIX}/include -L${SQLITE_PREFIX}/lib -Wl,-rpath,${SQLITE_PREFIX}/lib"
fi
if [[ -z "${SQLITE_FLAGS}" ]] && command -v pkg-config >/dev/null 2>&1 && pkg-config --exists sqlite3 2>/dev/null; then
    SQLITE_FLAGS="$(pkg-config --cflags --libs sqlite3)"
fi
if [[ -z "${SQLITE_FLAGS}" ]]; then
    for prefix in /opt/homebrew/opt/sqlite /usr/local/opt/sqlite /opt/homebrew/opt/sqlite@3 /usr/local/opt/sqlite@3 /usr/local /usr; do
        if [[ -f "${prefix}/include/sqlite3.h" ]]; then
            SQLITE_FLAGS="-I${prefix}/include -L${prefix}/lib -Wl,-rpath,${prefix}/lib"
            break
        fi
    done
fi
if [[ -z "${SQLITE_FLAGS}" ]]; then
    echo "No SQLite prefix detected; trying default include/library search path (-lsqlite3)."
fi

echo "Compiling endpoint publication recovery tests with ${CXX}"
# shellcheck disable=SC2086 # OPENSSL_FLAGS/SQLITE_FLAGS are controlled flag strings
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_endpoint_publication_recovery.cpp" \
    "${ROOT}/src/host/HostRuntime.cpp" \
    "${ROOT}/src/host/MqttCloudService.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    "${ROOT}/src/duwi/MqttClient.cpp" \
    "${ROOT}/src/duwi/MqttCodec.cpp" \
    "${ROOT}/src/duwi/Mqtt.cpp" \
    "${ROOT}/src/host/DeviceCommandBuilder.cpp" \
    "${ROOT}/src/host/RpsClient.cpp" \
    "${ROOT}/src/duwi/WebSocketClient.cpp" \
    "${ROOT}/src/host/LanUdpService.cpp" \
    "${ROOT}/src/duwi/UdpPackage.cpp" \
    "${ROOT}/src/host/EntityCatalog.cpp" \
    "${ROOT}/src/host/StateStore.cpp" \
    "${ROOT}/src/host/DeviceStateMapper.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/model/UnitConversions.cpp" \
    "${ROOT}/src/model/ProfileValidation.cpp" \
    "${ROOT}/src/platform/SecureRandom.cpp" \
    "${ROOT}/src/platform/HostConfig.cpp" \
    "${ROOT}/src/platform/AppConfig.cpp" \
    "${ROOT}/src/duwi/CloudApi.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/duwi/Signatures.cpp" \
    "${ROOT}/src/duwi/Json.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    "${ROOT}/src/bridge/EndpointIdAllocator.cpp" \
    ${OPENSSL_FLAGS} \
    ${SQLITE_FLAGS} \
    -lsqlite3 -lssl -lcrypto -pthread \
    -o "${BINARY}"; then
    echo "error: endpoint publication recovery tests could not be compiled; install OpenSSL + sqlite3 dev headers or set OPENSSL_PREFIX/SQLITE_PREFIX." >&2
    exit 1
fi

"${BINARY}"