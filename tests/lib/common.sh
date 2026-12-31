#!/usr/bin/env bash
#
# Copyright (c) 2026 DUWI Matter Bridge Authors
# SPDX-License-Identifier: Apache-2.0
#
# Shared toolchain/library discovery helpers for the standalone host test
# runners.  Source from a runner after ROOT/CXX are set.

# OpenSSL discovery: explicit OPENSSL_PREFIX > pkg-config > common Homebrew /
# system prefixes; falls back to the default search path (-lcrypto).
dxh_detect_openssl() {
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
}

# sqlite3 discovery: explicit SQLITE_PREFIX > pkg-config > common prefixes;
# falls back to the default search path (-lsqlite3).
dxh_detect_sqlite() {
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
}
