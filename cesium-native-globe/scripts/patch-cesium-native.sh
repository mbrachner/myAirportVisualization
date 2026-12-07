#!/usr/bin/env bash
# Prepares a Cesium Native checkout for the single-threaded globe build.
# Usage: patch-cesium-native.sh <cesium-native dir> <globe app dir>
# Safe to run more than once.
set -euo pipefail

SRC="$1"
APP="$2"

# 1. No pthreads: remove -pthread and the pthread-only link settings.
sed -i 's/-pthread //g' \
  "$SRC/cmake/compiler.cmake" \
  "$SRC/extern/vcpkg/triplets/wasm32-emscripten-cesium.cmake"
sed -i 's/ -sPTHREAD_POOL_SIZE=4//; s/ -sPROXY_TO_PTHREAD//; s/ -sMIN_NODE_VERSION=200000//' \
  "$SRC/cmake/compiler.cmake"

# 2. Build the globe app as part of the Cesium Native project, so it uses the
#    same dependencies, toolchain and flags.
if ! grep -q "GLOBE_APP_DIR" "$SRC/CMakeLists.txt"; then
  cat >> "$SRC/CMakeLists.txt" <<'EOF'

if(DEFINED GLOBE_APP_DIR)
  add_subdirectory("${GLOBE_APP_DIR}" globe)
endif()
EOF
fi

if grep -q -- "-pthread" "$SRC/cmake/compiler.cmake" "$SRC/extern/vcpkg/triplets/wasm32-emscripten-cesium.cmake"; then
  echo "patch-cesium-native: -pthread is still present; Cesium Native's build files changed" >&2
  exit 1
fi
echo "Patched $SRC for a single-threaded build of $APP"
