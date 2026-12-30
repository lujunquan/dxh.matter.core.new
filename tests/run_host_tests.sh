#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Continuous host-side test entry. Runs, in order:
#   1. scripts/test.sh                    (core/domain/catalog/event-queue suites)
#   2. tests/test_contract_v2.cpp         (old-skeleton contract + golden vectors)
#   3. tests/test_v2_regressions.cpp      (domain audit F-01..F-04/F-11/F-12 formal regressions)
#   4. tests/test_duwi_protocol.cpp       (DUWI protocol golden; needs OpenSSL libcrypto)
#   5. tests/test_host_config.cpp         (HostConfig base64/k2/k3 decrypt; needs OpenSSL libcrypto)
#   6. tests/test_host_config_security.cpp (HostConfig error-code/attribution coverage; needs OpenSSL)
#   7. tests/test_net_transport.cpp       (HTTP/WebSocket/TLS transport; needs OpenSSL libssl+libcrypto, pthread)
#   8. tests/test_state_store.cpp         (SQLite domain state store; needs sqlite3 lib)
#   9. tests/test_secure_random.cpp       (CSPRNG stableUid/hostEpoch; needs OpenSSL libcrypto)
#  10. tests/test_cloud_api.cpp           (cloud HTTP API; needs OpenSSL libssl+libcrypto, pthread)
#  11. tests/test_state_mapper.cpp        (cloud device/group value -> EntityState; no SDK/OpenSSL)
#  12. tests/test_app_config.cpp           (application YAML config + decrypt; needs OpenSSL libcrypto)
#  13. tests/test_matter_capacity.cpp      (capacity pre-work: allocator/journal/UniqueID; no third-party libs)
#  14. tests/test_host_runtime.cpp          (HostRuntime phase 1 cloud snapshot sync; OpenSSL + sqlite3)
#  15. tests/test_rps_client.cpp            (RPS WebSocket client state machine; OpenSSL libssl+libcrypto, pthread)
#  16. tests/test_mqtt_client.cpp           (MQTT 3.1.1 client; OpenSSL libcrypto, pthread)
#  17. tests/test_host_runtime_rps.cpp     (HostRuntime phase 2 RPS state backfill; OpenSSL + sqlite3)
#  18. tests/test_lan_udp_service.cpp       (LAN UDP transport service; OpenSSL libcrypto, pthread)
#  19. tests/test_host_runtime_lan.cpp     (HostRuntime phase 3 LAN state backfill; OpenSSL + sqlite3)
#  20. tests/test_command_builder.cpp       (DUWI cloud command builder; no third-party libs)
#  21. tests/test_host_runtime_commands.cpp (HostRuntime phase 4 command submission; OpenSSL + sqlite3)
#  22. tests/run_matter_runtime_mapping_test.sh (MatterRuntime phase 1 mapping; no SDK/OpenSSL)
#  23. tests/run_endpoint_publication_recovery_test.sh (endpoint publication recovery; OpenSSL + sqlite3)
#  24. tests/run_local_admin_http_test.sh   (LocalAdminHttp loopback/token security tests; no SDK/OpenSSL)
#  25. tests/run_ota_test.sh               (SDK-independent OTA manifest/signature/stage/rollback; OpenSSL libcrypto)
#  26. tests/test_mqtt_cloud_service.cpp   (MqttCloudService: broker URL/DUWI crypto/loopback pub-sub; OpenSSL libcrypto, pthread)
#  27. tests/test_host_runtime_mqtt.cpp    (HostRuntime phase 5 MQTT commands/replies + loopback broker; OpenSSL + sqlite3)
#  28. tests/test_log.cpp                  (platform Logger: levels/JSON/rotation/traceId; no SDK/OpenSSL)
#  29. tests/test_log_uploader.cpp         (platform LogUploader: multipart/retry/HTTP upload; OpenSSL libssl+libcrypto, pthread)
#  30. tests/test_host_runtime_control.cpp (phase 6 binding/control-mode/routing/LAN commands; OpenSSL + sqlite3)
#  31. tests/test_ota_cloud.cpp            (cloud OTA download/ZIP/stage/activate + reboot hook; OpenSSL + zlib)
#  32. tests/test_setup_passcode.cpp       (Matter setup passcode rules + SQLite bootstrap/argv; OpenSSL + sqlite3)
#  33. tests/check_repo_invariants.sh      (SDK-free boundary, 255 config pair, ZAP inputs)
#
# Nothing here needs connectedhomeip, gn, ninja, chip-tool or CIPD.
# Steps 4-7, 9-10, 12 need OpenSSL headers/library (libcrypto/libssl); set OPENSSL_PREFIX=<prefix>
# if it is not found by pkg-config or the common Homebrew / /usr/local / /usr paths.
# Step 8 needs sqlite3 headers/library; set SQLITE_PREFIX=<prefix> if not found.
#
# Usage:
#   tests/run_host_tests.sh
#   CXX=clang++ tests/run_host_tests.sh
#   OPENSSL_PREFIX=/opt/homebrew/opt/openssl tests/run_host_tests.sh
#   DXH_TEST_OUT_DIR=/tmp/dxh-tests tests/run_host_tests.sh
#
# Exit code: 0 = all checks passed, non-zero = compile/check failure.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-c++}"
OUT_DIR="${DXH_TEST_OUT_DIR:-${ROOT}/out/tests}"
CONTRACT_BINARY="${OUT_DIR}/dxh-v2-contract-tests"
REGRESSION_BINARY="${OUT_DIR}/dxh-v2-regression-tests"
DUWI_BINARY="${OUT_DIR}/dxh-duwi-protocol-tests"
HOSTCONFIG_BINARY="${OUT_DIR}/dxh-host-config-tests"
HOSTCONFIG_SECURITY_BINARY="${OUT_DIR}/dxh-host-config-security-tests"
NET_TRANSPORT_BINARY="${OUT_DIR}/dxh-net-transport-tests"
STATE_STORE_BINARY="${OUT_DIR}/dxh-state-store-tests"
SECURE_RANDOM_BINARY="${OUT_DIR}/dxh-secure-random-tests"
SETUP_PASSCODE_BINARY="${OUT_DIR}/dxh-setup-passcode-tests"
CLOUD_API_BINARY="${OUT_DIR}/dxh-cloud-api-tests"
STATE_MAPPER_BINARY="${OUT_DIR}/dxh-state-mapper-tests"
MATTER_CAPACITY_BINARY="${OUT_DIR}/dxh-matter-capacity-tests"
HOST_RUNTIME_BINARY="${OUT_DIR}/dxh-host-runtime-tests"
RPS_CLIENT_BINARY="${OUT_DIR}/dxh-rps-client-tests"
MQTT_CLIENT_BINARY="${OUT_DIR}/dxh-mqtt-client-tests"
HOST_RUNTIME_RPS_BINARY="${OUT_DIR}/dxh-host-runtime-rps-tests"
LAN_UDP_BINARY="${OUT_DIR}/dxh-lan-udp-service-tests"
HOST_RUNTIME_LAN_BINARY="${OUT_DIR}/dxh-host-runtime-lan-tests"
COMMAND_BUILDER_BINARY="${OUT_DIR}/dxh-command-builder-tests"
HOST_RUNTIME_COMMANDS_BINARY="${OUT_DIR}/dxh-host-runtime-commands-tests"
APP_CONFIG_BINARY="${OUT_DIR}/dxh-app-config-tests"
LOG_BINARY="${OUT_DIR}/dxh-log-tests"
LOG_UPLOADER_BINARY="${OUT_DIR}/dxh-log-uploader-tests"
CONTROL_BINARY="${OUT_DIR}/dxh-host-runtime-control-tests"
OTA_CLOUD_BINARY="${OUT_DIR}/dxh-ota-cloud-tests"
MQTT_SERVICE_BINARY="${OUT_DIR}/dxh-mqtt-cloud-service-tests"
HOST_RUNTIME_MQTT_BINARY="${OUT_DIR}/dxh-host-runtime-mqtt-tests"

