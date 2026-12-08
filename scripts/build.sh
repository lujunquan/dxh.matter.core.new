#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Builds the DUWI Matter bridge against the linked connectedhomeip checkout.
#
# Usage:
#   scripts/build.sh                 # test build -> out/debug
#   DXH_ENV=prod scripts/build.sh    # production build -> out/prod
#   scripts/build.sh --clean         # remove the output dir first
#   DXH_OUT_DIR=out/asan DXH_GN_ARGS='is_asan=true' scripts/build.sh
#
# DXH_ENV selects config/env/<env>/CHIPProjectAppConfig.h (test|prod).
# Extra arguments are forwarded to ninja.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

DXH_ENV="${DXH_ENV:-test}"
case "${DXH_ENV}" in
test | prod) ;;
*)
    echo "error: DXH_ENV must be 'test' or 'prod' (got '${DXH_ENV}')" >&2
    exit 1
    ;;
esac

# Keep the historical out/debug path for the default test build so existing
# VS Code/clangd setup keeps working.
if [[ "${DXH_ENV}" == "test" ]]; then
    DEFAULT_OUT_DIR="out/debug"
else
    DEFAULT_OUT_DIR="out/${DXH_ENV}"
fi
OUT_DIR="${DXH_OUT_DIR:-${DEFAULT_OUT_DIR}}"

CLEAN=0
NINJA_ARGS=()
for arg in "$@"; do
    case "${arg}" in
    --clean)
        CLEAN=1
        ;;
    *)
        NINJA_ARGS+=("${arg}")
        ;;
    esac
done

"${ROOT}/scripts/setup.sh"

SDK_ROOT="$(cd "${ROOT}/third_party/connectedhomeip" && pwd -P)"

# Provides gn, ninja, zap and the host toolchain used by the Matter build.
# activate.sh is not nounset-safe, so relax `set -u` while sourcing it.
# It also runs `git submodule status` relative to the current directory, so
# enter the SDK first and return to the project afterwards.
cd "${SDK_ROOT}"
set +u
# shellcheck disable=SC1090
source "${SDK_ROOT}/scripts/activate.sh" >/dev/null
set -u

cd "${ROOT}"

if [[ "${CLEAN}" -eq 1 ]]; then
    rm -rf "${OUT_DIR}"
fi

# GN evaluates default_args before command-line overrides, so the config header
# path cannot be derived from DXH_ENV inside args.gni. Pass it explicitly here.
CONFIG_HEADER="<env/${DXH_ENV}/CHIPProjectAppConfig.h>"
GN_ARGS=("--args=chip_device_project_config_include=\"${CONFIG_HEADER}\" chip_project_config_include=\"${CONFIG_HEADER}\" ${DXH_GN_ARGS:-}")

echo "Environment: ${DXH_ENV} (config/env/${DXH_ENV}) -> ${OUT_DIR}"
# Keep compile_commands.json fresh so clangd resolves the CHIP include paths
# (and the selected config header) instead of falling back to its heuristics.
gn gen "${OUT_DIR}" --export-compile-commands ${GN_ARGS[@]+"${GN_ARGS[@]}"}
ninja -C "${OUT_DIR}" ${NINJA_ARGS[@]+"${NINJA_ARGS[@]}"}

# Darwin's linker does not embed DWARF into the executable, so lldb (and thus
# VS Code / CodeLLDB) cannot resolve source-line breakpoints unless a companion
# .dSYM sits next to the binary. Ninja keeps the object files around, so this
# step is cheap and idempotent. ELF platforms need no equivalent.
if [[ "$(uname -s)" == "Darwin" && -f "${OUT_DIR}/dxh-matter-bridge" ]]; then
    if ! dsymutil "${OUT_DIR}/dxh-matter-bridge" -o "${OUT_DIR}/dxh-matter-bridge.dSYM"; then
        echo "warning: dsymutil failed; source-line breakpoints may not resolve" >&2
    fi
fi

echo
echo "Built: ${ROOT}/${OUT_DIR}/dxh-matter-bridge"