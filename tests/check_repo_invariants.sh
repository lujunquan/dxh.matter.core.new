#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Cheap repository invariants that must hold before and after the v2
# single-process migration. They complement (not replace) the unit suites:
#
#   * the SDK-free source boundary from AGENTS.md / DESIGN.md §2.2
#   * the two 255 dynamic-endpoint configuration values stay in sync
#   * the committed ZAP data-model inputs are still present
#
# Run from anywhere: tests/check_repo_invariants.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
STATUS=0

pass() { printf 'PASS  %s\n' "$1"; }
fail() { printf 'FAIL  %s\n' "$1"; STATUS=1; }

# --- 1. SDK-free boundary --------------------------------------------------
# DESIGN.md §2.2: src/model, src/duwi, src/host, src/platform (and their
# implementation files) must build and be testable without connectedhomeip.
# src/adapters is still SDK-free in the current layout (AGENTS.md rule 2).
BOUNDARY_PATHS=(
    src/model
    src/duwi
    src/host
    src/platform
    src/adapters
)
EXISTING_BOUNDARY_PATHS=()
for path in "${BOUNDARY_PATHS[@]}"; do
    if [[ -e "${ROOT}/${path}" ]]; then
        EXISTING_BOUNDARY_PATHS+=("${ROOT}/${path}")
    fi
done
if [[ -f "${ROOT}/src/bridge/StableId.h" ]]; then
    EXISTING_BOUNDARY_PATHS+=("${ROOT}/src/bridge/StableId.h")
fi
if [[ -f "${ROOT}/src/bridge/StableId.cpp" ]]; then
    EXISTING_BOUNDARY_PATHS+=("${ROOT}/src/bridge/StableId.cpp")
fi

SDK_INCLUDE_RE='^[[:space:]]*#[[:space:]]*include[[:space:]]*[<"](app|app-common|lib|platform|system|data-model-providers|zap-generated|credentials|inet|setup_payload|transport|ble|crypto|protocols|access|messaging|controller|trace|pw_)/'
if [[ ${#EXISTING_BOUNDARY_PATHS[@]} -eq 0 ]]; then
    fail "SDK-free boundary: no source paths found"
else
    # A quoted include such as "platform/HostConfig.h" may be a project-local
    # header in src/platform/ (legitimately SDK-free). Resolve the include
    # against ./src and the including file's directory first; only unresolved
    # SDK-shaped include paths are treated as violations.
    BOUNDARY_BAD=0
    while IFS= read -r match; do
        [[ -z "${match}" ]] && continue
        file="${match%%:*}"
        rest="${match#*:}"
        rest="${rest#*:}"
        header="$(printf '%s\n' "${rest}" | sed -E 's/^[[:space:]]*#[[:space:]]*include[[:space:]]*[<"]([^>"]+)[>"].*/\1/')"
        if [[ -f "${ROOT}/src/${header}" ]] || [[ -f "$(dirname "${file}")/${header}" ]]; then
            continue
        fi
        printf '%s\n' "${match}"
        BOUNDARY_BAD=1
    done < <(grep -RInE --include='*.h' --include='*.hpp' --include='*.cpp' --include='*.cc' \
        "${SDK_INCLUDE_RE}" "${EXISTING_BOUNDARY_PATHS[@]}" || true)
    if [[ ${BOUNDARY_BAD} -eq 0 ]]; then
        pass "SDK-free boundary: ${#EXISTING_BOUNDARY_PATHS[@]} path(s) contain no SDK includes"
    else
        fail "SDK-free boundary: SDK headers included above"
    fi
fi

# --- 2. Dynamic endpoint count pair ----------------------------------------
CONFIG_HEADER="${ROOT}/config/CHIPProjectAppConfigCommon.h"
ZAP_GN="${ROOT}/zap/BUILD.gn"
if [[ ! -f "${CONFIG_HEADER}" || ! -f "${ZAP_GN}" ]]; then
    fail "dynamic endpoint count: config header or zap/BUILD.gn missing"
else
    APP_COUNT="$(awk '/^#define[[:space:]]+CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT[[:space:]]/ { print $3; exit }' "${CONFIG_HEADER}")"
    ZAP_COUNT="$(grep -oE -- '-DDYNAMIC_ENDPOINT_COUNT=[0-9]+' "${ZAP_GN}" | head -n 1 | cut -d= -f2 || true)"
    if [[ -n "${APP_COUNT}" && "${APP_COUNT}" == "${ZAP_COUNT}" && "${APP_COUNT}" == "255" ]]; then
        pass "dynamic endpoint count: config=${APP_COUNT}, zap=${ZAP_COUNT} (v2 target 255)"
    else
        fail "dynamic endpoint count: config='${APP_COUNT}', zap='${ZAP_COUNT}' (want both 255)"
    fi
fi

# --- 3. Data model inputs present -----------------------------------------
for file in zap/dxh-bridge.zap zap/dxh-bridge.matter; do
    if [[ -s "${ROOT}/${file}" ]]; then
        pass "data model input present: ${file}"
    else
        fail "data model input missing or empty: ${file}"
    fi
done

exit "${STATUS}"