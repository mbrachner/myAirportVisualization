// A small virtual globe built on Cesium Native and compiled to WebAssembly.
//
// Cesium Native does the hard parts: it tessellates the WGS84 ellipsoid into a
// quadtree of tiles (EllipsoidTilesetLoader), selects the tiles to show for the
// current view, maps web-map imagery onto them (UrlTemplateRasterOverlay) and
// manages loading and caching. This file adds what a renderer has to provide:
// a task processor, an HTTP asset accessor on top of the browser's fetch, and
// IPrepareRendererResources, which turns tile meshes and imagery into WebGL 2
// buffers and textures. The app is single-threaded, so it runs on any static
// web host without cross-origin isolation headers.

#include "WebAssetAccessor.h"

#include <Cesium3DTiles/BoundingVolume.h>
#include <Cesium3DTilesSelection/EllipsoidTilesetLoader.h>
#include <Cesium3DTilesSelection/IPrepareRendererResources.h>
#include <Cesium3DTilesSelection/Tile.h>
#include <Cesium3DTilesSelection/TileLoadResult.h>
#include <Cesium3DTilesSelection/Tileset.h>
#include <Cesium3DTilesSelection/TilesetExternals.h>
#include <Cesium3DTilesSelection/TilesetOptions.h>
#include <Cesium3DTilesSelection/ViewState.h>
#include <Cesium3DTilesSelection/ViewUpdateResult.h>
#include <CesiumAsync/AsyncSystem.h>
#include <CesiumAsync/ITaskProcessor.h>
#include <CesiumGeospatial/Cartographic.h>
#include <CesiumGeospatial/Ellipsoid.h>
#include <CesiumGeospatial/GlobeRectangle.h>
#include <CesiumGeospatial/Projection.h>
#include <CesiumGltf/AccessorView.h>
#include <CesiumGltf/Model.h>
#include <CesiumGltfContent/GltfUtilities.h>
#include <CesiumImage/ImageAsset.h>
#include <CesiumRasterOverlays/RasterOverlayTile.h>
#include <CesiumRasterOverlays/TileMapServiceRasterOverlay.h>
#include <CesiumRasterOverlays/UrlTemplateRasterOverlay.h>
#include <CesiumUtility/CreditSystem.h>
#include <CesiumUtility/IntrusivePointer.h>

#include <GLES3/gl3.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>

#include <glm/common.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <limits>
#include <unordered_map>

using namespace Cesium3DTilesSelection;
using namespace CesiumAsync;
using namespace CesiumGeospatial;
using namespace CesiumGltf;
using namespace CesiumRasterOverlays;
using namespace CesiumUtility;

namespace {

// ---------------------------------------------------------------------------
// Task processor
// ---------------------------------------------------------------------------

// Cesium Native hands "worker thread" work to an ITaskProcessor. Without
// threads, tasks are queued and run from the frame loop within a time budget,
// so decoding imagery never freezes the page for long.
class MainLoopTaskProcessor : public ITaskProcessor {
public:
  void startTask(std::function<void()> f) override {
    _tasks.emplace_back(std::move(f));
  }

  void runFor(double budgetMs) {
    const auto start = std::chrono::steady_clock::now();
    while (!_tasks.empty()) {
      std::function<void()> task = std::move(_tasks.front());
      _tasks.pop_front();
      task();
      const std::chrono::duration<double, std::milli> elapsed =
          std::chrono::steady_clock::now() - start;
      if (elapsed.count() > budgetMs) {
        break;
      }
    }
  }