mkdir -p "${OUT_DIR}"

echo "== [1/33] existing SDK-independent suites: scripts/test.sh =="
"${ROOT}/scripts/test.sh"

echo
echo "== [2/33] v2 baseline contract suite: tests/test_contract_v2.cpp =="
echo "Compiling with ${CXX}"
"${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_contract_v2.cpp" \
    "${ROOT}/src/adapters/MockDeviceAdapter.cpp" \
    "${ROOT}/src/bridge/StableId.cpp" \
    -o "${CONTRACT_BINARY}"
"${CONTRACT_BINARY}"

echo
echo "== [3/33] v2 domain regression suite: tests/test_v2_regressions.cpp =="
echo "Compiling with ${CXX}"
"${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_v2_regressions.cpp" \
    "${ROOT}/src/model/UnitConversions.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/model/ProfileValidation.cpp" \
    "${ROOT}/src/bridge/EndpointIdAllocator.cpp" \
    "${ROOT}/src/host/EntityCatalog.cpp" \
    "${ROOT}/src/host/EventQueue.cpp" \
    -o "${REGRESSION_BINARY}"
"${REGRESSION_BINARY}"

echo
echo "== [4/33] DUWI protocol golden suite: tests/test_duwi_protocol.cpp =="
# OpenSSL discovery: explicit OPENSSL_PREFIX > pkg-config > common Homebrew / system
# prefixes. If none is found we still try the default include/library search path
# with -lcrypto (Linux distro packages usually live there).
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

# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_duwi_protocol.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/Json.cpp" \
    "${ROOT}/src/duwi/Signatures.cpp" \
    "${ROOT}/src/duwi/Mqtt.cpp" \
    "${ROOT}/src/duwi/UdpPackage.cpp" \
    "${ROOT}/src/duwi/ApiPayloads.cpp" \
    ${OPENSSL_FLAGS} \
    -lcrypto \
    -o "${DUWI_BINARY}"; then
    echo "error: DUWI protocol tests could not be compiled; install OpenSSL libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${DUWI_BINARY}"

echo
echo "== [5/33] HostConfig loader suite: tests/test_host_config.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_host_config.cpp" \
    "${ROOT}/src/platform/HostConfig.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    ${OPENSSL_FLAGS} \
    -lcrypto \
    -o "${HOSTCONFIG_BINARY}"; then
    echo "error: HostConfig tests could not be compiled; install OpenSSL libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${HOSTCONFIG_BINARY}"

echo
echo "== [6/33] HostConfig security/error-code suite: tests/test_host_config_security.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_host_config_security.cpp" \
    "${ROOT}/src/platform/HostConfig.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    ${OPENSSL_FLAGS} \
    -lcrypto \
    -o "${HOSTCONFIG_SECURITY_BINARY}"; then
    echo "error: HostConfig security tests could not be compiled; install OpenSSL libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${HOSTCONFIG_SECURITY_BINARY}"

echo
echo "== [7/33] DUWI network transport suite: tests/test_net_transport.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_net_transport.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/WebSocketClient.cpp" \
    ${OPENSSL_FLAGS} \
    -lssl -lcrypto -pthread \
    -o "${NET_TRANSPORT_BINARY}"; then
    echo "error: net transport tests could not be compiled; install OpenSSL libssl/libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${NET_TRANSPORT_BINARY}"

echo
echo "== [8/33] SQLite StateStore suite: tests/test_state_store.cpp =="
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

