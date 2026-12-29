#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Host-only unit tests for the SDK-independent core. No connectedhomeip
# checkout, gn, ninja or CIPD environment is required.
#
# Usage:
#   scripts/test.sh
#   CXX=clang++ scripts/test.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-c++}"
OUT_DIR="${DXH_TEST_OUT_DIR:-${ROOT}/out/tests}"
CORE_BINARY="${OUT_DIR}/dxh-core-tests"
DOMAIN_BINARY="${OUT_DIR}/dxh-domain-tests"
CATALOG_BINARY="${OUT_DIR}/dxh-catalog-tests"
QUEUE_BINARY="${OUT_DIR}/dxh-event-queue-tests"

mkdir -p "${OUT_DIR}"

COMMON_FLAGS=(
    -std=c++17
    -Wall -Wextra -Werror -pedantic
    -I"${ROOT}/src"
)

CORE_SOURCES=(
    "${ROOT}/tests/test_core.cpp"
    "${ROOT}/src/adapters/MockDeviceAdapter.cpp"
    "${ROOT}/src/bridge/StableId.cpp"
)

DOMAIN_SOURCES=(
    "${ROOT}/tests/test_domain.cpp"
    "${ROOT}/src/bridge/EndpointIdAllocator.cpp"
    "${ROOT}/src/model/EntityTypes.cpp"
    "${ROOT}/src/model/UnitConversions.cpp"
)

CATALOG_SOURCES=(
    "${ROOT}/tests/test_catalog.cpp"
    "${ROOT}/src/host/EntityCatalog.cpp"
    "${ROOT}/src/model/EntityTypes.cpp"
    "${ROOT}/src/model/ProfileValidation.cpp"
    "${ROOT}/src/model/UnitConversions.cpp"
)

QUEUE_SOURCES=(
    "${ROOT}/tests/test_event_queue.cpp"
    "${ROOT}/src/host/EventQueue.cpp"
)

echo "Compiling core tests with ${CXX}"
"${CXX}" \
    "${COMMON_FLAGS[@]}" \
    "${CORE_SOURCES[@]}" \
    -o "${CORE_BINARY}"

"${CORE_BINARY}"

echo "Compiling domain tests with ${CXX}"
"${CXX}" \
    "${COMMON_FLAGS[@]}" \
    "${DOMAIN_SOURCES[@]}" \
    -o "${DOMAIN_BINARY}"

"${DOMAIN_BINARY}"

echo "Compiling catalog tests with ${CXX}"
"${CXX}" \
    "${COMMON_FLAGS[@]}" \
    "${CATALOG_SOURCES[@]}" \
    -o "${CATALOG_BINARY}"

"${CATALOG_BINARY}"

echo "Compiling event queue tests with ${CXX}"
"${CXX}" \
    "${COMMON_FLAGS[@]}" \
    "${QUEUE_SOURCES[@]}" \
    -o "${QUEUE_BINARY}"

"${QUEUE_BINARY}"
