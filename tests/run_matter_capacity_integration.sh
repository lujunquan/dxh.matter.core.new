#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Real 255-dynamic-endpoint integration harness runner (host/macOS entry).
#
# It builds the standalone GN target //tests/matter_capacity_integration:
#   dxh-matter-capacity-harness
# (the connectedhomeip stack is started in-process; no controller/chip-tool),
# then runs two processes against the same SQLite StateStore file:
#
#   fresh    creates 255 mixed heaviest-profile dynamic endpoints via
#            MatterRuntime::ApplySnapshot(), verifies Descriptor/BDBI/PartsList,
#            rejects the 256th, removes/re-adds and persists the publication rows;
#   restart  is a new process: loads the publication rows, calls
#            BridgeEndpointManager::RestoreEndpointPublication for each row and
#            replays the snapshot; stableUid -> endpointId must be unchanged.
#
# Usage:
#   tests/run_matter_capacity_integration.sh
#   DXH_OUT_DIR=out/debug tests/run_matter_capacity_integration.sh
#
# Prerequisites: the normal build toolchain (see scripts/build.sh). The build
# uses scripts/build.sh's own SDK activation, so no manual env source is needed.
#
# This is NOT a Gate 5 acceptance: it is a host/macOS in-process verification.
# Linux ARM, chip-tool/Apple Home/Google controller acceptance, subscriptions
# over a session, memory/flash/CPU/long-soak measurements remain unverified.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${DXH_OUT_DIR:-${ROOT}/out/debug}"
BIN="${OUT_DIR}/dxh-matter-capacity-harness"
LOGDIR="${DXH_CAPACITY_LOGDIR:-${ROOT}/out/capacity-integration}"

mkdir -p "${LOGDIR}"

echo "== building dxh-matter-capacity-harness =="
"${ROOT}/scripts/build.sh" dxh-matter-capacity-harness

if [[ ! -x "${BIN}" ]]; then
    echo "error: harness binary not found at ${BIN}" >&2
    exit 1
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/dxh-capacity.XXXXXX")"
DB="${WORK}/state.db"
KVS="${WORK}/chip.kvs"
FRESH_LOG="${LOGDIR}/fresh.log"
RESTART_LOG="${LOGDIR}/restart.log"

# The chip Linux app binds the operational TCP/UDP port CHIP_PORT (5540) in
# Server::Init. CHIP_DEVICE_ENABLE_PORT_PARAMS is 0 in this build, so
# --secured-device-port is not available: another running dxh-matter-bridge
# holds the port and the harness cannot start. Wait briefly for it to be free.
wait_for_chip_port() {
    local attempt=0
    while [[ ${attempt} -lt 180 ]]; do
        if ! lsof -nP -iTCP:5540 -sTCP:LISTEN -t >/dev/null 2>&1; then
            return 0
        fi
        if (( attempt % 15 == 0 )); then
            echo "waiting for TCP 5540 to be free (another dxh-matter-bridge is running)..."
        fi
        sleep 1
        attempt=$((attempt + 1))
    done
    echo "warning: TCP 5540 is still in use after ${attempt}s; the chip stack will fail to start" >&2
    return 1
}

wait_for_chip_port || true

echo
echo "== fresh process: 255 endpoints, 256th reject, PartsList, reads/writes, StateStore save =="
echo "work dir: ${WORK}"
set +e
DXH_CAPACITY_DB="${DB}" DXH_CAPACITY_PHASE=fresh \
    "${BIN}" --discriminator 1234 --passcode 20202021 --KVS "${KVS}" >"${FRESH_LOG}" 2>&1
FRESH_RC=$?
set -e
tail -n 25 "${FRESH_LOG}"
echo "fresh exit code: ${FRESH_RC} (full log: ${FRESH_LOG})"
if [[ ${FRESH_RC} -ne 0 ]] || ! grep -q "RESULT: .*failures=0" "${FRESH_LOG}"; then
    echo "error: fresh capacity phase failed" >&2
    grep -a "^FAIL\|RESULT:" "${FRESH_LOG}" | tail -n 30 >&2 || true
    exit 1
fi
if [[ ! -s "${DB}" ]]; then
    echo "error: StateStore DB was not created at ${DB}" >&2
    exit 1
fi

wait_for_chip_port || true

echo
echo "== restart process: load StateStore rows, RestoreEndpointPublication, replay snapshot =="
set +e
DXH_CAPACITY_DB="${DB}" DXH_CAPACITY_PHASE=restart \
    "${BIN}" --discriminator 1234 --passcode 20202021 --KVS "${KVS}" >"${RESTART_LOG}" 2>&1
RESTART_RC=$?
set -e
tail -n 25 "${RESTART_LOG}"
echo "restart exit code: ${RESTART_RC} (full log: ${RESTART_LOG})"
if [[ ${RESTART_RC} -ne 0 ]] || ! grep -q "RESULT: .*failures=0" "${RESTART_LOG}"; then
    echo "error: restart capacity phase failed" >&2
    grep -a "^FAIL\|RESULT:" "${RESTART_LOG}" | tail -n 30 >&2 || true
    exit 1
fi

echo
echo "== capacity integration harness PASS =="
echo "fresh log:   ${FRESH_LOG}"
echo "restart log: ${RESTART_LOG}"
echo "state db:    ${DB}"
grep -a "^\[capacity\]" "${FRESH_LOG}" | tail -n 12
grep -a "^\[capacity\]" "${RESTART_LOG}" | tail -n 12