# shellcheck disable=SC2086 # SQLITE_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_state_store.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/model/UnitConversions.cpp" \
    "${ROOT}/src/model/ProfileValidation.cpp" \
    "${ROOT}/src/host/StateStore.cpp" \
    "${ROOT}/src/host/EntityCatalog.cpp" \
    "${ROOT}/src/bridge/EndpointIdAllocator.cpp" \
    ${SQLITE_FLAGS} \
    -lsqlite3 \
    -o "${STATE_STORE_BINARY}"; then
    echo "error: StateStore tests could not be compiled; install sqlite3 dev headers or set SQLITE_PREFIX." >&2
    exit 1
fi
"${STATE_STORE_BINARY}"

echo
echo "== [9/33] SecureRandom CSPRNG suite: tests/test_secure_random.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_secure_random.cpp" \
    "${ROOT}/src/platform/SecureRandom.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    ${OPENSSL_FLAGS} \
    -lcrypto \
    -o "${SECURE_RANDOM_BINARY}"; then
    echo "error: SecureRandom tests could not be compiled; install OpenSSL libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${SECURE_RANDOM_BINARY}"

echo
echo "== [10/33] DUWI cloud API suite: tests/test_cloud_api.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_cloud_api.cpp" \
    "${ROOT}/src/duwi/CloudApi.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/duwi/Signatures.cpp" \
    "${ROOT}/src/duwi/Json.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    ${OPENSSL_FLAGS} \
    -lssl -lcrypto -pthread \
    -o "${CLOUD_API_BINARY}"; then
    echo "error: cloud API tests could not be compiled; install OpenSSL libssl/libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${CLOUD_API_BINARY}"

echo
echo "== [11/33] device/group state mapper suite: tests/test_state_mapper.cpp =="
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_state_mapper.cpp" \
    "${ROOT}/src/host/DeviceStateMapper.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/model/UnitConversions.cpp" \
    "${ROOT}/src/model/ProfileValidation.cpp" \
    -o "${STATE_MAPPER_BINARY}"; then
    echo "error: state mapper tests could not be compiled." >&2
    exit 1
fi
"${STATE_MAPPER_BINARY}"

echo
echo "== [12/33] application config suite: tests/test_app_config.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_app_config.cpp" \
    "${ROOT}/src/platform/AppConfig.cpp" \
    "${ROOT}/src/platform/HostConfig.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    ${OPENSSL_FLAGS} \
    -lcrypto \
    -o "${APP_CONFIG_BINARY}"; then
    echo "error: AppConfig tests could not be compiled; install OpenSSL libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${APP_CONFIG_BINARY}"

echo
echo "== [13/33] Matter capacity pre-work suite: tests/test_matter_capacity.cpp =="
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_matter_capacity.cpp" \
    "${ROOT}/src/bridge/EndpointIdAllocator.cpp" \
    "${ROOT}/src/bridge/EndpointPublicationJournal.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/bridge/StableId.cpp" \
    -o "${MATTER_CAPACITY_BINARY}"; then
    echo "error: matter capacity tests could not be compiled." >&2
    exit 1
fi
"${MATTER_CAPACITY_BINARY}"

echo
echo "== [14/33] HostRuntime phase 1 cloud snapshot suite: tests/test_host_runtime.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS/SQLITE_FLAGS are controlled flag strings
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_host_runtime.cpp" \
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
    ${OPENSSL_FLAGS} \
    ${SQLITE_FLAGS} \
    -lsqlite3 -lssl -lcrypto -pthread \
    -o "${HOST_RUNTIME_BINARY}"; then
    echo "error: HostRuntime tests could not be compiled; install OpenSSL + sqlite3 dev headers or set OPENSSL_PREFIX/SQLITE_PREFIX." >&2
    exit 1
fi
"${HOST_RUNTIME_BINARY}"

echo
echo "== [15/33] RPS WebSocket client suite: tests/test_rps_client.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_rps_client.cpp" \
    "${ROOT}/src/host/RpsClient.cpp" \
    "${ROOT}/src/duwi/WebSocketClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/duwi/Signatures.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/Json.cpp" \
    "${ROOT}/src/platform/SecureRandom.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    ${OPENSSL_FLAGS} \
    -lssl -lcrypto -pthread \
    -o "${RPS_CLIENT_BINARY}"; then
    echo "error: RPS client tests could not be compiled; install OpenSSL libssl/libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${RPS_CLIENT_BINARY}"