  size_t pending() const { return _tasks.size(); }

private:
  std::deque<std::function<void()>> _tasks;
};

// ---------------------------------------------------------------------------
// Renderer resources
// ---------------------------------------------------------------------------

struct CpuPrimitive {
  glm::dmat4 modelMatrix;            // local -> ECEF
  std::vector<float> positions;      // xyz
  std::vector<float> overlayUvs;     // uv for _CESIUMOVERLAY_0 (may be empty)
  std::vector<uint32_t> indices;     // may be empty (non-indexed)
};

struct CpuTile {
  std::vector<CpuPrimitive> primitives;
};

struct GpuPrimitive {
  glm::dmat4 modelMatrix;
  GLuint vao = 0;
  GLuint vbo = 0;
  GLuint uvbo = 0;
  GLuint ibo = 0;
  GLsizei count = 0;
  bool indexed = false;
  bool hasOverlayUvs = false;
};

// An imagery texture. Shared by the raster tile that owns it and by every
// geometry tile it is attached to, so the GL texture lives until the last of
// them lets go. A tile can then never draw a texture whose GL name has been
// reused for other imagery.
struct GpuRaster {
  GLuint texture = 0;
  bool freed = false;  // the raster tile has released it
  ~GpuRaster() { glDeleteTextures(1, &texture); }
};

struct RasterAttachment {
  const RasterOverlayTile* pRasterTile = nullptr;
  std::shared_ptr<GpuRaster> pRaster;
  glm::vec2 translation{0.0f};
  glm::vec2 scale{1.0f};
};

struct GpuTile {
  std::vector<GpuPrimitive> primitives;
  std::vector<RasterAttachment> rasters;
};

struct CpuRaster {
  int width = 0;
  int height = 0;
  std::vector<std::byte> rgba;
};

// What prepareRasterInMainThread hands to Cesium Native.
struct GpuRasterHandle {
  std::shared_ptr<GpuRaster> pRaster;
};

// Consistency counters, shown in the stats panel and checked by the smoke
// test: attachments still drawn after their raster tile was freed, and
// attachments whose imagery does not overlap the tile it is attached to.
struct RasterDiagnostics {
  int staleAttachments = 0;
  int mismatchedAttachments = 0;
};
RasterDiagnostics gDiagnostics;

void copyIndices(const Model& model, int32_t accessorIndex,
                 std::vector<uint32_t>& out) {
  if (accessorIndex < 0 ||
      static_cast<size_t>(accessorIndex) >= model.accessors.size()) {
    return;
  }
  const Accessor& accessor = model.accessors[static_cast<size_t>(accessorIndex)];
  auto copy = [&](auto tag) {
    using T = decltype(tag);
    AccessorView<T> view(model, accessorIndex);
    if (view.status() != AccessorViewStatus::Valid) {
      return;
    }
    out.resize(static_cast<size_t>(view.size()));
    for (int64_t i = 0; i < view.size(); ++i) {
      out[static_cast<size_t>(i)] = static_cast<uint32_t>(view[i]);
    }
  };
  switch (accessor.componentType) {
  case Accessor::ComponentType::UNSIGNED_BYTE:
    copy(uint8_t{});
    break;
  case Accessor::ComponentType::UNSIGNED_SHORT:
    copy(uint16_t{});
    break;
  case Accessor::ComponentType::UNSIGNED_INT:
    copy(uint32_t{});
    break;
  default:
    break;
  }
}

// Adds a skirt to a mesh: a strip hanging down from every boundary edge.
// Neighbouring tiles of different detail don't meet exactly (a coarse tile's
// straight edge runs below the curved surface that a finer tile follows), and
// without skirts the gap shows the dark space behind the globe as a thin line.
void addSkirts(CpuPrimitive& cpu) {
  if (cpu.indices.size() < 3) {
    return;
  }
  const size_t vertexCount = cpu.positions.size() / 3;
  const bool hasUvs = cpu.overlayUvs.size() == vertexCount * 2;

  // Boundary edges are used by exactly one triangle.
  std::unordered_map<uint64_t, int> edgeUse;
  auto key = [](uint32_t a, uint32_t b) {
    return (uint64_t(std::min(a, b)) << 32) | std::max(a, b);
  };
  for (size_t t = 0; t + 2 < cpu.indices.size(); t += 3) {
    for (int e = 0; e < 3; ++e) {
      ++edgeUse[key(cpu.indices[t + e], cpu.indices[t + (e + 1) % 3])];
    }
  }

  // Skirt depth from the tile's size: deeper than the sag of a chord across
  // the tile, with a minimum for small tiles.
  const glm::dmat4& m = cpu.modelMatrix;
  const glm::dmat4 inverse = glm::inverse(m);
  auto world = [&](uint32_t i) {
    return glm::dvec3(m * glm::dvec4(cpu.positions[i * 3], cpu.positions[i * 3 + 1],
                                     cpu.positions[i * 3 + 2], 1.0));
  };
  glm::dvec3 lo(std::numeric_limits<double>::max());
  glm::dvec3 hi(std::numeric_limits<double>::lowest());
  for (uint32_t i = 0; i < vertexCount; ++i) {
    const glm::dvec3 p = world(i);
    lo = glm::min(lo, p);
    hi = glm::max(hi, p);
  }
  const double size = glm::length(hi - lo);
  const double radius = Ellipsoid::WGS84.getMaximumRadius();
  const double depth = std::min(
      radius * 0.25, std::max(size * 0.02, 2.0 * size * size / (8.0 * radius)));

  std::unordered_map<uint32_t, uint32_t> skirtVertex;
  auto lowered = [&](uint32_t i) {
    auto it = skirtVertex.find(i);
    if (it != skirtVertex.end()) {
      return it->second;
    }
    const glm::dvec3 p = world(i);
    const glm::dvec3 local =
        glm::dvec3(inverse * glm::dvec4(p - glm::normalize(p) * depth, 1.0));
    const uint32_t index = static_cast<uint32_t>(cpu.positions.size() / 3);
    cpu.positions.insert(cpu.positions.end(),
                         {float(local.x), float(local.y), float(local.z)});
    if (hasUvs) {
      cpu.overlayUvs.push_back(cpu.overlayUvs[i * 2]);
      cpu.overlayUvs.push_back(cpu.overlayUvs[i * 2 + 1]);
    }
    skirtVertex.emplace(i, index);
    return index;
  };

  const size_t triangleIndexCount = cpu.indices.size();
  for (size_t t = 0; t + 2 < triangleIndexCount; t += 3) {
    for (int e = 0; e < 3; ++e) {
      const uint32_t a = cpu.indices[t + e];
      const uint32_t b = cpu.indices[t + (e + 1) % 3];
      if (edgeUse[key(a, b)] != 1) {
        continue;
      }
      const uint32_t a2 = lowered(a);
      const uint32_t b2 = lowered(b);
      cpu.indices.insert(cpu.indices.end(), {a, b, b2, a, b2, a2});
    }
  }
}

class GlobeRenderResources : public IPrepareRendererResources {
public:
  Future<TileLoadResultAndRenderResources>
  prepareInLoadThread(const AsyncSystem& asyncSystem,
                      TileLoadResult&& tileLoadResult,
                      const glm::dmat4& transform,
                      const std::any& /*rendererOptions*/) override {
    Model* pModel = std::get_if<Model>(&tileLoadResult.contentKind);
    if (!pModel) {
      return asyncSystem.createResolvedFuture(
          TileLoadResultAndRenderResources{std::move(tileLoadResult), nullptr});
    }

    auto pCpu = std::make_unique<CpuTile>();
    glm::dmat4 root = CesiumGltfContent::GltfUtilities::applyRtcCenter(
        *pModel, transform);
    root = CesiumGltfContent::GltfUtilities::applyGltfUpAxisTransform(*pModel,
                                                                      root);

    pModel->forEachPrimitiveInScene(
        -1, [&](Model& gltf, Node&, Mesh&, MeshPrimitive& primitive,
                const glm::dmat4& nodeTransform) {
          if (primitive.mode != MeshPrimitive::Mode::TRIANGLES) {
            return;
          }
          auto posIt = primitive.attributes.find("POSITION");
          if (posIt == primitive.attributes.end()) {
            return;
          }
          AccessorView<glm::vec3> positions(gltf, posIt->second);
          if (positions.status() != AccessorViewStatus::Valid) {
            return;
          }

          CpuPrimitive cpu;
          cpu.modelMatrix = root * nodeTransform;
          cpu.positions.reserve(static_cast<size_t>(positions.size()) * 3);
          for (int64_t i = 0; i < positions.size(); ++i) {
            const glm::vec3& p = positions[i];
            cpu.positions.insert(cpu.positions.end(), {p.x, p.y, p.z});
          }

          auto uvIt = primitive.attributes.find("_CESIUMOVERLAY_0");
          if (uvIt != primitive.attributes.end()) {
            AccessorView<glm::vec2> uvs(gltf, uvIt->second);
            if (uvs.status() == AccessorViewStatus::Valid &&
                uvs.size() == positions.size()) {
              cpu.overlayUvs.reserve(static_cast<size_t>(uvs.size()) * 2);
              for (int64_t i = 0; i < uvs.size(); ++i) {
                cpu.overlayUvs.insert(cpu.overlayUvs.end(),
                                      {uvs[i].x, uvs[i].y});
              }
            }
          }

          copyIndices(gltf, primitive.indices, cpu.indices);
          addSkirts(cpu);
          pCpu->primitives.emplace_back(std::move(cpu));
        });

    return asyncSystem.createResolvedFuture(TileLoadResultAndRenderResources{
        std::move(tileLoadResult), pCpu.release()});
  }

