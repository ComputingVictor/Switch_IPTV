#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$PROJECT_DIR/build-host"
mkdir -p "$BUILD_DIR"

CXX="${CXX:-c++}"

"$CXX" -std=c++17 -Wall -Wextra -pedantic \
    -I"$PROJECT_DIR/include" \
    "$PROJECT_DIR/source/json.cpp" \
    "$PROJECT_DIR/source/playlist.cpp" \
    "$PROJECT_DIR/source/storage.cpp" \
    "$PROJECT_DIR/tests/test_core.cpp" \
    -o "$BUILD_DIR/core-tests"
"$BUILD_DIR/core-tests"

"$CXX" -std=c++17 -Wall -Wextra \
    -I"$PROJECT_DIR/include" \
    "$PROJECT_DIR/source/http_client.cpp" \
    "$PROJECT_DIR/source/epg.cpp" \
    "$PROJECT_DIR/tests/test_epg.cpp" \
    -lcurl -lz -lpthread \
    -o "$BUILD_DIR/epg-tests"
"$BUILD_DIR/epg-tests"