echo
echo "== [16/33] MQTT 3.1.1 client suite: tests/test_mqtt_client.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_mqtt_client.cpp" \
    "${ROOT}/src/duwi/MqttClient.cpp" \
    "${ROOT}/src/duwi/MqttCodec.cpp" \
    "${ROOT}/src/duwi/Mqtt.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    ${OPENSSL_FLAGS} \
    -lcrypto -pthread \
    -o "${MQTT_CLIENT_BINARY}"; then
    echo "error: MQTT client tests could not be compiled; install OpenSSL libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${MQTT_CLIENT_BINARY}"

echo
echo "== [17/33] HostRuntime phase 2 RPS state-backfill suite: tests/test_host_runtime_rps.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS/SQLITE_FLAGS are controlled flag strings
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_host_runtime_rps.cpp" \
    "${ROOT}/src/host/HostRuntime.cpp" \
    "${ROOT}/src/host/MqttCloudService.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    "${ROOT}/src/duwi/MqttClient.cpp" \
    "${ROOT}/src/duwi/MqttCodec.cpp" \
    "${ROOT}/src/duwi/Mqtt.cpp" \
    "${ROOT}/src/host/DeviceCommandBuilder.cpp" \
    "${ROOT}/src/host/RpsClient.cpp" \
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
    "${ROOT}/src/duwi/WebSocketClient.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/duwi/Signatures.cpp" \
    "${ROOT}/src/duwi/Json.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    ${OPENSSL_FLAGS} \
    ${SQLITE_FLAGS} \
    -lsqlite3 -lssl -lcrypto -pthread \
    -o "${HOST_RUNTIME_RPS_BINARY}"; then
    echo "error: HostRuntime RPS tests could not be compiled; install OpenSSL + sqlite3 dev headers or set OPENSSL_PREFIX/SQLITE_PREFIX." >&2
    exit 1
fi
"${HOST_RUNTIME_RPS_BINARY}"

echo
echo "== [18/33] LAN UDP service suite: tests/test_lan_udp_service.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_lan_udp_service.cpp" \
    "${ROOT}/src/host/LanUdpService.cpp" \
    "${ROOT}/src/duwi/UdpPackage.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    ${OPENSSL_FLAGS} \
    -lcrypto -pthread \
    -o "${LAN_UDP_BINARY}"; then
    echo "error: LAN UDP service tests could not be compiled; install OpenSSL libcrypto dev headers or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${LAN_UDP_BINARY}"

echo
echo "== [19/33] HostRuntime phase 3 LAN state-backfill suite: tests/test_host_runtime_lan.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS/SQLITE_FLAGS are controlled flag strings
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_host_runtime_lan.cpp" \
    "${ROOT}/src/host/HostRuntime.cpp" \
    "${ROOT}/src/host/MqttCloudService.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    "${ROOT}/src/duwi/MqttClient.cpp" \
    "${ROOT}/src/duwi/MqttCodec.cpp" \
    "${ROOT}/src/duwi/Mqtt.cpp" \
    "${ROOT}/src/host/DeviceCommandBuilder.cpp" \
    "${ROOT}/src/host/LanUdpService.cpp" \
    "${ROOT}/src/host/RpsClient.cpp" \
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
    "${ROOT}/src/duwi/WebSocketClient.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/duwi/Signatures.cpp" \
    "${ROOT}/src/duwi/Json.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    "${ROOT}/src/duwi/UdpPackage.cpp" \
    ${OPENSSL_FLAGS} \
    ${SQLITE_FLAGS} \
    -lsqlite3 -lssl -lcrypto -pthread \
    -o "${HOST_RUNTIME_LAN_BINARY}"; then
    echo "error: HostRuntime LAN tests could not be compiled; install OpenSSL + sqlite3 dev headers or set OPENSSL_PREFIX/SQLITE_PREFIX." >&2
    exit 1