  void* prepareInMainThread(Tile& /*tile*/, void* pLoadThreadResult) override {
    std::unique_ptr<CpuTile> pCpu(static_cast<CpuTile*>(pLoadThreadResult));
    if (!pCpu) {
      return nullptr;
    }
    auto* pGpu = new GpuTile();
    for (const CpuPrimitive& cpu : pCpu->primitives) {
      GpuPrimitive gpu;
      gpu.modelMatrix = cpu.modelMatrix;
      glGenVertexArrays(1, &gpu.vao);
      glBindVertexArray(gpu.vao);

      glGenBuffers(1, &gpu.vbo);
      glBindBuffer(GL_ARRAY_BUFFER, gpu.vbo);
      glBufferData(GL_ARRAY_BUFFER,
                   static_cast<GLsizeiptr>(cpu.positions.size() * sizeof(float)),
                   cpu.positions.data(), GL_STATIC_DRAW);
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);

      if (!cpu.overlayUvs.empty()) {
        glGenBuffers(1, &gpu.uvbo);
        glBindBuffer(GL_ARRAY_BUFFER, gpu.uvbo);
        glBufferData(
            GL_ARRAY_BUFFER,
            static_cast<GLsizeiptr>(cpu.overlayUvs.size() * sizeof(float)),
            cpu.overlayUvs.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        gpu.hasOverlayUvs = true;
      } else {
        glDisableVertexAttribArray(1);
        glVertexAttrib2f(1, -1.0f, -1.0f);
      }

      if (!cpu.indices.empty()) {
        glGenBuffers(1, &gpu.ibo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.ibo);
        glBufferData(
            GL_ELEMENT_ARRAY_BUFFER,
            static_cast<GLsizeiptr>(cpu.indices.size() * sizeof(uint32_t)),
            cpu.indices.data(), GL_STATIC_DRAW);
        gpu.indexed = true;
        gpu.count = static_cast<GLsizei>(cpu.indices.size());
      } else {
        gpu.count = static_cast<GLsizei>(cpu.positions.size() / 3);
      }
      glBindVertexArray(0);
      pGpu->primitives.push_back(gpu);
    }
    return pGpu;
  }

  void free(Tile& /*tile*/, void* pLoadThreadResult,
            void* pMainThreadResult) noexcept override {
    delete static_cast<CpuTile*>(pLoadThreadResult);
    auto* pGpu = static_cast<GpuTile*>(pMainThreadResult);
    if (!pGpu) {
      return;
    }
    for (GpuPrimitive& p : pGpu->primitives) {
      glDeleteBuffers(1, &p.vbo);
      if (p.uvbo) glDeleteBuffers(1, &p.uvbo);
      if (p.ibo) glDeleteBuffers(1, &p.ibo);
      glDeleteVertexArrays(1, &p.vao);
    }
    delete pGpu;
  }

  void* prepareRasterInLoadThread(CesiumImage::ImageAsset& image,
                                  const std::any& /*rendererOptions*/) override {
    if (image.width <= 0 || image.height <= 0 || image.bytesPerChannel != 1) {
      return nullptr;
    }
    auto* pCpu = new CpuRaster();
    pCpu->width = image.width;
    pCpu->height = image.height;
    const size_t pixels =
        static_cast<size_t>(image.width) * static_cast<size_t>(image.height);
    if (image.channels == 4) {
      pCpu->rgba = std::move(image.pixelData);
    } else {
      // Expand 1-3 channel images to RGBA.
      pCpu->rgba.resize(pixels * 4);
      const size_t c = static_cast<size_t>(image.channels);
      for (size_t i = 0; i < pixels; ++i) {
        const std::byte* src = image.pixelData.data() + i * c;
        std::byte* dst = pCpu->rgba.data() + i * 4;
        dst[0] = src[0];
        dst[1] = c > 1 ? src[1] : src[0];
        dst[2] = c > 2 ? src[2] : src[0];
        dst[3] = std::byte{255};
      }
    }
    if (pCpu->rgba.size() < pixels * 4) {
      delete pCpu;
      return nullptr;
    }
    return pCpu;
  }

  void* prepareRasterInMainThread(RasterOverlayTile& /*rasterTile*/,
                                  void* pLoadThreadResult) override {
    std::unique_ptr<CpuRaster> pCpu(static_cast<CpuRaster*>(pLoadThreadResult));
    if (!pCpu) {
      return nullptr;
    }
    auto* pHandle = new GpuRasterHandle{std::make_shared<GpuRaster>()};
    GpuRaster* pGpu = pHandle->pRaster.get();
    glGenTextures(1, &pGpu->texture);
    glBindTexture(GL_TEXTURE_2D, pGpu->texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, pCpu->width, pCpu->height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, pCpu->rgba.data());
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return pHandle;
  }

