# Cesium Native Globe (WebAssembly)

A small virtual globe written in C++ on [Cesium Native](https://github.com/CesiumGS/cesium-native),
compiled to WebAssembly with Emscripten and drawn with WebGL 2. It is separate from the CesiumJS
app in the rest of this repository.

Cesium Native does the globe work:

- `EllipsoidTilesetLoader` tessellates the WGS84 ellipsoid into a quadtree of tiles
- `Tileset` selects the tiles to show for the camera (screen-space error, frustum culling), loads,
  caches and unloads them
- `UrlTemplateRasterOverlay` drapes Esri World Imagery or World Street Map over the tiles

The app (`src/`) provides what a renderer must supply:

- `WebAssetAccessor.h`: HTTP through the browser's `fetch` (Emscripten Fetch API)
- `GlobeRenderResources`: turns tile glTF meshes and imagery into WebGL buffers and textures. A
  geometry tile can be covered by several imagery tiles; it is drawn once for each one
- `MainLoopTaskProcessor`: runs Cesium Native's background tasks in the frame loop, within an 8 ms
  budget
- An orbit camera: drag to pan, scroll or pinch to zoom, right-drag or Shift-drag to tilt and turn

It is a **single-threaded** build: `build.sh` removes `-pthread` from Cesium Native's Emscripten
flags and its vcpkg triplet. Threads would need `SharedArrayBuffer` and therefore cross-origin
isolation headers (COOP/COEP), which static hosts such as GitHub Pages don't send.

## Build

Requirements: [emsdk](https://emscripten.org/docs/getting_started/downloads.html) with Emscripten
4.0.13 (the version Cesium Native tests with), CMake, Ninja, NASM, git and network access.

```bash
source /path/to/emsdk/emsdk_env.sh
```

```bash
./build.sh
```

```bash
python3 -m http.server -d dist 8080
```

`build.sh` clones Cesium Native v0.67.0 into `.build/`, patches it (`scripts/patch-cesium-native.sh`)
and builds this app as a subdirectory of that project, so it shares Cesium Native's vcpkg
dependencies and compiler flags. The first build compiles all dependencies for wasm32 and can take
an hour. The output is `dist/index.html`, `index.js` and `index.wasm`.

## Publishing

`.github/workflows/cesium-native-globe.yml` runs the same build on GitHub Actions. The Pages
workflow (`pages.yml`) calls it and publishes the result at `/globe/` next to the Oslo Airport app.

## Imagery

- Satellite (default) and Streets: Esri World Imagery and World Street Map tiles from
  `server.arcgisonline.com`, with the credits shown at the bottom of the page
- Natural Earth: the low-resolution Natural Earth II tiles (public domain) that ship with CesiumJS,
  served from the page's own `NaturalEarthII/` folder, so they work without access to other hosts.
  The Pages workflow copies them in; for a local build copy
  `node_modules/cesium/Build/Cesium/Assets/Textures/NaturalEarthII` into `dist/`

## Benchmark against CesiumJS

`globe/cesiumjs.html` draws the same globe with CesiumJS (ellipsoid, Esri World Imagery, 50°
field of view, same level of detail), and `globe/bench.html` runs both pages with the same camera
script, comparing load times, frame times while the camera moves, tile requests, download size
and heap memory. Open it on the deployed site and press **Run benchmark** to measure on your own
GPU. The Pages workflow also runs it in headless Chrome with software WebGL and prints the table
as a notice on the run.

Level of detail: Cesium Native's `EllipsoidTilesetLoader` gives each tile 8× the geometric error
CesiumJS gives the same quadtree tile, so this globe uses a maximum screen-space error of 16 to
match CesiumJS's 2.