fi
"${HOST_RUNTIME_LAN_BINARY}"

echo
echo "== [20/33] DUWI command builder suite: tests/test_command_builder.cpp =="
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_command_builder.cpp" \
    "${ROOT}/src/host/DeviceCommandBuilder.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/model/UnitConversions.cpp" \
    -o "${COMMAND_BUILDER_BINARY}"; then
    echo "error: command builder tests could not be compiled." >&2
    exit 1
fi
"${COMMAND_BUILDER_BINARY}"

echo
echo "== [21/33] HostRuntime phase 4 command submission suite: tests/test_host_runtime_commands.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS/SQLITE_FLAGS are controlled flag strings
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_host_runtime_commands.cpp" \
    "${ROOT}/src/host/HostRuntime.cpp" \
    "${ROOT}/src/host/MqttCloudService.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    "${ROOT}/src/duwi/MqttClient.cpp" \
    "${ROOT}/src/duwi/MqttCodec.cpp" \
    "${ROOT}/src/duwi/Mqtt.cpp" \
    "${ROOT}/src/host/DeviceCommandBuilder.cpp" \
    "${ROOT}/src/host/LanUdpService.cpp" \
    "${ROOT}/src/host/RpsClient.cpp" \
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
    "${ROOT}/src/duwi/WebSocketClient.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/duwi/Signatures.cpp" \
    "${ROOT}/src/duwi/Json.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    "${ROOT}/src/duwi/UdpPackage.cpp" \
    ${OPENSSL_FLAGS} \
    ${SQLITE_FLAGS} \
    -lsqlite3 -lssl -lcrypto -pthread \
    -o "${HOST_RUNTIME_COMMANDS_BINARY}"; then
    echo "error: HostRuntime command tests could not be compiled; install OpenSSL + sqlite3 dev headers or set OPENSSL_PREFIX/SQLITE_PREFIX." >&2
    exit 1
fi
"${HOST_RUNTIME_COMMANDS_BINARY}"

echo
echo "== [22/33] MatterRuntime phase 1 mapping suite: tests/run_matter_runtime_mapping_test.sh =="
CXX="${CXX}" DXH_TEST_OUT_DIR="${OUT_DIR}" "${ROOT}/tests/run_matter_runtime_mapping_test.sh"

echo
echo "== [23/33] endpoint publication recovery suite: tests/run_endpoint_publication_recovery_test.sh =="
CXX="${CXX}" DXH_TEST_OUT_DIR="${OUT_DIR}" "${ROOT}/tests/run_endpoint_publication_recovery_test.sh"

echo
echo "== [24/33] local admin HTTP security suite: tests/run_local_admin_http_test.sh =="
CXX="${CXX}" DXH_TEST_OUT_DIR="${OUT_DIR}" "${ROOT}/tests/run_local_admin_http_test.sh"

echo
echo "== [25/33] OTA staging/verification/rollback suite: tests/run_ota_test.sh =="
CXX="${CXX}" DXH_TEST_OUT_DIR="${OUT_DIR}" "${ROOT}/tests/run_ota_test.sh"

echo
echo "== [26/33] MQTT cloud service suite: tests/test_mqtt_cloud_service.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    -I"${ROOT}/tests" \
    "${ROOT}/tests/test_mqtt_cloud_service.cpp" \
    "${ROOT}/src/host/MqttCloudService.cpp" \
    "${ROOT}/src/duwi/MqttClient.cpp" \
    "${ROOT}/src/duwi/MqttCodec.cpp" \
    "${ROOT}/src/duwi/Mqtt.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    ${OPENSSL_FLAGS} \
    -lcrypto -pthread \
    -o "${MQTT_SERVICE_BINARY}"; then
    echo "error: MQTT cloud service tests could not be compiled; install OpenSSL libcrypto or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${MQTT_SERVICE_BINARY}"