  void freeRaster(const RasterOverlayTile& /*rasterTile*/,
                  void* pLoadThreadResult,
                  void* pMainThreadResult) noexcept override {
    delete static_cast<CpuRaster*>(pLoadThreadResult);
    auto* pHandle = static_cast<GpuRasterHandle*>(pMainThreadResult);
    if (pHandle) {
      pHandle->pRaster->freed = true;
      delete pHandle;  // the texture goes once no tile uses it any more
    }
  }

  // Note: the void* passed to attach and detach is the raster tile's renderer
  // resources (what prepareRasterInMainThread returned), not the geometry
  // tile's. The geometry tile's resources come from its content.
  static GpuTile* geometryResources(const Tile& tile) {
    const TileRenderContent* pRender = tile.getContent().getRenderContent();
    return pRender ? static_cast<GpuTile*>(pRender->getRenderResources())
                   : nullptr;
  }

  void attachRasterInMainThread(const Tile& tile,
                                int32_t overlayTextureCoordinateID,
                                const RasterOverlayTile& rasterTile,
                                void* pMainThreadRendererResources,
                                const glm::dvec2& translation,
                                const glm::dvec2& scale) override {
    GpuTile* pGpu = geometryResources(tile);
    auto* pHandle = static_cast<GpuRasterHandle*>(pMainThreadRendererResources);
    if (!pGpu || !pHandle || overlayTextureCoordinateID != 0) {
      return;
    }

    // Check that this imagery actually covers part of the tile.
    const std::optional<GlobeRectangle> geometryRectangle =
        Cesium3DTiles::estimateGlobeRectangle(tile.getBoundingVolume());
    if (geometryRectangle) {
      const CesiumGeometry::Rectangle projected = projectRectangleSimple(
          rasterTile.getTileProvider().getProjection(), *geometryRectangle);
      if (!projected.overlaps(rasterTile.getRectangle())) {
        ++gDiagnostics.mismatchedAttachments;
      }
    }
    // A geometry tile can have several raster mappings, and while their own
    // imagery loads, several of them may attach the same ancestor raster
    // tile. Cesium Native pairs every attach with one detach, so keep one
    // entry per attach. Entries are ordered from the coarsest (covering the
    // most of the tile) to the finest, which is the order they are drawn in,
    // so detailed imagery ends up on top.
    RasterAttachment attachment{&rasterTile, pHandle->pRaster,
                                glm::vec2(translation), glm::vec2(scale)};
    const double coverage = 1.0 / std::max(1e-12, scale.x * scale.y);
    auto it = std::find_if(
        pGpu->rasters.begin(), pGpu->rasters.end(),
        [&](const RasterAttachment& a) {
          return 1.0 / std::max(1e-12, double(a.scale.x) * a.scale.y) <
                 coverage;
        });
    pGpu->rasters.insert(it, attachment);
  }

  void detachRasterInMainThread(const Tile& tile,
                                int32_t /*overlayTextureCoordinateID*/,
                                const RasterOverlayTile& rasterTile,
                                void* /*pMainThreadRendererResources*/) noexcept
      override {
    GpuTile* pGpu = geometryResources(tile);
    if (!pGpu) {
      return;
    }
    // Remove one entry: other mappings may still use the same raster tile.
    auto it = std::find_if(
        pGpu->rasters.begin(), pGpu->rasters.end(),
        [&](const RasterAttachment& a) { return a.pRasterTile == &rasterTile; });
    if (it != pGpu->rasters.end()) {
      pGpu->rasters.erase(it);
    }
  }
};

// ---------------------------------------------------------------------------
// Shaders
// ---------------------------------------------------------------------------

const char* kVertexShader = R"(#version 300 es
layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec2 aOverlayUv;
uniform mat4 uModelView;
uniform mat4 uProjection;
uniform vec2 uTranslation;
uniform vec2 uScale;
out vec2 vUv;
out vec3 vEye;
invariant gl_Position;
void main() {
  vec4 eye = uModelView * vec4(aPosition, 1.0);
  vEye = eye.xyz;
  vUv = aOverlayUv * uScale + uTranslation;
  gl_Position = uProjection * eye;
}
)";

// The overlay coordinate's v axis points north, while image row 0 is the
// northern edge, so v is flipped when sampling. Fragments outside this raster
// tile's [0,1] range belong to a neighbouring raster tile and are discarded,
// with a small tolerance so that rounding at a tile's own edge doesn't punch
// a line of holes into it. The first (coarsest) raster on a tile is not
// trimmed: it covers the whole tile, extending its edge pixels, because a
// combined raster tile's rectangle can fall a fraction of a pixel short of
// the geometry tile, which would otherwise leave dark slivers at the edges.
const char* kFragmentShader = R"(#version 300 es
precision highp float;
in vec2 vUv;
in vec3 vEye;
uniform sampler2D uImage;
uniform bool uHasImage;
uniform bool uTrim;
out vec4 fragColor;
void main() {
  vec3 color;
  if (uHasImage) {
    const float e = 1e-3;
    if (uTrim && (vUv.x < -e || vUv.x > 1.0 + e || vUv.y < -e || vUv.y > 1.0 + e)) discard;
    vec2 uv = clamp(vUv, 0.0, 1.0);
    color = texture(uImage, vec2(uv.x, 1.0 - uv.y)).rgb;
  } else {
    // Placeholder while imagery loads: shade by facing ratio.
    vec3 n = normalize(cross(dFdx(vEye), dFdy(vEye)));
    float facing = abs(dot(n, normalize(-vEye)));
    color = mix(vec3(0.08, 0.13, 0.22), vec3(0.18, 0.28, 0.42), facing);
  }
  fragColor = vec4(color, 1.0);
}
)";

