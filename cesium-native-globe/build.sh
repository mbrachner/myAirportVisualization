#!/usr/bin/env bash
# Builds the Cesium Native globe as single-threaded WebAssembly into ./dist.
#
# Needs: an activated emsdk (emcc on PATH, Emscripten 4.0.13 is what Cesium
# Native tests with), CMake >= 3.15, Ninja, git and network access. The first
# run builds all of Cesium Native's vcpkg dependencies for wasm32 and takes a
# while; later runs reuse ~/.ezvcpkg.
#
# Environment overrides:
#   CESIUM_NATIVE_REF   Cesium Native tag to build against (default v0.67.0)
#   WORK_DIR            where Cesium Native is checked out and built (default ./.build)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CESIUM_NATIVE_REF="${CESIUM_NATIVE_REF:-v0.67.0}"
WORK_DIR="${WORK_DIR:-$HERE/.build}"
SRC="$WORK_DIR/cesium-native"
BUILD="$WORK_DIR/build"

command -v emcc >/dev/null || { echo "emcc not found: activate emsdk first (source emsdk_env.sh)" >&2; exit 1; }

mkdir -p "$WORK_DIR"
if [ ! -d "$SRC/.git" ]; then
  git clone --depth 1 --branch "$CESIUM_NATIVE_REF" --recurse-submodules --shallow-submodules \
    https://github.com/CesiumGS/cesium-native.git "$SRC"
fi

# Cesium Native's wasm configuration uses pthreads, which needs
# SharedArrayBuffer and therefore cross-origin isolation (COOP/COEP headers)
# from the web server. This app runs all tasks on the main thread instead, so
# drop the pthread flags from Cesium Native and from its vcpkg triplet. That
# lets the page run on any static host, such as GitHub Pages.
"$HERE/scripts/patch-cesium-native.sh" "$SRC" "$HERE"

emcmake cmake -S "$SRC" -B "$BUILD" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCESIUM_TESTS_ENABLED=OFF \
  -DCESIUM_ENABLE_CLANG_TIDY=OFF \
  -DCESIUM_INSTALL_HEADERS=OFF \
  -DCESIUM_INSTALL_STATIC_LIBS=OFF \
  -DCESIUM_DISABLE_SPZ=ON \
  -DGLOBE_APP_DIR="$HERE"

cmake --build "$BUILD" --target cesium-native-globe --parallel

rm -rf "$HERE/dist"
mkdir -p "$HERE/dist"
cp "$BUILD/globe/index.html" "$BUILD/globe/index.js" "$BUILD/globe/index.wasm" "$HERE/dist/"
# The CesiumJS twin and the benchmark page comparing the two (Cesium.js itself is added by the Pages workflow).
cp "$HERE/web/cesiumjs.html" "$HERE/web/bench.html" "$HERE/dist/"
ls -la "$HERE/dist"
echo "Built $HERE/dist. Serve it with: python3 -m http.server -d \"$HERE/dist\" 8080"