echo
echo "== [27/33] HostRuntime phase 5 MQTT suite: tests/test_host_runtime_mqtt.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS/SQLITE_FLAGS are controlled flag strings
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    -I"${ROOT}/tests" \
    "${ROOT}/tests/test_host_runtime_mqtt.cpp" \
    "${ROOT}/src/host/HostRuntime.cpp" \
    "${ROOT}/src/host/MqttCloudService.cpp" \
    "${ROOT}/src/host/DeviceCommandBuilder.cpp" \
    "${ROOT}/src/host/RpsClient.cpp" \
    "${ROOT}/src/host/LanUdpService.cpp" \
    "${ROOT}/src/host/EntityCatalog.cpp" \
    "${ROOT}/src/host/StateStore.cpp" \
    "${ROOT}/src/host/DeviceStateMapper.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/model/UnitConversions.cpp" \
    "${ROOT}/src/model/ProfileValidation.cpp" \
    "${ROOT}/src/platform/SecureRandom.cpp" \
    "${ROOT}/src/platform/HostConfig.cpp" \
    "${ROOT}/src/platform/AppConfig.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    "${ROOT}/src/duwi/CloudApi.cpp" \
    "${ROOT}/src/duwi/WebSocketClient.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/duwi/Signatures.cpp" \
    "${ROOT}/src/duwi/Json.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    "${ROOT}/src/duwi/MqttClient.cpp" \
    "${ROOT}/src/duwi/MqttCodec.cpp" \
    "${ROOT}/src/duwi/Mqtt.cpp" \
    "${ROOT}/src/duwi/UdpPackage.cpp" \
    ${OPENSSL_FLAGS} \
    ${SQLITE_FLAGS} \
    -lsqlite3 -lssl -lcrypto -pthread \
    -o "${HOST_RUNTIME_MQTT_BINARY}"; then
    echo "error: HostRuntime MQTT tests could not be compiled; install OpenSSL + sqlite3 dev headers or set OPENSSL_PREFIX/SQLITE_PREFIX." >&2
    exit 1
fi
"${HOST_RUNTIME_MQTT_BINARY}"

echo
echo "== [28/33] platform logging suite: tests/test_log.cpp =="
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_log.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    -pthread \
    -o "${LOG_BINARY}"; then
    echo "error: platform logging tests could not be compiled." >&2
    exit 1
fi
"${LOG_BINARY}"

echo
echo "== [29/33] platform log uploader suite: tests/test_log_uploader.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_log_uploader.cpp" \
    "${ROOT}/src/platform/LogUploader.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    ${OPENSSL_FLAGS} \
    -lssl -lcrypto -pthread \
    -o "${LOG_UPLOADER_BINARY}"; then
    echo "error: platform log uploader tests could not be compiled; install OpenSSL libssl+libcrypto or set OPENSSL_PREFIX." >&2
    exit 1
fi
"${LOG_UPLOADER_BINARY}"