GLuint compileShader(GLenum type, const char* source) {
  GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[2048];
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    std::fprintf(stderr, "Shader compile error: %s\n", log);
  }
  return shader;
}

GLuint createProgram() {
  GLuint program = glCreateProgram();
  GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
  GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
  glAttachShader(program, vs);
  glAttachShader(program, fs);
  glLinkProgram(program);
  GLint ok = 0;
  glGetProgramiv(program, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[2048];
    glGetProgramInfoLog(program, sizeof(log), nullptr, log);
    std::fprintf(stderr, "Program link error: %s\n", log);
  }
  glDeleteShader(vs);
  glDeleteShader(fs);
  return program;
}

// ---------------------------------------------------------------------------
// Camera
// ---------------------------------------------------------------------------

// An orbit camera around a target point on the ellipsoid surface.
struct OrbitCamera {
  double longitude = glm::radians(10.0);  // target, radians
  double latitude = glm::radians(50.0);
  double range = 2.0e7;                   // metres from target to eye
  double heading = 0.0;                   // radians, clockwise from north
  double tilt = 0.0;                      // radians, 0 = looking straight down

  glm::dvec3 position, direction, up;

  void update(const Ellipsoid& ellipsoid) {
    const glm::dvec3 target =
        ellipsoid.cartographicToCartesian(Cartographic(longitude, latitude, 0.0));
    const glm::dvec3 upAxis = ellipsoid.geodeticSurfaceNormal(target);
    const glm::dvec3 east =
        glm::normalize(glm::dvec3(-std::sin(longitude), std::cos(longitude), 0.0));
    const glm::dvec3 north = glm::cross(upAxis, east);
    const glm::dvec3 forward = north * std::cos(heading) + east * std::sin(heading);

    direction = -upAxis * std::cos(tilt) + forward * std::sin(tilt);
    up = forward * std::cos(tilt) + upAxis * std::sin(tilt);
    position = target - direction * range;
  }

  // Basis vectors along the ground for panning.
  void groundAxes(glm::dvec2& forwardEN, glm::dvec2& rightEN) const {
    forwardEN = glm::dvec2(std::sin(heading), std::cos(heading));
    rightEN = glm::dvec2(std::cos(heading), -std::sin(heading));
  }
};

// ---------------------------------------------------------------------------
// Application state
// ---------------------------------------------------------------------------

struct App {
  std::shared_ptr<MainLoopTaskProcessor> pTaskProcessor;
  std::unique_ptr<AsyncSystem> pAsyncSystem;
  std::shared_ptr<WebAssetAccessor> pAssetAccessor;
  std::shared_ptr<GlobeRenderResources> pRenderResources;
  std::shared_ptr<CreditSystem> pCreditSystem;
  std::unique_ptr<Tileset> pTileset;
  IntrusivePointer<RasterOverlay> pOverlay;

  EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context = 0;
  GLuint program = 0;
  GLint uModelView = -1, uProjection = -1, uTranslation = -1, uScale = -1,
        uImage = -1, uHasImage = -1, uTrim = -1;

  OrbitCamera camera;
  int width = 1, height = 1;
  double pixelRatio = 1.0;

  // Input
  bool dragging = false;
  bool rotating = false;
  double lastX = 0.0, lastY = 0.0;
  double pinchDistance = 0.0;
  double pinchMidX = 0.0, pinchMidY = 0.0;

  double lastStatsTime = 0.0;
  double lastFrameTime = 0.0;
  int lastLoadQueue = 0;  // tiles waiting to load, from the last update
};

App* gApp = nullptr;

const Ellipsoid& ellipsoid() { return Ellipsoid::WGS84; }

double verticalFov() { return glm::radians(50.0); }

double metresPerPixel(const App& app) {
  return 2.0 * app.camera.range * std::tan(verticalFov() * 0.5) /
         std::max(1.0, static_cast<double>(app.height) / app.pixelRatio);
}

void pan(App& app, double dxCss, double dyCss) {
  const double mpp = metresPerPixel(app);
  glm::dvec2 forward, right;
  app.camera.groundAxes(forward, right);
  // Dragging right moves the ground right, so the target moves left.
  const glm::dvec2 moveEN = (-dxCss * right + dyCss * forward) * mpp;
  const double radius = ellipsoid().getMaximumRadius();
  app.camera.latitude += moveEN.y / radius;
  app.camera.latitude =
      std::clamp(app.camera.latitude, glm::radians(-89.0), glm::radians(89.0));
  app.camera.longitude +=
      moveEN.x / (radius * std::max(0.01, std::cos(app.camera.latitude)));
  app.camera.longitude =
      std::remainder(app.camera.longitude, 2.0 * glm::pi<double>());
}

void zoom(App& app, double factor) {
  app.camera.range = std::clamp(app.camera.range * factor, 30.0, 4.0e7);
}

void rotate(App& app, double dxCss, double dyCss) {
  app.camera.heading += dxCss * 0.005;
  app.camera.tilt =
      std::clamp(app.camera.tilt + dyCss * 0.005, 0.0, glm::radians(80.0));
}