echo
echo "== [30/33] HostRuntime phase 6 control-mode/routing suite: tests/test_host_runtime_control.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS/SQLITE_FLAGS are controlled flag strings
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    -I"${ROOT}/tests" \
    "${ROOT}/tests/test_host_runtime_control.cpp" \
    "${ROOT}/src/host/HostRuntime.cpp" \
    "${ROOT}/src/host/MqttCloudService.cpp" \
    "${ROOT}/src/host/DeviceCommandBuilder.cpp" \
    "${ROOT}/src/host/RpsClient.cpp" \
    "${ROOT}/src/host/LanUdpService.cpp" \
    "${ROOT}/src/host/EntityCatalog.cpp" \
    "${ROOT}/src/host/StateStore.cpp" \
    "${ROOT}/src/host/DeviceStateMapper.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/model/UnitConversions.cpp" \
    "${ROOT}/src/model/ProfileValidation.cpp" \
    "${ROOT}/src/platform/SecureRandom.cpp" \
    "${ROOT}/src/platform/HostConfig.cpp" \
    "${ROOT}/src/platform/AppConfig.cpp" \
    "${ROOT}/src/platform/Log.cpp" \
    "${ROOT}/src/duwi/CloudApi.cpp" \
    "${ROOT}/src/duwi/WebSocketClient.cpp" \
    "${ROOT}/src/duwi/JsonValue.cpp" \
    "${ROOT}/src/duwi/Signatures.cpp" \
    "${ROOT}/src/duwi/Json.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    "${ROOT}/src/duwi/MqttClient.cpp" \
    "${ROOT}/src/duwi/MqttCodec.cpp" \
    "${ROOT}/src/duwi/Mqtt.cpp" \
    "${ROOT}/src/duwi/UdpPackage.cpp" \
    ${OPENSSL_FLAGS} \
    ${SQLITE_FLAGS} \
    -lsqlite3 -lssl -lcrypto -pthread \
    -o "${CONTROL_BINARY}"; then
    echo "error: HostRuntime control-mode tests could not be compiled; install OpenSSL + sqlite3 dev headers or set OPENSSL_PREFIX/SQLITE_PREFIX." >&2
    exit 1
fi
"${CONTROL_BINARY}"

echo
echo "== [31/33] cloud OTA updater suite: tests/test_ota_cloud.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS is a small, controlled flag string
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_ota_cloud.cpp" \
    "${ROOT}/src/platform/OtaCloudUpdater.cpp" \
    "${ROOT}/src/platform/OtaInstaller.cpp" \
    "${ROOT}/src/platform/OtaManifest.cpp" \
    "${ROOT}/src/platform/HostPower.cpp" \
    "${ROOT}/src/duwi/HttpClient.cpp" \
    "${ROOT}/src/duwi/Url.cpp" \
    "${ROOT}/src/duwi/NetInternal.cpp" \
    ${OPENSSL_FLAGS} \
    -lssl -lcrypto -lz -pthread \
    -o "${OTA_CLOUD_BINARY}"; then
    echo "error: cloud OTA updater tests could not be compiled; install OpenSSL libssl+libcrypto and zlib." >&2
    exit 1
fi
"${OTA_CLOUD_BINARY}"

echo
echo "== [32/33] setup passcode bootstrap suite: tests/test_setup_passcode.cpp =="
# shellcheck disable=SC2086 # OPENSSL_FLAGS / SQLITE_FLAGS are small, controlled flag strings
if ! "${CXX}" \
    -std=c++17 \
    -Wall -Wextra -Werror -pedantic \
    -I"${ROOT}/src" \
    "${ROOT}/tests/test_setup_passcode.cpp" \
    "${ROOT}/src/app/SetupPasscodeArgs.cpp" \
    "${ROOT}/src/platform/SetupPasscode.cpp" \
    "${ROOT}/src/platform/SecureRandom.cpp" \
    "${ROOT}/src/platform/AppConfig.cpp" \
    "${ROOT}/src/platform/HostConfig.cpp" \
    "${ROOT}/src/duwi/Crypto.cpp" \
    "${ROOT}/src/host/StateStore.cpp" \
    "${ROOT}/src/model/EntityTypes.cpp" \
    "${ROOT}/src/model/UnitConversions.cpp" \
    "${ROOT}/src/model/ProfileValidation.cpp" \
    ${OPENSSL_FLAGS} \
    ${SQLITE_FLAGS} \
    -lcrypto -lsqlite3 \
    -o "${SETUP_PASSCODE_BINARY}"; then
    echo "error: setup passcode tests could not be compiled; install OpenSSL libcrypto + sqlite3 dev headers or set OPENSSL_PREFIX/SQLITE_PREFIX." >&2
    exit 1
fi
"${SETUP_PASSCODE_BINARY}"

echo
echo "== [33/33] repository invariants =="
"${ROOT}/tests/check_repo_invariants.sh"

echo
echo "Host test entry: OK"