// Imagery layers:
//   0  Natural Earth II, bundled with the page (public domain, levels 0-2).
//      Works where the page may not fetch from other hosts.
//   1  Esri World Imagery (online)
//   2  Esri World Street Map (online)
void setImagery(App& app, int layer) {
  if (app.pOverlay) {
    app.pTileset->getOverlays().remove(app.pOverlay);
    app.pOverlay = nullptr;
  }

  if (layer == 0) {
    // Resolve the bundled tiles against the page's own URL.
    char* base = static_cast<char*>(EM_ASM_PTR({
      return stringToNewUTF8(new URL('NaturalEarthII/', document.baseURI).href);
    }));
    const std::string url(base);
    std::free(base);
    TileMapServiceRasterOverlayOptions options;
    options.credit = "Natural Earth II (public domain)";
    options.fileExtension = "jpg";
    app.pOverlay = new TileMapServiceRasterOverlay("natural-earth", url, {},
                                                   options);
  } else {
    // Cesium Native numbers quadtree rows from the south, so {y} is the TMS
    // row. Esri, like most web map tile services, counts rows from the north:
    // that is {reverseY}.
    UrlTemplateRasterOverlayOptions options;
    options.maximumLevel = 19;
    std::string url;
    if (layer == 2) {
      url = "https://server.arcgisonline.com/ArcGIS/rest/services/"
            "World_Street_Map/MapServer/tile/{z}/{reverseY}/{x}";
      options.credit = "Esri, HERE, Garmin, USGS, Intermap, INCREMENT P, "
                       "NRCan, Esri Japan, METI, Esri China (Hong Kong), Esri "
                       "Korea, Esri (Thailand), NGCC, (c) OpenStreetMap "
                       "contributors, and the GIS User Community";
    } else {
      url = "https://server.arcgisonline.com/ArcGIS/rest/services/"
            "World_Imagery/MapServer/tile/{z}/{reverseY}/{x}";
      options.credit = "Esri, Maxar, Earthstar Geographics, and the GIS User "
                       "Community";
    }
    // An optional query string for the tile URLs (?tq=... on the page), used
    // by the benchmark to keep runs from sharing the browser's tile cache.
    char* tq = static_cast<char*>(EM_ASM_PTR({
      const v = new URLSearchParams(location.search).get('tq');
      return v ? stringToNewUTF8(v) : 0;
    }));
    if (tq) {
      url += "?tq=" + std::string(tq);
      std::free(tq);
    }
    app.pOverlay = new UrlTemplateRasterOverlay("esri", url, {}, options);
  }
  app.pTileset->getOverlays().add(app.pOverlay);
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------

void resizeCanvas(App& app) {
  double cssW = 0.0, cssH = 0.0;
  emscripten_get_element_css_size("#canvas", &cssW, &cssH);
  app.pixelRatio = emscripten_get_device_pixel_ratio();
  const int w = std::max(1, static_cast<int>(std::round(cssW * app.pixelRatio)));
  const int h = std::max(1, static_cast<int>(std::round(cssH * app.pixelRatio)));
  if (w != app.width || h != app.height) {
    app.width = w;
    app.height = h;
    emscripten_set_canvas_element_size("#canvas", w, h);
  }
}

void drawTile(App& app, const Tile& tile, const glm::dmat4& view) {
  const TileRenderContent* pRender = tile.getContent().getRenderContent();
  if (!pRender) {
    return;
  }
  auto* pGpu = static_cast<GpuTile*>(pRender->getRenderResources());
  if (!pGpu) {
    return;
  }
  for (const GpuPrimitive& prim : pGpu->primitives) {
    // Compose in double precision, then drop to float: vertex positions are
    // relative to the tile, so the large ECEF offsets cancel out here.
    const glm::mat4 modelView = glm::mat4(view * prim.modelMatrix);
    glUniformMatrix4fv(app.uModelView, 1, GL_FALSE, glm::value_ptr(modelView));
    glBindVertexArray(prim.vao);

    auto draw = [&]() {
      if (prim.indexed) {
        glDrawElements(GL_TRIANGLES, prim.count, GL_UNSIGNED_INT, nullptr);
      } else {
        glDrawArrays(GL_TRIANGLES, 0, prim.count);
      }
    };

    // Base pass over the whole tile, so that parts not (yet) covered by
    // imagery never leave a hole to the far side of the globe.
    glUniform1i(app.uHasImage, 0);
    draw();

    if (prim.hasOverlayUvs && !pGpu->rasters.empty()) {
      // One pass per attached raster tile, coarsest first. Each pass draws
      // only the part of the geometry tile that its raster tile covers.
      glUniform1i(app.uHasImage, 1);
      bool first = true;
      for (const RasterAttachment& raster : pGpu->rasters) {
        glUniform1i(app.uTrim, first ? 0 : 1);
        first = false;
        if (raster.pRaster->freed) {
          ++gDiagnostics.staleAttachments;
        }
        glBindTexture(GL_TEXTURE_2D, raster.pRaster->texture);
        glUniform2fv(app.uTranslation, 1, glm::value_ptr(raster.translation));
        glUniform2fv(app.uScale, 1, glm::value_ptr(raster.scale));
        draw();
      }
    }
  }
}

void publishStats(App& app, const ViewUpdateResult& result) {
  const double now = emscripten_get_now();
  if (now - app.lastStatsTime < 250.0) {
    return;
  }
  app.lastStatsTime = now;

  const glm::dvec3 eye = app.camera.position;
  const std::optional<Cartographic> carto =
      ellipsoid().cartesianToCartographic(eye);
  const double altitude = carto ? carto->height : 0.0;

  std::string credits;
  CreditSystem& cs = *app.pCreditSystem;
  for (const Credit& credit : cs.getSnapshot().currentCredits) {
    if (!credits.empty()) credits += " · ";
    credits += cs.getHtml(credit);
  }

  // clang-format off
  EM_ASM({
    if (window.globeStats) {
      window.globeStats({
        tilesRendered: $0, tilesLoading: $1, tilesLoaded: $2,
        tasks: $3, requests: $4,
        lon: $5, lat: $6, altitude: $7,
        heading: $8, tilt: $9,
        credits: UTF8ToString($10),
        staleRasterDraws: $11, mismatchedAttachments: $12
      });
    }
  },
  static_cast<int>(result.tilesToRenderThisFrame.size()),
  result.workerThreadTileLoadQueueLength + result.mainThreadTileLoadQueueLength,
  app.pTileset->getNumberOfTilesLoaded(),
  static_cast<int>(app.pTaskProcessor->pending()),
  static_cast<int>(app.pAssetAccessor->activeRequests()),
  glm::degrees(app.camera.longitude), glm::degrees(app.camera.latitude),
  altitude, glm::degrees(app.camera.heading), glm::degrees(app.camera.tilt),
  credits.c_str(), gDiagnostics.staleAttachments,
  gDiagnostics.mismatchedAttachments);
  // clang-format on
}

void frame(void* userData) {
  App& app = *static_cast<App*>(userData);

  const double now = emscripten_get_now();
  const float deltaSeconds =
      app.lastFrameTime > 0.0
          ? static_cast<float>((now - app.lastFrameTime) / 1000.0)
          : 0.0f;
  app.lastFrameTime = now;

  resizeCanvas(app);
  app.camera.update(ellipsoid());

  // Background work: run queued tasks, then main-thread continuations.
  app.pTaskProcessor->runFor(8.0);
  app.pAsyncSystem->dispatchMainThreadTasks();

  const double aspect =
      static_cast<double>(app.width) / static_cast<double>(app.height);
  const double vfov = verticalFov();
  const double hfov = 2.0 * std::atan(std::tan(vfov * 0.5) * aspect);

  const ViewState viewState(app.camera.position, app.camera.direction,
                            app.camera.up,
                            glm::dvec2(app.width, app.height), hfov, vfov,
                            ellipsoid());
  const ViewUpdateResult& result = app.pTileset->updateViewGroup(
      app.pTileset->getDefaultViewGroup(), {viewState}, deltaSeconds);
  app.pTileset->loadTiles();
  app.lastLoadQueue = result.workerThreadTileLoadQueueLength +
                      result.mainThreadTileLoadQueueLength;

  // Near and far planes: nothing on a bare ellipsoid is closer than the
  // camera's height, and nothing visible is farther than the horizon.
  const std::optional<Cartographic> carto =
      ellipsoid().cartesianToCartographic(app.camera.position);
  const double height = std::max(1.0, carto ? carto->height : app.camera.range);
  const double radius = ellipsoid().getMaximumRadius();
  const double horizon =
      std::sqrt(std::max(0.0, (radius + height) * (radius + height) -
                                  radius * radius));
  const double nearPlane = std::max(0.5, height * 0.5);
  const double farPlane = std::max(nearPlane * 2.0, horizon * 1.05 + 1000.0);

  const glm::dmat4 view = glm::lookAt(
      app.camera.position, app.camera.position + app.camera.direction,
      app.camera.up);
  const glm::mat4 projection =
      glm::mat4(glm::perspective(vfov, aspect, nearPlane, farPlane));

  glViewport(0, 0, app.width, app.height);
  glClearColor(0.01f, 0.015f, 0.03f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  glEnable(GL_DEPTH_TEST);
  glDepthFunc(GL_LEQUAL);
  glDisable(GL_CULL_FACE);

  glUseProgram(app.program);
  glUniformMatrix4fv(app.uProjection, 1, GL_FALSE,
                     glm::value_ptr(projection));
  glUniform1i(app.uImage, 0);
  glActiveTexture(GL_TEXTURE0);

  for (const Tile::ConstPointer& pTile : result.tilesToRenderThisFrame) {
    drawTile(app, *pTile, view);
  }
  glBindVertexArray(0);

  publishStats(app, result);
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

EM_BOOL onMouseDown(int, const EmscriptenMouseEvent* e, void* userData) {
  App& app = *static_cast<App*>(userData);
  app.lastX = e->targetX;
  app.lastY = e->targetY;
  if (e->button == 2 || e->button == 1 || e->shiftKey || e->ctrlKey) {
    app.rotating = true;
  } else if (e->button == 0) {
    app.dragging = true;
  }
  return EM_TRUE;
}

EM_BOOL onMouseUp(int, const EmscriptenMouseEvent*, void* userData) {
  App& app = *static_cast<App*>(userData);
  app.dragging = false;
  app.rotating = false;
  return EM_FALSE;
}

EM_BOOL onMouseMove(int, const EmscriptenMouseEvent* e, void* userData) {
  App& app = *static_cast<App*>(userData);
  const double dx = e->targetX - app.lastX;
  const double dy = e->targetY - app.lastY;
  app.lastX = e->targetX;
  app.lastY = e->targetY;
  if (app.dragging) {
    pan(app, dx, dy);
  } else if (app.rotating) {
    rotate(app, dx, dy);
  }
  return app.dragging || app.rotating ? EM_TRUE : EM_FALSE;
}

EM_BOOL onWheel(int, const EmscriptenWheelEvent* e, void* userData) {
  App& app = *static_cast<App*>(userData);
  double delta = e->deltaY;
  if (e->deltaMode == DOM_DELTA_LINE) delta *= 40.0;
  if (e->deltaMode == DOM_DELTA_PAGE) delta *= 800.0;
  zoom(app, std::pow(1.0015, delta));
  return EM_TRUE;
}

EM_BOOL onTouch(int type, const EmscriptenTouchEvent* e, void* userData) {
  App& app = *static_cast<App*>(userData);
  int active[2];
  int n = 0;
  for (int i = 0; i < e->numTouches && n < 2; ++i) {
    if (type == EMSCRIPTEN_EVENT_TOUCHEND && e->touches[i].isChanged) continue;
    active[n++] = i;
  }
  if (n == 1) {
    const auto& t = e->touches[active[0]];
    if (type == EMSCRIPTEN_EVENT_TOUCHMOVE && app.dragging) {
      pan(app, t.targetX - app.lastX, t.targetY - app.lastY);
    }
    app.lastX = t.targetX;
    app.lastY = t.targetY;
    app.dragging = true;
    app.pinchDistance = 0.0;
  } else if (n == 2) {
    const auto& a = e->touches[active[0]];
    const auto& b = e->touches[active[1]];
    const double dist = std::hypot(double(a.targetX - b.targetX),
                                   double(a.targetY - b.targetY));
    const double midX = 0.5 * (a.targetX + b.targetX);
    const double midY = 0.5 * (a.targetY + b.targetY);
    if (type == EMSCRIPTEN_EVENT_TOUCHMOVE && app.pinchDistance > 0.0) {
      zoom(app, app.pinchDistance / std::max(1.0, dist));
      rotate(app, 0.0, midY - app.pinchMidY);
    }
    app.pinchDistance = dist;
    app.pinchMidX = midX;
    app.pinchMidY = midY;
    app.dragging = false;
  } else {
    app.dragging = false;
    app.pinchDistance = 0.0;
  }
  return EM_TRUE;
}

} // namespace

// ---------------------------------------------------------------------------
// JavaScript API
// ---------------------------------------------------------------------------

extern "C" {

EMSCRIPTEN_KEEPALIVE void globe_fly_to(double lonDeg, double latDeg,
                                       double rangeMetres, double headingDeg,
                                       double tiltDeg) {
  if (!gApp) return;
  gApp->camera.longitude = glm::radians(lonDeg);
  gApp->camera.latitude = glm::radians(std::clamp(latDeg, -89.0, 89.0));
  gApp->camera.range = std::clamp(rangeMetres, 30.0, 4.0e7);
  gApp->camera.heading = glm::radians(headingDeg);
  gApp->camera.tilt = glm::radians(std::clamp(tiltDeg, 0.0, 80.0));
}

EMSCRIPTEN_KEEPALIVE void globe_set_imagery(int layer) {
  if (!gApp) return;
  setImagery(*gApp, layer);
}

// Work still outstanding: queued tile loads, background tasks and open
// requests. Zero means the current view is fully loaded.
EMSCRIPTEN_KEEPALIVE int globe_pending_work() {
  if (!gApp) return -1;
  return gApp->lastLoadQueue +
         static_cast<int>(gApp->pTaskProcessor->pending()) +
         gApp->pAssetAccessor->activeRequests();
}

EMSCRIPTEN_KEEPALIVE void globe_zoom(double factor) {
  if (!gApp) return;
  zoom(*gApp, factor);
}

EMSCRIPTEN_KEEPALIVE void globe_set_max_sse(double sse) {
  if (!gApp) return;
  gApp->pTileset->getOptions().maximumScreenSpaceError = std::max(0.5, sse);
}

} // extern "C"

int main() {
  auto* pApp = new App();
  gApp = pApp;
  App& app = *pApp;

  EmscriptenWebGLContextAttributes attrs;
  emscripten_webgl_init_context_attributes(&attrs);
  attrs.majorVersion = 2;
  attrs.minorVersion = 0;
  attrs.antialias = EM_TRUE;
  attrs.depth = EM_TRUE;
  attrs.alpha = EM_FALSE;
  app.context = emscripten_webgl_create_context("#canvas", &attrs);
  if (app.context <= 0) {
    EM_ASM({
      if (window.globeError) window.globeError("WebGL 2 is not available in this browser.");
    });
    return 1;
  }
  emscripten_webgl_make_context_current(app.context);

  app.program = createProgram();
  app.uModelView = glGetUniformLocation(app.program, "uModelView");
  app.uProjection = glGetUniformLocation(app.program, "uProjection");
  app.uTranslation = glGetUniformLocation(app.program, "uTranslation");
  app.uScale = glGetUniformLocation(app.program, "uScale");
  app.uImage = glGetUniformLocation(app.program, "uImage");
  app.uHasImage = glGetUniformLocation(app.program, "uHasImage");
  app.uTrim = glGetUniformLocation(app.program, "uTrim");

  app.pTaskProcessor = std::make_shared<MainLoopTaskProcessor>();
  app.pAsyncSystem = std::make_unique<AsyncSystem>(app.pTaskProcessor);
  app.pAssetAccessor = std::make_shared<WebAssetAccessor>();
  app.pRenderResources = std::make_shared<GlobeRenderResources>();
  app.pCreditSystem = std::make_shared<CreditSystem>();

  TilesetExternals externals{
      .pAssetAccessor = app.pAssetAccessor,
      .pPrepareRendererResources = app.pRenderResources,
      .asyncSystem = *app.pAsyncSystem,
      .pCreditSystem = app.pCreditSystem,
  };

  TilesetOptions options;
  // Cesium Native's ellipsoid tiles carry 8x the geometric error CesiumJS
  // gives the same quadtree tile, so 16 here matches CesiumJS's default
  // detail (2). With 2 it refines three levels deeper: ~64x the tiles.
  options.maximumScreenSpaceError = 16.0;
  options.maximumSimultaneousTileLoads = 12;
  options.loadingDescendantLimit = 20;
  options.forbidHoles = false;
  options.enableOcclusionCulling = false;
  options.maximumCachedBytes = 256LL * 1024 * 1024;

  app.pTileset = EllipsoidTilesetLoader::createTileset(externals, options);
  setImagery(app, 1);

  emscripten_set_mousedown_callback("#canvas", pApp, EM_TRUE, onMouseDown);
  emscripten_set_mouseup_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, pApp, EM_TRUE,
                                  onMouseUp);
  emscripten_set_mousemove_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, pApp,
                                    EM_TRUE, onMouseMove);
  emscripten_set_wheel_callback("#canvas", pApp, EM_TRUE, onWheel);
  emscripten_set_touchstart_callback("#canvas", pApp, EM_TRUE, onTouch);
  emscripten_set_touchmove_callback("#canvas", pApp, EM_TRUE, onTouch);
  emscripten_set_touchend_callback("#canvas", pApp, EM_TRUE, onTouch);
  emscripten_set_touchcancel_callback("#canvas", pApp, EM_TRUE, onTouch);

  EM_ASM({
    if (window.globeReady) window.globeReady();
  });

  emscripten_set_main_loop_arg(frame, pApp, 0, false);
  return 0;
}
