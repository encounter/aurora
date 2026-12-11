#include "command_processor.hpp"

#include "../gfx/pipeline_cache.hpp"
#include "../gfx/recording.hpp"
#include "../gfx/resources.hpp"
#include "../internal.hpp"
#include "dolphin/gd/GDGeometry.h"
#include "dolphin/gx/GXAurora.h"
#include "gx.hpp"
#include "pipeline.hpp"
#include "readback.hpp"
#include "regs.hpp"
#include "shader_info.hpp"
#include "texture.hpp"
#include "uber.hpp"

#include <tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <unordered_map>
#include <cstdlib>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace aurora::gx::fifo {
namespace {
constexpr Module Log{"aurora::gx::fifo"};

u16 prepare_idx_buffer(ByteBuffer& buf, GXPrimitive prim, u16 vtxStart, u16 vtxCount) noexcept {
  u16 numIndices = 0;
  // Incomplete primitives draw nothing on hardware. Keep the index list to whole triangles:
  // a strip/fan of fewer than 3 vertices also underflowed the reservation below (8 GiB for an
  // empty strip), and merged draws concatenate these lists, so stray indices would shift every
  // later triangle of the batch.
  if ((prim == GX_TRIANGLESTRIP || prim == GX_TRIANGLEFAN) && vtxCount < 3) {
    return 0;
  }
  // Quads: three vertices left over after the whole quads still make a triangle. The hardware
  // assembles a quad's first triangle as soon as its third vertex arrives (Dolphin's index
  // generator does the same); Rogue Leader draws a force field as 3-vertex GX_QUADS.
  bool quadTail = false;
  if (prim == GX_TRIANGLES) {
    vtxCount -= vtxCount % 3;
  } else if (prim == GX_QUADS) {
    quadTail = (vtxCount & 3u) == 3;
    vtxCount &= ~3u;
  }
  if (prim == GX_QUADS) {
    buf.reserve_extra(((vtxCount / 4) * 6 + (quadTail ? 3 : 0)) * sizeof(u16));

    for (u16 v = 0; v < vtxCount; v += 4) {
      u16 idx0 = vtxStart + v;
      u16 idx1 = vtxStart + v + 1;
      u16 idx2 = vtxStart + v + 2;
      u16 idx3 = vtxStart + v + 3;

      buf.append(idx0);
      buf.append(idx1);
      buf.append(idx2);
      numIndices += 3;

      buf.append(idx2);
      buf.append(idx3);
      buf.append(idx0);
      numIndices += 3;
    }
    if (quadTail) {
      const u16 idx = vtxStart + vtxCount;
      buf.append(std::array{idx, static_cast<u16>(idx + 1), static_cast<u16>(idx + 2)});
      numIndices += 3;
    }
  } else if (prim == GX_TRIANGLES) {
    buf.reserve_extra(vtxCount * sizeof(u16));
    for (u16 v = 0; v < vtxCount; ++v) {
      const u16 idx = vtxStart + v;
      buf.append(idx);
      ++numIndices;
    }
  } else if (prim == GX_TRIANGLEFAN) {
    buf.reserve_extra(((u32(vtxCount) - 3) * 3 + 3) * sizeof(u16));
    for (u16 v = 0; v < vtxCount; ++v) {
      const u16 idx = vtxStart + v;
      if (v < 3) {
        buf.append(idx);
        ++numIndices;
        continue;
      }
      buf.append(std::array{vtxStart, static_cast<u16>(idx - 1), idx});
      numIndices += 3;
    }
  } else if (prim == GX_TRIANGLESTRIP) {
    buf.reserve_extra(((static_cast<u32>(vtxCount) - 3) * 3 + 3) * sizeof(u16));
    for (u16 v = 0; v < vtxCount; ++v) {
      const u16 idx = vtxStart + v;
      if (v < 3) {
        buf.append(idx);
        ++numIndices;
        continue;
      }
      if ((v & 1) == 0) {
        buf.append(std::array{static_cast<u16>(idx - 2), static_cast<u16>(idx - 1), idx});
      } else {
        buf.append(std::array{static_cast<u16>(idx - 1), static_cast<u16>(idx - 2), idx});
      }
      numIndices += 3;
    }
  } else if (prim == GX_LINES || prim == GX_LINESTRIP || prim == GX_POINTS) {
    buf.reserve_extra(6 * sizeof(u16));
    buf.append<u16>(0);
    buf.append<u16>(1);
    buf.append<u16>(3);
    buf.append<u16>(3);
    buf.append<u16>(2);
    buf.append<u16>(0);
    numIndices = 6;
  } else
    UNLIKELY FATAL("unsupported primitive type {}", static_cast<u32>(prim));
  return numIndices;
}

// GX FIFO opcodes - use CP_ prefix to avoid clashing with GXCommandList.h macros
constexpr u8 CP_CMD_NOP = GX_NOP;
constexpr u8 CP_CMD_LOAD_CP_REG = GX_LOAD_CP_REG;
constexpr u8 CP_CMD_LOAD_XF_REG = GX_LOAD_XF_REG;
constexpr u8 CP_CMD_LOAD_INDX_A = GX_LOAD_INDX_A;
constexpr u8 CP_CMD_LOAD_INDX_B = GX_LOAD_INDX_B;
constexpr u8 CP_CMD_LOAD_INDX_C = GX_LOAD_INDX_C;
constexpr u8 CP_CMD_LOAD_INDX_D = GX_LOAD_INDX_D;
constexpr u8 CP_CMD_CALL_DL = GX_CMD_CALL_DL;
constexpr u8 CP_CMD_INVAL_VTX = GX_CMD_INVL_VC;
constexpr u8 CP_CMD_LOAD_BP_REG = GX_LOAD_BP_REG & GX_OPCODE_MASK;

// Primitive type mask
constexpr u8 CP_OPCODE_MASK = GX_OPCODE_MASK;
constexpr u8 CP_VAT_MASK = GX_VAT_MASK;

struct FogRangeLutKey {
  std::array<u16, 10> rangeK;
  f32 rangeCenter;
  f32 renderWidth;
  u32 targetWidth;

  bool operator==(const FogRangeLutKey&) const = default;
};

struct FogRangeLutEntry {
  FogRangeLutKey key;
  std::vector<f32> factors;
};

constexpr size_t MaxFogRangeLuts = 32;
std::vector<FogRangeLutEntry> sFogRangeLuts;

struct DrawCache {
  uint64_t targetLayoutKey = 0;
  PipelineConfig config{};
  ShaderInfo shaderInfo{};
  gfx::PipelineRef pipelineRef{};
  gfx::PipelineRef uberRef{};    // the ubershader pipeline for the same fixed-function state
  bool specializedReady = false; // pipelineRef is built (it stays so)
  bool uniformUber = false;      // uniformRange holds the ubershader's block
  GXBindGroups bindGroups{};
  uint64_t bindGeneration = 0;
  GXVtxFmt fmt = GX_MAX_VTXFMT;
  u8 lineMode = 0;
  bool hasPipeline = false;
  gfx::Range uniformRange{};
  gfx::Range fogRange{};
  FogRangeLutKey fogRangeKey{};
  bool hasFogRange = false;
  GXVtxFmt lastDrawFmt = GX_MAX_VTXFMT;
  u32 zFreezePlaneGen = ~0u; // plane in the current uniform
  u32 nbtCacheGen = ~0u;     // GXState::nbtCache in the current uniform
};
DrawCache sDrawCache;

FogRangeLutKey fog_range_lut_key() noexcept {
  const auto& state = g_gxState.fog;
  const f32 logicalWidth = std::max(g_gxState.logicalViewport.width, 1.f);
  const f32 renderWidth = std::max(g_gxState.renderViewport.width, 1.f);
  return {
      .rangeK = state.rangeK,
      .rangeCenter = ((static_cast<f32>(state.rangeCenter) - g_gxState.logicalViewport.left) / logicalWidth) * 2.f -
                     1.f + (g_gxState.renderViewport.left / renderWidth) * 2.f,
      .renderWidth = renderWidth,
      .targetWidth = gfx::get_render_target_size().x,
  };
}

std::vector<f32> build_fog_range_lut(const FogRangeLutKey& key) {
  std::array<f32, 10> rangeK;
  for (u32 i = 0; i < rangeK.size(); ++i) {
    const u32 source = (i & ~1u) | (1u - (i & 1u));
    rangeK[i] = static_cast<f32>(key.rangeK[source]) / 64.f;
  }

  std::vector<f32> lut(key.targetWidth);
  for (u32 x = 0; x < key.targetWidth; ++x) {
    const f32 screenX = ((static_cast<f32>(x) + 0.5f) / key.renderWidth) * 2.f - 1.f;
    const f32 offset = screenX - key.rangeCenter;
    const f32 rangeIndex = std::clamp(9.f - std::abs(offset) * 9.f, 0.f, 9.f);
    const u32 lower = static_cast<u32>(rangeIndex);
    const u32 upper = std::min(lower + 1, 9u);
    const f32 fraction = rangeIndex - static_cast<f32>(lower);
    const f32 k = std::max(rangeK[lower] * (1.f - fraction) + rangeK[upper] * fraction, 0.000001f);
    lut[x] = std::sqrt(offset * offset + k * k) / k;
  }
  return lut;
}

const std::vector<f32>& resolve_fog_range_lut(const FogRangeLutKey& key) {
  for (const auto& entry : sFogRangeLuts) {
    if (entry.key == key) {
      return entry.factors;
    }
  }
  if (sFogRangeLuts.size() == MaxFogRangeLuts) {
    sFogRangeLuts.erase(sFogRangeLuts.begin());
  }
  sFogRangeLuts.emplace_back(FogRangeLutEntry{key, build_fog_range_lut(key)});
  return sFogRangeLuts.back().factors;
}

gfx::Range push_fog_range_lut(const FogRangeLutKey& key) {
  const auto& lut = resolve_fog_range_lut(key);
  return gfx::push_storage(reinterpret_cast<const u8*>(lut.data()), lut.size() * sizeof(f32));
}

u8 line_mode_for_prim(GXPrimitive prim) noexcept {
  switch (prim) {
  case GX_LINES:
    return 1;
  case GX_LINESTRIP:
    return 2;
  case GX_POINTS:
    return 3;
  default:
    return 0;
  }
}

// zfreeze reference plane. Hardware gives primitives drawn with GenMode zfreeze the depth slope of
// the last triangle rasterized without it (games send one for the purpose, often with
// GX_CULL_ALL). Like Dolphin, take the last three vertices of each triangle draw made with
// zfreeze off, transform them as the vertex shader does, and keep their plane in render target
// pixels.
float read_component(const u8* p, GXCompType type, u8 frac, bool le) noexcept {
  const auto rd16 = [&](const u8* q) -> u16 { return le ? u16(q[0] | (q[1] << 8)) : u16((q[0] << 8) | q[1]); };
  const float scale = 1.f / static_cast<float>(1u << frac);
  switch (type) {
  case GX_U8:
    return static_cast<float>(p[0]) * scale;
  case GX_S8:
    return static_cast<float>(static_cast<s8>(p[0])) * scale;
  case GX_U16:
    return static_cast<float>(rd16(p)) * scale;
  case GX_S16:
    return static_cast<float>(static_cast<s16>(rd16(p))) * scale;
  case GX_F32: {
    const u32 v = le ? u32(p[0] | (p[1] << 8) | (p[2] << 16) | (u32(p[3]) << 24))
                     : u32((u32(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
    return std::bit_cast<float>(v);
  }
  default:
    return 0.f;
  }
}

// Where a vertex format keeps its position (and per-vertex matrix index), from the current
// vertex descriptor and attribute format.
struct PosLayout {
  bool valid = false;
  u32 posOffset = 0;
  GXAttrType posType = GX_NONE;
  GXCompType compType = GX_F32;
  u8 cnt = 3, size = 4, frac = 0;
  int mtxIdxOffset = -1; // GX_VA_PNMTXIDX in the vertex, or -1: the CP's current matrix
  const u8* array = nullptr;
  u32 arraySize = 0, arrayStride = 0;
  bool arrayLe = false;
};

PosLayout pos_layout(GXVtxFmt fmt) noexcept {
  const auto& state = g_gxState;
  const auto& vtxFmt = state.vtxFmts[fmt];
  PosLayout l;
  u32 offset = 0;
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_POS; ++i) {
    const auto attr = static_cast<GXAttr>(i);
    const auto type = state.vtxDesc[i];
    const auto& attrFmt = vtxFmt.attrs[i];
    if (type == GX_NONE) {
      continue;
    }
    if (attr == GX_VA_POS) {
      l.posOffset = offset;
      l.posType = type;
      l.compType = attrFmt.type;
      l.cnt = comp_cnt_count(attr, attrFmt.cnt);
      l.size = comp_type_size(attr, attrFmt.type);
      l.frac = attrFmt.frac;
      const auto& array = state.arrays[GX_VA_POS];
      l.array = static_cast<const u8*>(array.data);
      l.arraySize = array.size;
      l.arrayStride = array.stride;
      l.arrayLe = array.le;
      l.valid = true;
      return l;
    }
    if (attr == GX_VA_PNMTXIDX) {
      l.mtxIdxOffset = static_cast<int>(offset);
    }
    if (type == GX_DIRECT) {
      offset += comp_type_size(attr, attrFmt.type) * comp_cnt_count(attr, attrFmt.cnt);
    } else {
      offset += type == GX_INDEX8 ? 1 : 2;
    }
  }
  return l;
}

bool layout_position(const PosLayout& l, const u8* vtx, Vec4<float>& out) noexcept {
  const u8* src = vtx + l.posOffset;
  bool le = false;
  if (l.posType == GX_INDEX8 || l.posType == GX_INDEX16) {
    const u32 idx = l.posType == GX_INDEX8 ? src[0] : (u32(src[0]) << 8 | src[1]);
    const u32 at = idx * l.arrayStride;
    if (l.array == nullptr || at > l.arraySize || u32(l.size) * l.cnt > l.arraySize - at) {
      return false;
    }
    src = l.array + at;
    le = l.arrayLe;
  }
  out = {read_component(src, l.compType, l.frac, le), read_component(src + l.size, l.compType, l.frac, le),
         l.cnt == 3 ? read_component(src + 2 * l.size, l.compType, l.frac, le) : 0.f, 1.f};
  return true;
}

// XF matrix row / 3 -> the position matrix the vertex shader uses (postex_mtx)
const Mat3x4<float>& position_matrix(u32 mtx) noexcept {
  static const Mat3x4<float> identity{{1.f, 0.f, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f, 0.f}};
  if (mtx < MaxPnMtx) {
    return g_gxState.pnMtx[mtx].pos;
  }
  if (mtx < MaxPnMtx + MaxTexMtx) {
    return g_gxState.texMtxs[mtx - MaxPnMtx];
  }
  return identity; // GX_IDENTITY
}

u32 vertex_matrix(const PosLayout& l, const u8* vtx) noexcept {
  return l.mtxIdxOffset >= 0 ? vtx[l.mtxIdxOffset] / 3u : g_gxState.currentPnMtx;
}

Vec4<float> transform(const Mat3x4<float>& m, const Vec4<float>& p) noexcept {
  const auto dot4 = [](const Vec4<float>& a, const Vec4<float>& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
  };
  return {dot4(p, m.m0), dot4(p, m.m1), dot4(p, m.m2), 1.f};
}

// Model-view position of one vertex of raw vertex data, as the vertex shader computes it.
bool vertex_mv_pos(const PosLayout& l, const u8* vtx, Vec4<float>& out) noexcept {
  Vec4<float> pos;
  if (!l.valid || !layout_position(l, vtx, pos)) {
    return false;
  }
  out = transform(position_matrix(vertex_matrix(l, vtx)), pos);
  return true;
}

// Widescreen (AuroraSetDisplayAspect): how much wider the render target is than the logical
// frame buffer it stands for.
float widescreen_factor() noexcept {
  if (g_gxState.viewportPolicy == AURORA_VIEWPORT_NATIVE) {
    return 1.f;
  }
  // (every draw asks: recomputed only when the target size changes)
  static Vec2<uint32_t> lastTarget{0, 0};
  static float lastK = 1.f;
  const auto target = gfx::get_render_target_size();
  if (target.x == lastTarget.x && target.y == lastTarget.y) {
    return lastK;
  }
  lastTarget = target;
  const auto [logicalWidth, logicalHeight] = logical_fb_size();
  if (logicalWidth == 0 || logicalHeight == 0 || target.x == 0 || target.y == 0) {
    return lastK = 1.f;
  }
  const float k = (static_cast<float>(target.x) / static_cast<float>(target.y)) /
                  (static_cast<float>(logicalWidth) / static_cast<float>(logicalHeight));
  return lastK = std::abs(k - 1.f) < 0.002f ? 1.f : k;
}

// Horizontal projection scale for a draw on a widened target: 3D gets the wider field of view;
// 2D keeps its logical aspect, centered (HUD, menus, text), unless the draw spans the whole
// viewport width (backgrounds, fades, letterbox bars, render-to-texture passes), which stretch.
// Letterboxed frames with letterboxFill: how much the presentation stretches them vertically
// (the logical frame buffer's height over the XFB's lines), 1 otherwise. Only clearly letterboxed
// frames (cinematics at 304 lines, not gameplay's 450).
float letterbox_factor() noexcept {
  if (!g_gxState.letterboxFill || g_gxState.xfbHeight == 0) {
    return 1.f;
  }
  const float logicalHeight = static_cast<float>(logical_fb_size().y);
  const float lines = static_cast<float>(g_gxState.xfbHeight);
  return lines < logicalHeight * 0.85f ? logicalHeight / lines : 1.f;
}

struct ProjScale {
  float x = 1.f, y = 1.f, xOffset = 1.f, xAdd = 0.f, yAdd = 0.f;
};

// The scales the scene's (centered) perspective projection got last: screen-position sprites
// follow them.
ProjScale sScenePersp;

// A screen-position sprite: one additive quad in normalized device coordinates (identity
// orthographic projection), e.g. the engine glows (Rogue Leader's red halos around ships'
// engines) and lens flares a game places where its 3D projection puts a point. Its position
// comes from the scene's projection, its size is laid out for 4:3. (Additive only: 2D pieces
// laid out in 4:3 keep the usual treatment.)
bool is_screen_sprite(GXPrimitive prim, u32 vtxCount) noexcept {
  const auto& s = g_gxState;
  const auto& p = s.proj;
  return s.projType == GX_ORTHOGRAPHIC && prim == GX_QUADS && vtxCount == 4 && p.m0[0] == 1.f && p.m1[1] == 1.f &&
         p.m0[3] == 0.f && p.m1[3] == 0.f && s.blendMode == GX_BM_BLEND && s.blendFacDst == GX_BL_ONE;
}

// HUD anchoring: a piece whose center is this far out (NDC) and that stays on one side.
constexpr float HudAnchorCenter = 0.45f;

// Projection scales for a draw on a widened target (and in a letterboxed frame stretched to fill
// it). 3D keeps the framing the game had along the axis that fits and opens up the other: wider
// field of view on a wider target, taller for cinematics that are wider than the display.
ProjScale perspective_scale(float k, float v) noexcept {
  // A projection the game already made for the wider target (its own camera aspect widened,
  // so that it also culls for it) stays as it is. (Exactly the logical aspect times the
  // widening: other aspects, e.g. letterboxed cutscene cameras, are the game's own.)
  const float p0 = g_gxState.proj.m0[0], p2 = g_gxState.proj.m1[1];
  const auto [logicalWidth, logicalHeight] = logical_fb_size();
  const float logicalAspect = static_cast<float>(logicalWidth) / static_cast<float>(std::max(logicalHeight, 1u));
  // Its off-center shift (e.g. the HUD radar's camera, aimed at a corner) still follows the
  // 4:3 layout the rest of the HUD keeps.
  // HUD anchoring: a camera aimed off-center (its axis at x_ndc = -p1, the 4:3 layout) at a
  // side moves with the 2D HUD it belongs to.
  float xAdd = 0.f;
  if (g_gxState.hudAnchoring && p0 != 0.f) {
    const float center = -g_gxState.proj.m0[2];
    if (center > HudAnchorCenter) {
      xAdd = 1.f - 1.f / k;
    } else if (center < -HudAnchorCenter) {
      xAdd = 1.f / k - 1.f;
    }
  }
  // A letterboxed frame's own camera: the logical aspect times the letterbox stretch (4:3 *
  // 480/304 = 2.105 for 304-line cinematics). It is the game's, also on a display of about that
  // aspect: a 2.12:1 window passed the 1% test below and such frames were squeezed by 1 / v
  // (cards and movies stopped short of the top and bottom).
  const bool letterboxCamera =
      v > 1.f && p0 != 0.f && std::abs(std::abs(p2 / p0) / (logicalAspect * v) - 1.f) < 0.002f;
  if (!letterboxCamera && p0 != 0.f && std::abs(std::abs(p2 / p0) / (logicalAspect * k) - 1.f) < 0.01f) {
    return {1.f, 1.f / v, 1.f / k, xAdd};
  }
  // others the game widened itself (AuroraSetWidenedAspects)
  for (u32 i = 0; !letterboxCamera && p0 != 0.f && i < g_gxState.widenedAspectCount; ++i) {
    if (std::abs(std::abs(p2 / p0) / g_gxState.widenedAspects[i] - 1.f) < 0.002f) {
      return {1.f, 1.f / v, 1.f / k, xAdd};
    }
  }
  // shown k times wider and v times taller than the game drew it for
  const float r = k / v;
  // A target wider than the logical frame but narrower than 16:9 (16:10): 16:9's field of view across
  // and more of it up and down, as native widescreen games do - as The Twin Snakes' own camera gets
  // it (issue #44). 16:9 and wider: the wider field across.
  const float wide = (16.f / 9.f) / logicalAspect;
  if (r > 1.f && r < wide) {
    return ProjScale{1.f / wide, r / wide, 1.f, xAdd};
  }
  return r >= 1.f ? ProjScale{1.f / r, 1.f, 1.f, xAdd} : ProjScale{1.f, r, 1.f, xAdd};
}

// The picture of a letterboxed frame, drawn for a copy: cinematics render a 640x264 EFB in the
// anti-aliased pixel format, copy it to a texture and stretch that into the short XFB (Rogue
// Leader's crawl, cutscenes and credits). 2D drawn there is part of the picture (the credits'
// names), so it opens with the picture as the picture's 3D does (perspective_scale: k wider and
// v taller than it was drawn for) instead of keeping its 4:3 size around the middle of its
// viewport - a 640x480 one, whose middle row (240) lies below the 264-line picture's (132): the
// credits shrank by 304/480 toward the bottom, and their lines vanished a third of the way down
// the screen (the game drops a line as it leaves the picture's top).
constexpr float AaEfbHeight = 264.f;

ProjScale letterbox_picture_scale(float k, float v) noexcept {
  const float r = k / v;
  if (r >= 1.f) {
    return {1.f / r, 1.f};
  }
  // taller than drawn for: about the picture's middle row
  const auto& vp = g_gxState.logicalViewport;
  const float cy = vp.height > 0.f ? 1.f - 2.f * (AaEfbHeight * 0.5f - vp.top) / vp.height : 0.f;
  return {1.f, r, 1.f, 0.f, cy * (1.f - r)};
}

// 2D keeps its logical shape, centered (HUD, menus, text), unless the draw spans the whole
// viewport width (backgrounds, fades, letterbox bars, render-to-texture passes), which stretches.
// A screen-position sprite keeps its 4:3 shape around its own center, and its center goes where
// the scene's projection was moved: x' = x / k + cx (sx - 1 / k), likewise y with v.
// A whole-frame picture: a full-screen 2D draw textured with an image about as large as the
// picture (not a texture copy). A logo or still screen made for 4:3 (The Twin Snakes' Konami
// logo: one 512x448 image on one quad) keeps its 4:3 shape, centered, like other 2D; the sides
// show the clear color. Full-screen draws with small textures (filters, noise) or with copies
// of the frame (blur, glow, distortion) still cover the widened target.
// Only in a frame without the 3D scene, as one quad, and with a texture the TEV reads: layers over
// a 3D scene cover it (The Twin Snakes' cutscene static samples game memory as a 512x448 image -
// it stood in a 4:3 box over the full-width scene), and its letterbox bars, one draw of two
// untextured quads that kept the static's texture bound, stopped at the 4:3 edges.
u32 sPerspCopy = UINT32_MAX, sPerspDraws = 0; // perspective draws since display copy sPerspCopy

void note_perspective_draw() noexcept {
  if (sPerspCopy != g_gxState.dispCopyCount) {
    sPerspCopy = g_gxState.dispCopyCount;
    sPerspDraws = 0;
  }
  ++sPerspDraws;
}

bool frame_has_scene() noexcept { return sPerspCopy == g_gxState.dispCopyCount && sPerspDraws >= 20; }

bool stage_reads_texture(const TevStage& st) noexcept {
  const auto c = [](GXTevColorArg a) { return a == GX_CC_TEXC || a == GX_CC_TEXA; };
  const auto& cp = st.colorPass;
  const auto& ap = st.alphaPass;
  return c(cp.a) || c(cp.b) || c(cp.c) || c(cp.d) || ap.a == GX_CA_TEXA || ap.b == GX_CA_TEXA || ap.c == GX_CA_TEXA ||
         ap.d == GX_CA_TEXA;
}

// An image kept at its 4:3 shape that then grows past the frame's sides stays at that shape (The
// Twin Snakes' title: Start zooms its 402x104 logo toward the player; once the quad reached past
// the 4:3 sides it counted as a full-width layer and was stretched to the wide screen - the logo
// jumped wider from one frame to the next). One quad, a texture the TEV reads of at least 16x16
// that is not a copy, not additive. A layer covering the frame from its first frame (backgrounds,
// fades, filters) was never kept, so it still covers the wide screen.
struct KeptImage {
  const void* tex = nullptr;
  u32 copy = 0;  // the display copy count it was last kept at
};
std::array<KeptImage, 16> sKeptImages{};
u32 sKeptImageNext = 0;

const void* image_texture(u32 vtxCount) noexcept {
  const auto& s = g_gxState;
  if (vtxCount > 4 || (s.blendMode == GX_BM_BLEND && s.blendFacDst == GX_BL_ONE)) {
    return nullptr;
  }
  for (u32 i = 0; i < s.numTevStages && i < s.tevStages.size(); ++i) {
    const auto map = static_cast<u32>(s.tevStages[i].texMapId);
    if (map >= GX_MAX_TEXMAP || !stage_reads_texture(s.tevStages[i])) {
      continue;
    }
    const auto& obj = s.loadedTextures[map];
    if (obj.data == nullptr || s.copyTextures.contains(obj.data) || obj.width() < 16 || obj.height() < 16) {
      return nullptr;
    }
    return obj.data;
  }
  return nullptr;
}

void note_kept_image(const void* tex) noexcept {
  if (tex == nullptr) {
    return;
  }
  for (auto& k : sKeptImages) {
    if (k.tex == tex) {
      k.copy = g_gxState.dispCopyCount;
      return;
    }
  }
  sKeptImages[sKeptImageNext++ % sKeptImages.size()] = {tex, g_gxState.dispCopyCount};
}

bool kept_image_recently(const void* tex) noexcept {
  return tex != nullptr && std::any_of(sKeptImages.begin(), sKeptImages.end(), [tex](const KeptImage& k) {
           return k.tex == tex && g_gxState.dispCopyCount - k.copy <= 2;
         });
}

bool whole_frame_picture(float minY, float maxY, u32 vtxCount) noexcept {
  if (minY > -0.95f || maxY < 0.95f || vtxCount > 4 || frame_has_scene()) {
    return false;
  }
  const auto& s = g_gxState;
  // An additive layer (a glow or caustics: The Twin Snakes' title lays a 512x512 one over its
  // backdrop) is light over the frame, not a picture of it: it covers the widened target. Kept at
  // 4:3, it boxed the title's backdrop into the middle of the screen.
  if (s.blendMode == GX_BM_BLEND && s.blendFacDst == GX_BL_ONE) {
    return false;
  }
  const auto& vp = s.logicalViewport;
  bool picture = false;
  for (u32 i = 0; i < s.numTevStages && i < s.tevStages.size(); ++i) {
    const auto map = static_cast<u32>(s.tevStages[i].texMapId);
    if (map >= GX_MAX_TEXMAP || !stage_reads_texture(s.tevStages[i])) {
      continue;
    }
    const auto& obj = s.loadedTextures[map];
    if (obj.data == nullptr || s.copyTextures.contains(obj.data)) {
      return false;
    }
    if (static_cast<float>(obj.width()) >= vp.width * 0.75f && static_cast<float>(obj.height()) >= vp.height * 0.75f) {
      picture = true;
    }
  }
  if (picture) { // logged once
    static bool logged = false;
    if (!logged) {
      logged = true;
      Log.info("whole-frame picture (a full-screen image): kept at its 4:3 shape");
    }
  }
  return picture;
}

// The current scissor in NDC of the logical viewport (the 4:3 frame's own coordinates, y up).
bool scissor_ndc(float& x0, float& x1, float& y0, float& y1) noexcept {
  const auto& vp = g_gxState.logicalViewport;
  const auto& sc = g_gxState.logicalScissor;
  if (vp.width <= 0.f || vp.height <= 0.f) {
    return false;
  }
  x0 = 2.f * (static_cast<float>(sc.x) - vp.left) / vp.width - 1.f;
  x1 = 2.f * (static_cast<float>(sc.x + sc.width) - vp.left) / vp.width - 1.f;
  y0 = 1.f - 2.f * (static_cast<float>(sc.y + sc.height) - vp.top) / vp.height;
  y1 = 1.f - 2.f * (static_cast<float>(sc.y) - vp.top) / vp.height;
  return true;
}

// HUD anchoring of pieces that do not sit far enough out on their own:
// - A piece clipped to a small scissor on one side belongs to the element that scissor frames
//   (The Twin Snakes' radar: its map lines, clipped to the radar's box, go anywhere around it -
//   some moved with the box and some stayed, and the box showed part of its map).
// - A piece inside one that went to an edge (this frame or the last) goes with it (the life bar's
//   red damage mark at the bar's inner end stayed in the middle of the screen).
struct AnchoredRect {
  float minX, maxX, minY, maxY;
  bool right;
};
// [0] this frame, [1] the last, [2] the one before: a HUD window's panel missing from a frame while
// it changes (the weapon window's description panel as the row changes) still holds its EQUIP tab
std::array<std::vector<AnchoredRect>, 3> sAnchored;
// Markers that follow a target in the aiming view (the Stinger's lock diamond, target boxes and their
// corner squares): the game places them where it projects the Hind with its widened view, so their
// place spans the wide frame while their shape is the 4:3 one. Each keeps its shape and its marker's
// middle goes to where the game put it (screen-sprite style). A marker is several draws - the
// diamond's four lines, a box and its corners - that must move as one: the marker pieces of the frame
// before, joined where they touch, are the groups (they move a little from frame to frame), and a
// piece in one moves by its group's middle. (Kept at their 4:3 place they sat between the middle and
// the Hind, off by a third of its distance from the middle at 21:9 - the user's recording, 2026-11-28.)
struct MarkerRect {
  float minX, maxX, minY, maxY;
};
std::vector<MarkerRect> sMarkerPieces;  // this frame's
std::vector<MarkerRect> sMarkerGroups;  // the frame before's, joined
void group_markers() noexcept {
  const size_t n = sMarkerPieces.size();
  std::vector<size_t> parent(n);
  for (size_t i = 0; i < n; ++i) {
    parent[i] = i;
  }
  const auto find = [&parent](size_t i) {
    while (parent[i] != i) {
      i = parent[i] = parent[parent[i]];
    }
    return i;
  };
  constexpr float gap = 0.03f;
  for (size_t i = 0; i < n; ++i) {
    for (size_t j = i + 1; j < n; ++j) {
      const auto& a = sMarkerPieces[i];
      const auto& b = sMarkerPieces[j];
      if (a.minX <= b.maxX + gap && b.minX <= a.maxX + gap && a.minY <= b.maxY + gap && b.minY <= a.maxY + gap) {
        parent[find(i)] = find(j);
      }
    }
  }
  sMarkerGroups.clear();
  std::vector<int> groupOf(n, -1);
  for (size_t i = 0; i < n; ++i) {
    const size_t r = find(i);
    if (groupOf[r] < 0) {
      groupOf[r] = static_cast<int>(sMarkerGroups.size());
      sMarkerGroups.push_back(sMarkerPieces[i]);
    }
    auto& g = sMarkerGroups[static_cast<size_t>(groupOf[r])];
    const auto& p = sMarkerPieces[i];
    g = {std::min(g.minX, p.minX), std::max(g.maxX, p.maxX), std::min(g.minY, p.minY), std::max(g.maxY, p.maxY)};
  }
  sMarkerPieces.clear();
}
u32 sAnchoredFrame = 0;

// A layout drawn as single line segments (The Twin Snakes' pause screen: its frame, the brackets
// around the area name and the info panel, the rails beside the map), one draw each. Line segments
// that went to one side (this frame or the last), for the lines that join them and the corners
// they make.
struct AnchoredLine {
  float x0, y0, x1, y1;
  bool right;
};
std::array<std::vector<AnchoredLine>, 2> sAnchoredLines;
// The box a corner of two such lines spans (a horizontal and a vertical one meeting at an end,
// both gone to the same side): what is drawn in it goes with them (the area name in its bracket,
// the info panel's bars and labels in its box).
std::array<std::vector<AnchoredRect>, 2> sCornerBoxes;
constexpr float LineJoin = 0.03f; // NDC: ends this close meet (the game's lines leave small gaps)
// Pieces kept at their 4:3 place in the middle (this frame and the last): a panel's fill. Its
// border, drawn as thin pieces along its edges, stays with it (The Twin Snakes' item and weapon
// windows: the description panel's left border sits at x -0.461..-0.449, just past the middle's
// limit, its right border at 0.78 - both went to the screen's edges while the panel stayed).
std::array<std::vector<AnchoredRect>, 2> sKept;

// How long a 2D piece has held its horizontal place (its x extent, to 1/2048), in display copies; a
// piece that held it for AimStableCopies once is known as a fixed part of the layout from then on.
// The aiming view (AuroraSetHudAimView) never takes those for markers that follow a target (the
// Stinger's seeker in the middle is slanted lines like the lock diamond, but holds still).
constexpr u32 AimStableCopies = 45;
struct XPlace {
  u32 copy = 0;
  u32 run = 0;
  bool known = false;
};
std::unordered_map<u64, XPlace> sXPlaces;
u32 sXPlacesSwept = ~0u; // the display copy of the last sweep
bool x_place_known(float minX, float maxX) noexcept {
  const auto q = [](float v) { return static_cast<u64>(static_cast<uint32_t>(static_cast<int32_t>(std::lround(v * 2048.f)))); };
  const u32 now = g_gxState.dispCopyCount;
  // (snow and other particles are 2D pieces at new places every frame: places not held lately go,
  // the known ones stay - emptying all of it made the Stinger's sight jump back to its 4:3 layout)
  // At most one sweep a display copy: once the places held lately and the known ones passed the
  // limit, a sweep for every piece walked the whole table thousands of times a frame (The Twin
  // Snakes' Heliport in the snow, first-person view: 60 -> 26 fps on a Steam Deck after ~35 s,
  // x_place_known 23% of the game's time).
  if (sXPlaces.size() > 4096 && sXPlacesSwept != now) {
    sXPlacesSwept = now;
    std::erase_if(sXPlaces, [now](const auto& e) { return !e.second.known && now - e.second.copy > 4; });
    if (sXPlaces.size() > 6144) {
      std::erase_if(sXPlaces, [](const auto& e) { return !e.second.known; });
    }
  }
  XPlace& p = sXPlaces[q(minX) << 32 | q(maxX)];
  if (p.run == 0 || now - p.copy > 3) {
    p.run = 1;
  } else if (now != p.copy) {
    p.run++;
  }
  p.copy = now;
  p.known = p.known || p.run >= AimStableCopies;
  return p.known;
}

void anchored_frame() noexcept {
  if (sAnchoredFrame != g_gxState.dispCopyCount) {
    sAnchoredFrame = g_gxState.dispCopyCount;
    std::swap(sKept[0], sKept[1]);
    sKept[0].clear();
    std::swap(sAnchored[1], sAnchored[2]);
    group_markers();
    std::swap(sAnchored[0], sAnchored[1]);
    sAnchored[0].clear();
    std::swap(sAnchoredLines[0], sAnchoredLines[1]);
    sAnchoredLines[0].clear();
    std::swap(sCornerBoxes[0], sCornerBoxes[1]);
    sCornerBoxes[0].clear();
  }
}

// The side a line's end belongs to: out at a side itself, or meeting the end of a line that went
// to one (the map rails' straight parts sit just inside the middle, x -0.449, and join the angled
// parts that are out at the side). Only ends near a side join that way: the Stinger's sight joins
// a line from its pitch scale to the middle, and through it the sight's center line and its
// seeker went to the left edge (the user's recording, 2026-11-27).
int line_end_side(float x, float y) noexcept {
  if (x > HudAnchorCenter) {
    return 1;
  }
  if (x < -HudAnchorCenter) {
    return -1;
  }
  if (std::abs(x) <= 0.4f) {
    return 0;
  }
  for (const auto& list : sAnchoredLines) {
    for (const auto& l : list) {
      if ((std::abs(l.x0 - x) <= LineJoin && std::abs(l.y0 - y) <= LineJoin) ||
          (std::abs(l.x1 - x) <= LineJoin && std::abs(l.y1 - y) <= LineJoin)) {
        return l.right ? 1 : -1;
      }
    }
  }
  return 0;
}

void note_line(float x0, float y0, float x1, float y1, bool right) noexcept {
  auto& lines = sAnchoredLines[0];
  if (lines.size() >= 256) {
    return;
  }
  constexpr float axis = 0.005f;
  const bool vertical = std::abs(x0 - x1) < axis, horizontal = std::abs(y0 - y1) < axis;
  if (vertical != horizontal) {
    for (const auto& l : lines) {
      const bool lVertical = std::abs(l.x0 - l.x1) < axis, lHorizontal = std::abs(l.y0 - l.y1) < axis;
      if (l.right != right || lVertical == lHorizontal || lVertical == vertical) {
        continue; // not a corner: another side, not axis-aligned, or parallel
      }
      const auto meets = [](float ax, float ay, float bx, float by) {
        return std::abs(ax - bx) <= LineJoin && std::abs(ay - by) <= LineJoin;
      };
      if (!meets(x0, y0, l.x0, l.y0) && !meets(x0, y0, l.x1, l.y1) && !meets(x1, y1, l.x0, l.y0) &&
          !meets(x1, y1, l.x1, l.y1)) {
        continue;
      }
      const AnchoredRect box{std::min({x0, x1, l.x0, l.x1}), std::max({x0, x1, l.x0, l.x1}),
                             std::min({y0, y1, l.y0, l.y1}), std::max({y0, y1, l.y0, l.y1}), right};
      auto& boxes = sCornerBoxes[0];
      const bool known = std::any_of(boxes.begin(), boxes.end(), [&](const AnchoredRect& b) {
        return b.right == box.right && std::abs(b.minX - box.minX) < 0.001f && std::abs(b.maxX - box.maxX) < 0.001f &&
               std::abs(b.minY - box.minY) < 0.001f && std::abs(b.maxY - box.maxY) < 0.001f;
      });
      if (!known && boxes.size() < 64) {
        boxes.push_back(box);
      }
    }
  }
  lines.push_back({x0, y0, x1, y1, right});
}

// A HUD window's panel (wider than 0.8, gone to the window's side) is remembered while the window
// stays open: as the weapon window changes rows its description panel is left out for a few
// frames and its EQUIP tab, drawn before it, came back in the middle of the screen for a frame.
struct WindowPanel {
  AnchoredRect rect;
  u32 copy = 0;
};
std::vector<WindowPanel> sWindowPanels;
int sWindowPanelsSide = 0;

void note_anchored(float minX, float maxX, float minY, float maxY, bool right) noexcept {
  if (sAnchored[0].size() < 256 && maxX > minX && maxY > minY) {
    sAnchored[0].push_back({minX, maxX, minY, maxY, right});
  }
  if (g_gxState.hudWindowSide != 0 && maxX - minX > 0.8f && maxY > minY) {
    const u32 copy = g_gxState.dispCopyCount;
    for (auto& p : sWindowPanels) {
      if (std::abs(p.rect.minX - minX) < 0.01f && std::abs(p.rect.maxX - maxX) < 0.01f &&
          std::abs(p.rect.minY - minY) < 0.01f && std::abs(p.rect.maxY - maxY) < 0.01f) {
        p.copy = copy;
        return;
      }
    }
    if (sWindowPanels.size() < 8) {
      sWindowPanels.push_back({{minX, maxX, minY, maxY, right}, copy});
    }
  }
}

// A draw that fills with one color: no texture, or one of at most 8x8 (games bind a small white
// texture for untextured draws)
bool solid_fill() noexcept {
  const auto& s = g_gxState;
  if (s.numTevStages == 0 || static_cast<u32>(s.tevStages[0].texMapId) >= GX_MAX_TEXMAP) {
    return true;
  }
  const auto& obj = s.loadedTextures[static_cast<u32>(s.tevStages[0].texMapId)];
  return obj.width() <= 8 && obj.height() <= 8;
}

// (Also a bar: the item window's LIFE bar, x -0.461..0.168, 0.036 high - its left cap, a thin piece
// at -0.461..-0.445, went to the screen's edge.)
void note_kept(float minX, float maxX, float minY, float maxY) noexcept {
  const float w = maxX - minX, h = maxY - minY;
  if (sKept[0].size() < 128 && std::max(w, h) > 0.3f && std::min(w, h) > 0.02f) {
    sKept[0].push_back({minX, maxX, minY, maxY, false});
  }
}

bool border_of_kept(float minX, float maxX, float minY, float maxY) noexcept {
  constexpr float thin = 0.03f, tol = 0.03f;
  const bool vertical = maxX - minX <= thin, horizontal = maxY - minY <= thin;
  if (!vertical && !horizontal) {
    return false;
  }
  for (const auto& list : sKept) {
    for (const auto& r : list) {
      if (vertical && minY >= r.minY - tol && maxY <= r.maxY + tol &&
          ((minX >= r.minX - tol && maxX <= r.minX + tol) || (minX >= r.maxX - tol && maxX <= r.maxX + tol))) {
        return true;
      }
      if (horizontal && minX >= r.minX - tol && maxX <= r.maxX + tol &&
          ((minY >= r.minY - tol && maxY <= r.minY + tol) || (minY >= r.maxY - tol && maxY <= r.maxY + tol))) {
        return true;
      }
    }
  }
  return false;
}

// A run of equal small pieces drawn one by one goes with its neighbor already placed: the weapon
// box's magazine marks (6x10 each, 0.023 x 0.052, drawn from the box outward) - the FAMAS's 25
// reach from 0.94 to 0.35, and the four past the middle stayed there while the rest went to the
// edge with the box (the user's recording, 2026-11-27). Same height and band, same width, touching
// or half a width apart. 1: right, -1: left, 0: neither.
int chain_side(float minX, float maxX, float minY, float maxY) noexcept {
  const float w = maxX - minX, h = maxY - minY;
  if (w <= 0.f || w > 0.06f || h > 0.1f) {
    return 0;
  }
  constexpr float tol = 0.004f;
  for (const auto& list : sAnchored) {
    for (const auto& r : list) {
      if (std::abs(r.minY - minY) > tol || std::abs(r.maxY - maxY) > tol || std::abs((r.maxX - r.minX) - w) > tol) {
        continue;
      }
      if (minX <= r.maxX + w * 0.5f && maxX >= r.minX - w * 0.5f) {
        return r.right ? 1 : -1;
      }
    }
  }
  return 0;
}

// A HUD window's piece hanging from one that went to a side (this frame or the last): within its
// width, touching its top or bottom (The Twin Snakes' EQUIP tab under the description panel, the
// equipped item's box under that). 1: right, -1: left, 0: neither.
int attached_side(float minX, float maxX, float minY, float maxY) noexcept {
  constexpr float tol = 0.02f, gap = 0.03f;
  const auto hangs = [&](const AnchoredRect& r) {
    return minX >= r.minX - tol && maxX <= r.maxX + tol &&
           (std::abs(maxY - r.minY) <= gap || std::abs(minY - r.maxY) <= gap);
  };
  for (const auto& list : sAnchored) {
    for (const auto& r : list) {
      if (hangs(r)) {
        return r.right ? 1 : -1;
      }
    }
  }
  // the window's panel seen in the last 30 display copies (left out while it changes)
  for (const auto& p : sWindowPanels) {
    if (g_gxState.dispCopyCount - p.copy <= 30 && hangs(p.rect)) {
      return p.rect.right ? 1 : -1;
    }
  }
  return 0;
}

// A HUD window's grid row (The Twin Snakes' item and weapon windows: a row of 78x46 boxes, 0.31
// high, running from the window's side across the 4:3 frame - with many items five or more
// columns): a box-sized piece in the band of a box that went to that side (this frame or the last),
// further along the row, goes with it. Only the first two columns reach past the middle on their
// own; the third stayed at its 4:3 place in the middle of the screen and the fourth went to the
// other edge (the user's recording, 2026-11-26). Thin pieces in the band (the LIFE bar over the
// weapon window's top row) do not count; labels follow their box (contained / attached).
// While the window is still opening (AuroraSetHudWindowOpening) the usual HUD is drawn with it, and a
// piece reaching into the far fifth of the 4:3 frame (past 0.80) is the other side's equipped box,
// not the row: a quick tap of L / R only flashes the window, and the equipped item's box (frame
// -0.953..-0.586, icon -0.879..-0.598) went into the middle with the weapon window's row. Once the
// window is open the other box is gone, and a row's box sliding in at the far end while the row
// scrolls reaches that far: it stays with the row.
int row_side(float minX, float maxX, float minY, float maxY, int ws) noexcept {
  constexpr float tol = 0.03f;
  const float h = maxY - minY, w = maxX - minX;
  if (w > 0.5f || (g_gxState.hudWindowOpening && (ws < 0 ? maxX > 0.80f : minX < -0.80f))) {
    return 0;
  }
  for (const auto& list : sAnchored) {
    for (const auto& r : list) {
      const float rh = r.maxY - r.minY, rw = r.maxX - r.minX;
      if (r.right != (ws > 0) || rh < 0.2f || rh > 0.4f || rw > 0.5f || h < rh * 0.6f) {
        continue;
      }
      if (minY >= r.minY - tol && maxY <= r.maxY + tol && (ws < 0 ? minX >= r.minX : maxX <= r.maxX)) {
        return ws;
      }
    }
  }
  return 0;
}

// 1: inside a piece anchored right, -1: left, 0: neither
int contained_side(float minX, float maxX, float minY, float maxY) noexcept {
  constexpr float tol = 0.02f;
  for (const auto& list : sAnchored) {
    for (const auto& r : list) {
      if (minX >= r.minX - tol && maxX <= r.maxX + tol && minY >= r.minY - tol && maxY <= r.maxY + tol) {
        return r.right ? 1 : -1;
      }
    }
  }
  // In a corner's box: its middle across, all of it up and down (text images are wider than
  // their text: the area name's runs past its bracket's end)
  const float center = (minX + maxX) * 0.5f;
  for (const auto& list : sCornerBoxes) {
    for (const auto& r : list) {
      if (center >= r.minX - LineJoin && center <= r.maxX + LineJoin && minY >= r.minY - LineJoin &&
          maxY <= r.maxY + LineJoin) {
        return r.right ? 1 : -1;
      }
    }
  }
  return 0;
}

// 1: the scissor frames a HUD element at the right, -1: at the left, 0: neither
int scissor_side() noexcept {
  float x0, x1, y0, y1;
  if (!scissor_ndc(x0, x1, y0, y1) || x1 - x0 > 0.8f) {
    return 0;
  }
  const float center = (x0 + x1) * 0.5f;
  if (x0 >= 0.f && center > HudAnchorCenter) {
    return 1;
  }
  if (x1 <= 0.f && center < -HudAnchorCenter) {
    return -1;
  }
  return 0;
}

// The NDC extent (minX, maxX, minY, maxY) of vertices [first, first + count) of an orthographic draw
bool ortho_extent(GXVtxFmt fmt, const u8* verts, u32 first, u32 count, u32 vtxSize, float out[4]) noexcept {
  const auto& proj = g_gxState.proj;
  const PosLayout layout = pos_layout(fmt);
  out[0] = out[2] = 1e30f;
  out[1] = out[3] = -1e30f;
  for (u32 i = first; i < first + count; ++i) {
    Vec4<float> mv;
    if (!vertex_mv_pos(layout, verts + i * vtxSize, mv)) {
      return false;
    }
    const float w = proj.m3[0] * mv[0] + proj.m3[1] * mv[1] + proj.m3[2] * mv[2] + proj.m3[3];
    float x = proj.m0[0] * mv[0] + proj.m0[1] * mv[1] + proj.m0[2] * mv[2] + proj.m0[3];
    float y = proj.m1[0] * mv[0] + proj.m1[1] * mv[1] + proj.m1[2] * mv[2] + proj.m1[3];
    if (w != 0.f) {
      x /= w;
      y /= w;
    }
    out[0] = std::min(out[0], x);
    out[1] = std::max(out[1], x);
    out[2] = std::min(out[2], y);
    out[3] = std::max(out[3], y);
  }
  return true;
}

// Letterbox bars: one orthographic draw of two quads across the whole width, one from the top edge
// and one from the bottom edge, neither reaching the middle (The Twin Snakes' cutscenes and event
// cameras: lines 0-32 and 352-448 of its 512x448 frame, sliding in and out; the picture is drawn
// to the whole frame behind them).
// bandTop / bandBottom: the picture's band between them (NDC of the frame: the top bar's lower edge and
// the bottom bar's upper edge).
bool letterbox_bars(GXVtxFmt fmt, const u8* verts, u32 vtxCount, u32 vtxSize, GXPrimitive prim, float* bandTop = nullptr,
                    float* bandBottom = nullptr) noexcept {
  if (g_gxState.projType != GX_ORTHOGRAPHIC || prim != GX_QUADS || vtxCount != 8) {
    return false;
  }
  float a[4], b[4];
  if (!ortho_extent(fmt, verts, 0, 4, vtxSize, a) || !ortho_extent(fmt, verts, 4, 4, vtxSize, b)) {
    return false;
  }
  const auto across = [](const float* e) { return e[0] <= -0.95f && e[1] >= 0.95f; };
  const auto top = [](const float* e) { return e[3] >= 0.98f && e[2] >= 0.3f; };
  const auto bottom = [](const float* e) { return e[2] <= -0.98f && e[3] <= -0.3f; };
  if (!across(a) || !across(b)) {
    return false;
  }
  const float* t = top(a) && bottom(b) ? a : top(b) && bottom(a) ? b : nullptr;
  if (!t) {
    return false;
  }
  const float* bt = t == a ? b : a;
  if (bandTop) {
    *bandTop = t[2];
  }
  if (bandBottom) {
    *bandBottom = bt[3];
  }
  return true;
}

// Letterbox fill (AuroraSetLetterboxMode 2): the band the bars left last (by display copies: the 3D
// of a frame is drawn before its bars), and the display copy whose 3D was zoomed (its bars are left
// out; a frame that was not zoomed - the first of a letterboxed shot - keeps them, so nothing the bars
// hid shows for a frame)
u32 sBarsCopy = 0, sZoomCopy = UINT32_MAX;
bool sBarsSeen = false;
float sBandTop = 1.f, sBandBottom = -1.f;

bool fill_zoom_active() noexcept {
  return g_gxState.letterboxMode == 2 && sBarsSeen && g_gxState.dispCopyCount - sBarsCopy <= 2 &&
         sBandTop - sBandBottom > 0.2f && sBandTop - sBandBottom < 1.99f;
}

// R2_2D_LOG=<seconds>: every orthographic draw of one frame after that many seconds (counted from
// the first draw), with its extent in NDC of the 4:3 frame, primitive, vertex count, blend and first
// texture: how a 2D screen is laid out, for the widescreen layout rules here.
void log_2d_draw(GXVtxFmt fmt, const u8* verts, u32 vtxCount, u32 vtxSize, u8 prim) noexcept {
  static const double at = [] {
    const char* e = std::getenv("R2_2D_LOG");
    return e ? std::atof(e) : -1.0;
  }();
  const auto& s = g_gxState;
  if (at < 0.0 || s.projType != GX_ORTHOGRAPHIC) {
    return;
  }
  static const auto start = std::chrono::steady_clock::now();
  static u32 frame = UINT32_MAX;
  if (frame == UINT32_MAX) {
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < at) {
      return;
    }
    frame = s.dispCopyCount;
    Log.info("2D log: the frame after display copy {}", frame);
  }
  if (s.dispCopyCount != frame) {
    return;
  }
  const PosLayout layout = pos_layout(fmt);
  float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
  for (u32 i = 0; i < vtxCount; ++i) {
    Vec4<float> mv;
    if (!vertex_mv_pos(layout, verts + i * vtxSize, mv)) {
      return;
    }
    const float w = s.proj.m3[0] * mv[0] + s.proj.m3[1] * mv[1] + s.proj.m3[2] * mv[2] + s.proj.m3[3];
    const float x = s.proj.m0[0] * mv[0] + s.proj.m0[1] * mv[1] + s.proj.m0[2] * mv[2] + s.proj.m0[3];
    const float y = s.proj.m1[0] * mv[0] + s.proj.m1[1] * mv[1] + s.proj.m1[2] * mv[2] + s.proj.m1[3];
    minX = std::min(minX, w != 0.f ? x / w : x);
    maxX = std::max(maxX, w != 0.f ? x / w : x);
    minY = std::min(minY, w != 0.f ? y / w : y);
    maxY = std::max(maxY, w != 0.f ? y / w : y);
  }
  u32 tw = 0, th = 0;
  const void* tex = nullptr;
  if (s.numTevStages > 0 && static_cast<u32>(s.tevStages[0].texMapId) < GX_MAX_TEXMAP) {
    const auto& obj = s.loadedTextures[static_cast<u32>(s.tevStages[0].texMapId)];
    tw = obj.width();
    th = obj.height();
    tex = obj.data;
  }
  Log.info("2D prim {:02X} n {} x {:.3f}..{:.3f} y {:.3f}..{:.3f} blend {} {}/{} tex {}x{} {}", prim, vtxCount, minX,
           maxX, minY, maxY, static_cast<int>(s.blendMode), static_cast<int>(s.blendFacSrc),
           static_cast<int>(s.blendFacDst), tw, th, tex);
  if (prim == GX_QUADS && vtxCount > 4 && vtxCount <= 16) { // (each quad: two letterbox bars in one draw)
    for (u32 q = 0; q < vtxCount / 4; ++q) {
      float e[4];
      if (ortho_extent(fmt, verts, q * 4, 4, vtxSize, e)) {
        Log.info("2D   quad {} x {:.3f}..{:.3f} y {:.3f}..{:.3f}", q, e[0], e[1], e[2], e[3]);
      }
    }
  }
}

ProjScale ortho_scale(GXVtxFmt fmt, const u8* verts, u32 vtxCount, u32 vtxSize, GXPrimitive prim, float k,
                      float v) noexcept {
  if (g_gxState.screenSpace2D) {
    return {};
  }
  if (g_gxState.screenSpaceKept) {
    return {1.f / k, 1.f / v};
  }
  const auto& proj = g_gxState.proj;
  const PosLayout layout = pos_layout(fmt);
  float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
  for (u32 i = 0; i < vtxCount; ++i) {
    Vec4<float> mv;
    if (!vertex_mv_pos(layout, verts + i * vtxSize, mv)) {
      return {1.f / k, 1.f / v};
    }
    const float w = proj.m3[0] * mv[0] + proj.m3[1] * mv[1] + proj.m3[2] * mv[2] + proj.m3[3];
    const float x = proj.m0[0] * mv[0] + proj.m0[1] * mv[1] + proj.m0[2] * mv[2] + proj.m0[3];
    const float y = proj.m1[0] * mv[0] + proj.m1[1] * mv[1] + proj.m1[2] * mv[2] + proj.m1[3];
    const float ndc = w != 0.f ? x / w : x;
    const float ndcY = w != 0.f ? y / w : y;
    minX = std::min(minX, ndc);
    maxX = std::max(maxX, ndc);
    minY = std::min(minY, ndcY);
    maxY = std::max(maxY, ndcY);
  }
  const void* image = image_texture(vtxCount);
  if (minX <= -0.95f && maxX >= 0.95f) {
    if (whole_frame_picture(minY, maxY, vtxCount)) {
      return {1.f / k, 1.f / v};
    }
    if (kept_image_recently(image)) { // (an image growing past the sides: as before, kept)
      note_kept_image(image);
      return {1.f / k, 1.f / v};
    }
    return {};
  }
  if (v > 1.f && g_gxState.pixelFmt == GX_PF_RGB565_Z16) {
    return letterbox_picture_scale(k, v);
  }
  const float center = (minX + maxX) * 0.5f;
  if (is_screen_sprite(prim, vtxCount)) {
    const float cy = (minY + maxY) * 0.5f;
    return {1.f / k, 1.f / v, 1.f, center * (sScenePersp.x - 1.f / k), cy * (sScenePersp.y - 1.f / v)};
  }
  // HUD anchoring: x_ndc' = (x_ndc +- 1) / k -+ 1 keeps the piece's distance to its edge
  if (g_gxState.hudAnchoring) {
    anchored_frame();
    const ProjScale toRight{1.f / k, 1.f / v, 1.f, 1.f - 1.f / k};
    const ProjScale toLeft{1.f / k, 1.f / v, 1.f, 1.f / k - 1.f};
    const bool placeKnown = x_place_known(minX, maxX);
    // A bar reaching the 4:3 frame's edge on one side (half of a frame's top or bottom bar: The
    // Twin Snakes' intro scanner): its outer end goes to the screen's edge, its inner end stays
    // where the 4:3 layout puts it, so the bar joins what moved to the edge with what stayed in
    // the middle. (x' = s x + t: [a, b] -> [-1, b / k], or [a / k, 1] at the right.) Only a solid
    // fill drawn as one quad: a picture or a row of text near the edge is a piece of the HUD
    // (The Twin Snakes' equipped item and weapon boxes, a framed 78x46 image at -0.953..-0.586,
    // stretched from the screen's edge to their 4:3 inner end).
    if (maxX - minX > 0.2f && maxX - minX < 1.9f && vtxCount == 4 && solid_fill()) {
      if (minX <= -0.95f && maxX < 0.95f) {
        const float s = (maxX / k + 1.f) / (maxX - minX);
        return {s, 1.f / v, 1.f, -1.f - s * minX};
      }
      if (maxX >= 0.95f && minX > -0.95f) {
        const float s = (1.f - minX / k) / (maxX - minX);
        return {s, 1.f / v, 1.f, 1.f - s * maxX};
      }
    }
    // A window of the HUD open at one side (AuroraSetHudWindowSide; The Twin Snakes' item window:
    // its list at the 4:3 frame's left edge, and the description panel, the LIFE bar above it and
    // the EQUIP box below it reaching from x -0.46 to the right - those stayed in the middle while
    // the list went to the edge): pieces reaching from that side to past the middle go to that
    // edge together, and what lies inside them or hangs from them follows. The weapon window
    // (right) has the same panel and EQUIP tab at the same places, its list at the right edge
    // next to the panel's right end: they go right with the list. Pieces reaching further than
    // 0.8 to the other side (the radar, the weapon box, the credits) and centered ones (subtitles,
    // the call prompt) go by the rules below.
    if (g_gxState.hudWindowSide != sWindowPanelsSide) {
      sWindowPanelsSide = g_gxState.hudWindowSide;
      sWindowPanels.clear();
    }
    if (const int ws = g_gxState.hudWindowSide; ws != 0) {
      if (ws < 0 ? (minX <= -0.40f && maxX <= 0.80f) : (maxX >= 0.40f && minX >= -0.80f)) {
        note_anchored(minX, maxX, minY, maxY, ws > 0);
        return ws > 0 ? toRight : toLeft;
      }
      if (const int side = contained_side(minX, maxX, minY, maxY); side == ws) {
        return side > 0 ? toRight : toLeft;
      }
      if (const int side = attached_side(minX, maxX, minY, maxY); side == ws) {
        note_anchored(minX, maxX, minY, maxY, ws > 0);
        return side > 0 ? toRight : toLeft;
      }
      if (row_side(minX, maxX, minY, maxY, ws) == ws) {
        note_anchored(minX, maxX, minY, maxY, ws > 0);
        return ws > 0 ? toRight : toLeft;
      }
    }
    if (const int side = scissor_side(); side != 0) {
      float x0, x1, y0, y1;
      scissor_ndc(x0, x1, y0, y1);
      note_anchored(std::max(minX, x0), std::min(maxX, x1), std::max(minY, y0), std::min(maxY, y1), side > 0);
      return side > 0 ? toRight : toLeft;
    }
    // The aiming view (AuroraSetHudAimView): a piece not known to hold its place follows a target.
    // It keeps its place, unless it lies in a piece that went to an edge (a gauge's fill) or is a
    // level line from a side to the middle (the Stinger's line from its scale to the target): that
    // one's side end goes to the edge, its other end stays on the target.
    // The aiming view (AuroraSetHudAimView): the markers that follow a target, by their shape - the
    // lock diamond's slanted lines, the target boxes (tall line boxes) and their corner squares - when
    // their place is not a fixed one (the sight's own lines are level or upright, its seeker holds
    // still; they keep the rules below, also while the sight opens and its lines grow: held in place
    // as markers, the opening drew at 4:3 and jumped to the edges - the user's recording, 2026-11-28).
    // A marker keeps its shape and its group's middle goes to where the game put it (sMarkerGroups);
    // the line from the scale to the target has its side end at the edge and its target end there.
    if (g_gxState.hudAimView && !placeKnown) {
      const bool line = prim == GX_LINES || prim == GX_LINESTRIP;
      const float wide = sScenePersp.x;
      if (line && vtxCount == 2 && maxY - minY < 0.005f) {
        if (minX < -HudAnchorCenter && maxX > -HudAnchorCenter && maxX < HudAnchorCenter) {
          const float t0 = minX / k + 1.f / k - 1.f, t1 = maxX * wide, s = (t1 - t0) / (maxX - minX);
          return {s, 1.f / v, 1.f, t0 - s * minX};
        }
        if (maxX > HudAnchorCenter && minX < HudAnchorCenter && minX > -HudAnchorCenter) {
          const float t0 = minX * wide, t1 = maxX / k + 1.f - 1.f / k, s = (t1 - t0) / (maxX - minX);
          return {s, 1.f / v, 1.f, t0 - s * minX};
        }
      }
      const bool slanted = line && vtxCount == 2 && maxX - minX > 0.01f && maxY - minY > 0.01f;
      const bool box = line && vtxCount >= 8 && maxY - minY >= 0.15f;
      const bool corner = prim == GX_QUADS && vtxCount == 4 && maxX - minX <= 0.03f && maxY - minY <= 0.04f;
      if (slanted || box || corner) {
        if (sMarkerPieces.size() < 256) {
          sMarkerPieces.push_back({minX, maxX, minY, maxY});
        }
        const float cy = (minY + maxY) * 0.5f;
        float mid = center;
        for (const auto& g : sMarkerGroups) {
          if (center >= g.minX - 0.02f && center <= g.maxX + 0.02f && cy >= g.minY - 0.02f && cy <= g.maxY + 0.02f) {
            mid = (g.minX + g.maxX) * 0.5f;
            break;
          }
        }
        return {1.f / k, 1.f / v, 1.f, mid * (wide - 1.f / k)};
      }
    }
    // A line segment goes with the side its ends belong to (line_end_side); one from one side to
    // the other (a frame's top or bottom) stretches between them: x' = s x + t, [x0, x1] ->
    // [x0 / k + add0, x1 / k + add1].
    if ((prim == GX_LINES || prim == GX_LINESTRIP) && vtxCount == 2) {
      Vec4<float> a, b;
      if (vertex_mv_pos(layout, verts, a) && vertex_mv_pos(layout, verts + vtxSize, b)) {
        const auto ndc = [&proj](const Vec4<float>& mv, float& x, float& y) {
          const float w = proj.m3[0] * mv[0] + proj.m3[1] * mv[1] + proj.m3[2] * mv[2] + proj.m3[3];
          x = proj.m0[0] * mv[0] + proj.m0[1] * mv[1] + proj.m0[2] * mv[2] + proj.m0[3];
          y = proj.m1[0] * mv[0] + proj.m1[1] * mv[1] + proj.m1[2] * mv[2] + proj.m1[3];
          if (w != 0.f) {
            x /= w;
            y /= w;
          }
        };
        float x0, y0, x1, y1;
        ndc(a, x0, y0);
        ndc(b, x1, y1);
        const int s0 = line_end_side(x0, y0), s1 = line_end_side(x1, y1);
        if (s0 != 0 && s1 != 0 && s0 != s1 && std::abs(x1 - x0) > 0.01f) {
          const auto add = [k](int side) { return side > 0 ? 1.f - 1.f / k : 1.f / k - 1.f; };
          const float t0 = x0 / k + add(s0), t1 = x1 / k + add(s1);
          const float s = (t1 - t0) / (x1 - x0);
          return {s, 1.f / v, 1.f, t0 - s * x0};
        }
        if (s0 != 0 || s1 != 0) {
          const bool right = (s0 != 0 ? s0 : s1) > 0;
          note_line(x0, y0, x1, y1, right);
          return right ? toRight : toLeft;
        }
      }
    }
    if (border_of_kept(minX, maxX, minY, maxY)) {
      return {1.f / k, 1.f / v};
    }
    if (minX >= 0.f && center > HudAnchorCenter) {
      note_anchored(minX, maxX, minY, maxY, true);
      return toRight;
    }
    if (maxX <= 0.f && center < -HudAnchorCenter) {
      note_anchored(minX, maxX, minY, maxY, false);
      return toLeft;
    }
    // A piece reaching into the 4:3 frame's side margin from that side of the middle: text set
    // flush to the side (the pause screen's "PRESS START + B BUTTON TO EXIT", under its frame's
    // right corner) goes with that side.
    if (minX > -0.1f && maxX > 0.75f && center > 0.3f) {
      note_anchored(minX, maxX, minY, maxY, true);
      return toRight;
    }
    if (maxX < 0.1f && minX < -0.75f && center < -0.3f) {
      note_anchored(minX, maxX, minY, maxY, false);
      return toLeft;
    }
    // A gauge from the 4:3 frame's side margin toward the middle goes with that side however far
    // it reaches (The Twin Snakes' TIME gauge in Ocelot's torture: -0.945 to -0.10 in the first
    // rounds, to +0.13 in a later one - its middle no longer past -0.45, it stayed in the middle
    // while its TIME label and the LIFE gauge above went to the edge; the user's recording,
    // 2026-11-27). A thin piece starting in the margin and ending short of the other side's HUD;
    // its fill and end mark go along (contained_side).
    if (maxY - minY <= 0.1f && maxX - minX > 0.2f) {
      if (minX <= -0.9f && maxX <= HudAnchorCenter) {
        note_anchored(minX, maxX, minY, maxY, false);
        return toLeft;
      }
      if (maxX >= 0.9f && minX >= -HudAnchorCenter) {
        note_anchored(minX, maxX, minY, maxY, true);
        return toRight;
      }
    }
    if (const int side = contained_side(minX, maxX, minY, maxY); side != 0) {
      return side > 0 ? toRight : toLeft;
    }
    if (const int side = chain_side(minX, maxX, minY, maxY); side != 0) {
      note_anchored(minX, maxX, minY, maxY, side > 0);
      return side > 0 ? toRight : toLeft;
    }
    note_kept(minX, maxX, minY, maxY);
  }
  note_kept_image(image);
  return {1.f / k, 1.f / v};
}

// A render-to-texture pass: drawn into a viewport narrower than the frame that is the source
// rectangle of a texture copy (Rogue Leader's shadow maps: the craft's and the AT-ATs'
// silhouettes, orthographic, in 128x128 / 256x256 viewports at the frame's top left, copied to
// textures every frame). On a widened target its logical viewport stretches k times wider and
// the copy narrows it back, so it must be drawn as the game drew it: as 2D it was kept at its 4:3
// shape (narrower by 1 / k in the texture: shadows too narrow, toward the middle), as 3D it got
// a k times wider view.
bool render_to_texture_viewport() noexcept {
  const auto& vp = g_gxState.logicalViewport;
  // The frame is as wide as the picture the VI shows: a game that renders 512 of the EFB's 640
  // and lets the VI's horizontal scaler stretch it (AuroraSetXfbScaleX) draws its whole picture
  // into a 512-wide viewport. Copied to a texture once (The Twin Snakes does at boot), that
  // viewport was taken for a render-to-texture pass and everything drawn in it lost its
  // widescreen scaling: all 2D stretched across the wide frame.
  const float frameWidth = static_cast<float>(logical_fb_size().x) / std::max(1.f, g_gxState.xfbScaleX);
  if (vp.width >= frameWidth * 0.9f) {
    return false; // the frame itself (copies of the whole EFB: refraction, the targeting computer)
  }
  const bool rtt = std::any_of(g_gxState.rttRects.begin(), g_gxState.rttRects.end(), [&](const gfx::ClipRect& r) {
    return r.width > 0 && std::abs(vp.left - static_cast<float>(r.x)) <= 2.f &&
           std::abs(vp.top - static_cast<float>(r.y)) <= 2.f && std::abs(vp.width - static_cast<float>(r.width)) <= 2.f &&
           std::abs(vp.height - static_cast<float>(r.height)) <= 2.f;
  });
  if (rtt) { // logged once per viewport (the first few)
    static std::array<std::array<float, 4>, 8> logged{};
    static u32 count = 0;
    const std::array<float, 4> key{vp.left, vp.top, vp.width, vp.height};
    if (count < logged.size() && std::find(logged.begin(), logged.begin() + count, key) == logged.begin() + count) {
      logged[count++] = key;
      Log.info("render-to-texture viewport {}x{} at ({}, {}): drawn without widescreen scaling", vp.width, vp.height,
               vp.left, vp.top);
    }
  }
  return rtt;
}

// The scissor of a 2D draw kept at its 4:3 shape (and maybe moved to an edge): the game's clip
// rect moves with the draw (x' = x * sx + tx in NDC of the render viewport). It was mapped across
// the widened target like the 3D scene's, so a clipped 2D element (The Twin Snakes' radar map in
// its box) showed only where its own 4:3 box and that stretched rect overlapped. Only real clip
// rects: one covering the frame stays as it is (and needs no command per draw).
void apply_hud_scissor(const ProjScale& ps, float k) noexcept {
  auto& s = g_gxState;
  float x0, x1, y0, y1;
  const bool kept2D = k != 1.f && s.projType == GX_ORTHOGRAPHIC && !s.screenSpace2D && ps.x == 1.f / k;
  if (!kept2D || !scissor_ndc(x0, x1, y0, y1) || (x0 <= -0.99f && x1 >= 0.99f && y0 <= -0.99f && y1 >= 0.99f)) {
    if (s.hudScissorAdjusted) {
      s.hudScissorAdjusted = false;
      set_render_scissor(map_logical_scissor(s.logicalScissor));
    }
    return;
  }
  const auto& rv = s.renderViewport;
  const auto target = gfx::get_render_target_size();
  const auto toX = [&](float n) { return rv.left + (n * ps.x + ps.xAdd + 1.f) * 0.5f * rv.width; };
  const auto toY = [&](float n) { return rv.top + (1.f - (n * ps.y + ps.yAdd)) * 0.5f * rv.height; };
  const auto left = std::clamp(static_cast<int32_t>(std::floor(toX(x0))), 0, static_cast<int32_t>(target.x));
  const auto right = std::clamp(static_cast<int32_t>(std::ceil(toX(x1))), left, static_cast<int32_t>(target.x));
  const auto top = std::clamp(static_cast<int32_t>(std::floor(toY(y1))), 0, static_cast<int32_t>(target.y));
  const auto bottom = std::clamp(static_cast<int32_t>(std::ceil(toY(y0))), top, static_cast<int32_t>(target.y));
  const gfx::ClipRect r{left, top, right - left, bottom - top};
  const auto& cur = s.renderScissor;
  if (!s.hudScissorAdjusted || cur.x != r.x || cur.y != r.y || cur.width != r.width || cur.height != r.height) {
    set_render_scissor(r);
    s.hudScissorAdjusted = true;
  }
}

ProjScale widescreen_scale(GXVtxFmt fmt, const u8* verts, u32 vtxCount, u32 vtxSize, GXPrimitive prim) noexcept {
  const float k = widescreen_factor();
  const float v = k == 1.f ? 1.f : letterbox_factor();
  if (k == 1.f && v == 1.f) {
    sScenePersp = {};
    return {};
  }
  const auto& vp = g_gxState.logicalViewport;
  if ((k > 1.f && !gfx::is_offscreen() && is_radar_camera_rect(vp.left, vp.top, vp.width, vp.height)) ||
      render_to_texture_viewport()) {
    return {};
  }
  if (g_gxState.projType != GX_ORTHOGRAPHIC) {
    note_perspective_draw();
    ProjScale ps = perspective_scale(k, v);
    // letterbox fill: the band between the bars to the whole height (z times taller and as many times
    // wider: nothing stretched, the widened sides opening up), its middle to the screen's
    if (k > 1.f && fill_zoom_active()) {
      const float z = 2.f / (sBandTop - sBandBottom), c = (sBandTop + sBandBottom) * 0.5f;
      ps.x *= z;
      ps.xAdd *= z;
      ps.y *= z;
      ps.yAdd = (ps.yAdd - c) * z;
      if (sZoomCopy != g_gxState.dispCopyCount) {
        sZoomCopy = g_gxState.dispCopyCount;
        static u32 logs = 0;
        if (logs++ < 3) {
          Log.info("letterbox fill: the band {:.3f}..{:.3f} zoomed {:.3f} times", sBandBottom, sBandTop, z);
        }
      }
    }
    if (std::abs(g_gxState.proj.m0[2]) < 0.01f && std::abs(g_gxState.proj.m1[2]) < 0.01f) {
      sScenePersp = ps;
    }
    return ps;
  }
  return ortho_scale(fmt, verts, vtxCount, vtxSize, prim, k, v);
}

// GX_AURORA_SET_FILL_SCREEN: the draw's extent on the target (NDC with the scales in ps, less the
// shift its projection carries for part of the frame) and, if it covers most of the target but
// an edge stops inside it, scales on top of ps that move that edge out: along each axis
// [a, b] -> [min(a, -1), max(b, 1)].
ProjScale fill_screen_scale(ProjScale ps, GXVtxFmt fmt, const u8* verts, u32 vtxCount, u32 vtxSize) noexcept {
  const auto& s = g_gxState;
  // the x and y rows as apply_widescreen_scale leaves them
  const Vec4<float> m0 = s.proj.m0 * Vec4{ps.x, ps.x, ps.x * ps.xOffset, ps.x} +
                         s.proj.m3 * Vec4{ps.xAdd, ps.xAdd, ps.xAdd, ps.xAdd};
  const Vec4<float> m1 = s.proj.m1 * Vec4{ps.y, ps.y, ps.y, ps.y} + s.proj.m3 * Vec4{ps.yAdd, ps.yAdd, ps.yAdd, ps.yAdd};
  // the carried shift as the scales moved it (perspective: it sits in the z column)
  const float shiftX = s.fillShiftX * ps.x * (s.projType == GX_ORTHOGRAPHIC ? 1.f : ps.xOffset);
  const float shiftY = s.fillShiftY * ps.y;
  const PosLayout layout = pos_layout(fmt);
  float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
  for (u32 i = 0; i < vtxCount; ++i) {
    Vec4<float> mv;
    if (!vertex_mv_pos(layout, verts + i * vtxSize, mv)) {
      return ps;
    }
    const auto dot = [&mv](const Vec4<float>& r) { return r[0] * mv[0] + r[1] * mv[1] + r[2] * mv[2] + r[3] * mv[3]; };
    const float w = dot(s.proj.m3);
    if (w <= 1e-6f) {
      return ps; // reaches behind the camera
    }
    const float x = dot(m0) / w - shiftX, y = dot(m1) / w - shiftY;
    minX = std::min(minX, x);
    maxX = std::max(maxX, x);
    minY = std::min(minY, y);
    maxY = std::max(maxY, y);
  }
  if (maxX - minX < 1.f || maxY - minY < 1.f || maxX <= -1.f || minX >= 1.f || maxY <= -1.f || minY >= 1.f) {
    return ps; // not most of the target
  }
  // ndc' = f * (ndc - shift) + t + shift, on top of the scales so far
  const auto fit = [](float a, float b, float shift, float& scale, float& add) {
    const float a2 = std::min(a, -1.f), b2 = std::max(b, 1.f);
    if (a2 == a && b2 == b) {
      return;
    }
    const float f = (b2 - a2) / (b - a), t = a2 - f * a;
    scale *= f;
    add = add * f + t + shift - f * shift;
  };
  fit(minX, maxX, shiftX, ps.x, ps.xAdd);
  fit(minY, maxY, shiftY, ps.y, ps.yAdd);
  return ps;
}

// The zfreeze reference: what the plane needs of the last triangle drawn without zfreeze, taken
// at that draw (state may change before a zfreeze draw comes, e.g. the matrix index) and turned
// into a plane only when one does - most frames have none.
struct ZFreezeRef {
  bool pending = false;
  PosLayout layout;
  u32 vtxSize = 0;
  std::array<u8, 3 * 256> verts{};
  Mat3x4<float> mtx[3];
  Mat4x4<float> proj; // as the vertex shader gets it
  double depthBase = 0.0, depthRange = 1.0;
  gfx::Viewport vp;
};
ZFreezeRef sZRef;

Mat4x4<float> shader_projection() noexcept {
  // the projection as fill_uniform hands it to the vertex shader
  auto proj = g_gxState.proj;
  if constexpr (UseReversedZ) {
    proj.m2 = proj.m2 * Vec4{-1.f, -1.f, -1.f, -1.f};
  } else {
    proj.m2 = proj.m2 + proj.m3;
  }
  apply_widescreen_scale(proj);
  return proj;
}

void note_zfreeze_reference(GXVtxFmt fmt, const u8* lastVerts, u32 vtxSize) noexcept {
  auto& z = sZRef;
  z.layout = pos_layout(fmt);
  if (!z.layout.valid || 3 * vtxSize > z.verts.size()) {
    z.pending = false;
    return;
  }
  std::memcpy(z.verts.data(), lastVerts, 3 * vtxSize);
  z.vtxSize = vtxSize;
  for (u32 i = 0; i < 3; ++i) {
    z.mtx[i] = position_matrix(vertex_matrix(z.layout, z.verts.data() + i * vtxSize));
  }
  z.proj = shader_projection();
  const auto& lvp = g_gxState.logicalViewport;
  z.depthBase = UseReversedZ ? 1.0 - lvp.zfar : lvp.znear;
  z.depthRange = lvp.zfar - lvp.znear;
  z.vp = g_gxState.renderViewport;
  z.pending = true;
}

// The binormal / tangent cache (GXState::nbtCache): a draw whose format has NBT normals leaves its
// last vertex's binormal and tangent behind, as the vertex unit holds them; draws without them
// that need them (emboss texgens, texgens from the binormal / tangent) read those.
void note_nbt(GXVtxFmt fmt, const u8* lastVert) noexcept {
  const auto& state = g_gxState;
  const auto type = state.vtxDesc[GX_VA_NRM];
  const auto& nrmFmt = state.vtxFmts[fmt].attrs[GX_VA_NRM];
  if (type == GX_NONE || nrmFmt.cnt == GX_NRM_XYZ) {
    return;
  }
  u32 offset = 0;
  for (int i = GX_VA_PNMTXIDX; i < GX_VA_NRM; ++i) {
    const auto attr = static_cast<GXAttr>(i);
    const auto t = state.vtxDesc[i];
    if (t == GX_DIRECT) {
      const auto& f = state.vtxFmts[fmt].attrs[i];
      offset += comp_type_size(attr, f.type) * comp_cnt_count(attr, f.cnt);
    } else if (t == GX_INDEX8 || t == GX_INDEX16) {
      offset += t == GX_INDEX8 ? 1 : 2;
    }
  }
  const u8* src = lastVert + offset;
  const u32 size = comp_type_size(GX_VA_NRM, nrmFmt.type);
  const u8* b = nullptr;
  const u8* t = nullptr;
  bool le = false;
  if (type == GX_DIRECT) {
    b = src + 3 * size;
    t = src + 6 * size;
  } else {
    const auto& array = state.arrays[GX_VA_NRM];
    const u8* data = static_cast<const u8*>(array.data);
    const u32 idxSize = type == GX_INDEX8 ? 1 : 2;
    const auto index = [&](u32 n) { return idxSize == 1 ? u32(src[n]) : (u32(src[2 * n]) << 8 | src[2 * n + 1]); };
    // NBT3: three indices (normal, binormal, tangent) of 3-component entries; NBT: one index of a
    // 9-component entry
    const u32 bAt = nrmFmt.cnt == GX_NRM_NBT3 ? index(1) * array.stride : index(0) * array.stride + 3 * size;
    const u32 tAt = nrmFmt.cnt == GX_NRM_NBT3 ? index(2) * array.stride : index(0) * array.stride + 6 * size;
    if (data == nullptr || bAt > array.size || tAt > array.size || 3 * size > array.size - bAt ||
        3 * size > array.size - tAt) {
      return;
    }
    b = data + bAt;
    t = data + tAt;
    le = array.le;
  }
  const auto read3 = [&](const u8* p) {
    return Vec4<float>{read_component(p, nrmFmt.type, nrmFmt.frac, le),
                       read_component(p + size, nrmFmt.type, nrmFmt.frac, le),
                       read_component(p + 2 * size, nrmFmt.type, nrmFmt.frac, le), 0.f};
  };
  const Vec4<float> binormal = read3(b), tangent = read3(t);
  auto& cache = g_gxState.nbtCache;
  if (std::memcmp(&cache[0], &binormal, sizeof binormal) != 0 || std::memcmp(&cache[1], &tangent, sizeof tangent) != 0) {
    cache[0] = binormal;
    cache[1] = tangent;
    ++g_gxState.nbtCacheGen;
  }
}

// The draw's shader reads GXState::nbtCache (ShaderInfo::nbtCache, a superset: any enabled texgen)
bool reads_nbt_cache(GXVtxFmt fmt) noexcept {
  const auto& state = g_gxState;
  if (state.vtxDesc[GX_VA_NRM] != GX_NONE && state.vtxFmts[fmt].attrs[GX_VA_NRM].cnt != GX_NRM_XYZ) {
    return false;
  }
  for (u32 i = 0; i < state.numTexGens && i < MaxTexCoord; ++i) {
    const auto& tcg = state.tcgs[i];
    if ((tcg.type >= GX_TG_BUMP0 && tcg.type <= GX_TG_BUMP7) || tcg.src == GX_TG_BINRM || tcg.src == GX_TG_TANGENT) {
      return true;
    }
  }
  return false;
}

void update_zfreeze_plane() noexcept {
  auto& z = sZRef;
  if (!z.pending) {
    return;
  }
  z.pending = false;
  double sx[3], sy[3], sz[3];
  for (u32 i = 0; i < 3; ++i) {
    Vec4<float> pos;
    if (!layout_position(z.layout, z.verts.data() + i * z.vtxSize, pos)) {
      return;
    }
    const Vec4<float> mv = transform(z.mtx[i], pos);
    double clip[4];
    for (int r = 0; r < 4; ++r) {
      const auto& row = z.proj[r];
      clip[r] = double(row[0]) * mv[0] + double(row[1]) * mv[1] + double(row[2]) * mv[2] + double(row[3]);
    }
    if (clip[2] >= 0.0 && clip[2] <= clip[3]) {
      clip[2] = std::clamp(clip[3] * z.depthBase + clip[2] * z.depthRange, 0.0, clip[3]);
    }
    if (clip[3] == 0.0) {
      return;
    }
    const double invW = 1.0 / clip[3];
    sx[i] = z.vp.left + (clip[0] * invW + 1.0) * 0.5 * z.vp.width;
    sy[i] = z.vp.top + (1.0 - clip[1] * invW) * 0.5 * z.vp.height;
    sz[i] = clip[2] * invW;
  }
  // depth = a * x + b * y + c through the three screen-space vertices
  const double dx1 = sx[1] - sx[0], dy1 = sy[1] - sy[0], dz1 = sz[1] - sz[0];
  const double dx2 = sx[2] - sx[0], dy2 = sy[2] - sy[0], dz2 = sz[2] - sz[0];
  const double det = dx1 * dy2 - dx2 * dy1;
  if (det == 0.0 || !std::isfinite(det)) {
    return; // degenerate: keep the previous plane
  }
  const double a = (dz1 * dy2 - dz2 * dy1) / det;
  const double b = (dx1 * dz2 - dx2 * dz1) / det;
  const double c = sz[0] - a * sx[0] - b * sy[0];
  g_gxState.zFreezePlane = {static_cast<float>(a), static_cast<float>(b), static_cast<float>(c), 0.f};
  ++g_gxState.zFreezePlaneGen;
}
} // namespace

static void handle_draw(u8 cmd, ByteReader& reader) noexcept;
static void handle_aurora(ByteReader& reader) noexcept;

ProcessResult process(const u8* data, u32 size) noexcept {
  ZoneScoped;
  ByteReader reader{{data, size}};

  while (!reader.empty()) {
    const u8 cmd = reader.read<u8>();
    u8 opcode = cmd & CP_OPCODE_MASK;

    switch (opcode) {
    case CP_CMD_NOP:
      continue;

    case CP_CMD_LOAD_BP_REG: {
      const u32 value = reader.read<u32>();
      handle_bp(value);
      if (reg_get(value, 8, 24) == GX_BP_REG_DRAWDONE) {
        return {static_cast<u32>(reader.offset()), true};
      }
      break;
    }

    case CP_CMD_LOAD_CP_REG: {
      const u8 addr = reader.read<u8>();
      handle_cp(addr, reader.read<u32>());
      break;
    }

    case CP_CMD_LOAD_XF_REG: {
      const u32 header = reader.read<u32>();
      const u32 count = ((header >> 16) & 0xFFFF) + 1;
      const u16 addr = header & 0xFFFF;
      handle_xf(addr, reader.take(count * sizeof(u32)));
      break;
    }

    case CP_CMD_LOAD_INDX_A:
    case CP_CMD_LOAD_INDX_B:
    case CP_CMD_LOAD_INDX_C:
    case CP_CMD_LOAD_INDX_D: {
      ZoneScopedN("LOAD_INDX");
      const u32 arrayType = GX_POS_MTX_ARRAY + (opcode - CP_CMD_LOAD_INDX_A) / 0x08;
      const u16 srcArrayIdx = reader.read<u16>();
      const u16 addrLen = reader.read<u16>();

      const u16 len = (addrLen >> 12) + 1;
      const u16 dstAddr = addrLen & 0x0FFF;
      auto const& array = g_gxState.arrays[arrayType];
      const u32 srcOffset = static_cast<u32>(srcArrayIdx) * array.stride;
      const u32 srcSize = static_cast<u32>(len) * sizeof(u32);
      AURORA_ASSERT(array.data != nullptr, "indexed XF load from unmapped array {}", arrayType);
      AURORA_ASSERT(srcOffset <= array.size && srcSize <= array.size - srcOffset,
                    "indexed XF load outside array {}: offset={}, size={}, array size={}", arrayType, srcOffset,
                    srcSize, array.size);
      auto const* srcData = static_cast<const u8*>(array.data) + srcOffset;
      if (!copy_xf_data(dstAddr, srcData, len, array.le ? std::endian::little : std::endian::big)) {
#ifndef NDEBUG
        Log.debug("Unimplemented indexed XF load (opcode 0x{:02X}, dstAddr=%04x)", opcode, dstAddr);
#endif
      }
      break;
    }

    case CP_CMD_CALL_DL: {
      // Call display list: 8 bytes (address + size)
      Log.warn("Ignoring nested GX_CMD_CALL_DL");
      reader.skip(8);
      break;
    }

    case CP_CMD_INVAL_VTX: {
      for (auto& array : g_gxState.arrays) {
        array.cachedRange = {};
      }
      g_gxState.dirty |= DirtyImmediates;
      break;
    }

    case GX_AURORA: {
      handle_aurora(reader);
      break;
    }

    // Draw commands: 0x80-0xBF
    case GX_DRAW_QUADS:
    case GX_DRAW_TRIANGLES:
    case GX_DRAW_TRIANGLE_STRIP:
    case GX_DRAW_TRIANGLE_FAN:
    case GX_DRAW_LINES:
    case GX_DRAW_LINE_STRIP:
    case GX_DRAW_POINTS: {
      handle_draw(cmd, reader);
      break;
    }

    default:
      // Check if it's a draw command (0x80-0xBF range)
      if (cmd >= 0x80) {
        handle_draw(cmd, reader);
      } else {
        // Hex dump surrounding bytes for debugging
        {
          const size_t pos = reader.offset();
          size_t dumpStart = (pos > 17) ? pos - 17 : 0;
          size_t dumpEnd = (pos + 16 < size) ? pos + 16 : size;
          std::string hex;
          for (size_t i = dumpStart; i < dumpEnd; i++) {
            if (i == pos - 1)
              hex += fmt::format("[{:02x}]", data[i]);
            else
              hex += fmt::format(" {:02x}", data[i]);
          }
          Log.error("  hex dump (pos {}-{}):{}", dumpStart, dumpEnd - 1, hex);
        }
        FATAL("command_processor: unknown opcode 0x{:02X} at pos {}", cmd, reader.offset() - 1);
      }
      break;
    }
  }
  return {size, false};
}

[[noreturn]] static void handle_draw_overrun(size_t totalVtxBytes, const ByteReader& reader) noexcept {
  // Hex dump around the draw command for debugging
  const size_t pos = reader.offset();
  const size_t size = reader.size();
  const u8* data = reader.data();
  size_t cmdPos = pos - 2 - 1; // opcode byte position (before vtxCount and pos++)
  size_t dumpStart = (cmdPos > 16) ? cmdPos - 16 : 0;
  size_t dumpEnd = (cmdPos + 32 < size) ? cmdPos + 32 : size;
  std::string hex;
  for (size_t i = dumpStart; i < dumpEnd; i++) {
    if (i == cmdPos)
      hex += fmt::format("[{:02x}]", data[i]);
    else
      hex += fmt::format(" {:02x}", data[i]);
  }
  Log.error("  hex dump around draw cmd (pos {}-{}):{}", dumpStart, dumpEnd - 1, hex);
  FATAL("draw vertex data overrun: need {} bytes at pos {}, have {}", totalVtxBytes, pos, reader.remaining());
}

static u32 calc_vtx_size(GXVtxFmt fmt) noexcept {
  u32 vtxSize = 0;
  const auto& vtxFmt = g_gxState.vtxFmts[fmt];
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    const auto& attrFmt = vtxFmt.attrs[i];
    switch (g_gxState.vtxDesc[i]) {
    case GX_NONE:
      break;
    case GX_DIRECT: {
      const auto attr = static_cast<GXAttr>(i);
      vtxSize += comp_type_size(attr, attrFmt.type) * comp_cnt_count(attr, attrFmt.cnt);
      break;
    }
    case GX_INDEX8:
      vtxSize += i == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3 ? 3 : 1;
      break;
    case GX_INDEX16:
      vtxSize += i == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3 ? 6 : 2;
      break;
    }
  }
  g_gxState.lastVtxFmt = fmt;
  g_gxState.lastVtxSize = vtxSize;
  return vtxSize;
}

static void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange, gfx::Range idxRange,
                         u32 numIndices) noexcept {
  auto& state = g_gxState;
  auto& cache = sDrawCache;

  // GX_CULL_ALL discards every polygon (lines and points are not culled); WebGPU has no
  // equivalent cull mode, so such draws are simply not issued.
  if (state.cullMode == GX_CULL_ALL && line_mode_for_prim(prim) == 0) {
    return;
  }

  DrawImmediateData immediates{.vtxStart = vertRange.offset, .currentPnMtx = state.currentPnMtx};
  for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i) {
    if (state.vtxDesc[i] != GX_INDEX8 && state.vtxDesc[i] != GX_INDEX16) {
      continue;
    }
    auto& array = state.arrays[i];
    if (array.cachedRange.size == 0) {
      array.cachedRange = gfx::push_storage(static_cast<const uint8_t*>(array.data), array.size);
    }
    immediates.arrayStart[i - GX_VA_POS] = array.cachedRange.offset;
  }

  const u8 lineMode = line_mode_for_prim(prim);
  const auto targetLayoutKey = gfx::get_render_target_layout().key;
  const bool pipelineValid = cache.hasPipeline && (state.dirty & DirtyPipeline) == 0 && cache.fmt == fmt &&
                             cache.lineMode == lineMode && cache.targetLayoutKey == targetLayoutKey;
  if (!pipelineValid) {
    const bool hadPipeline = cache.hasPipeline;
    const auto prevSampledTextures = cache.shaderInfo.sampledTextures;
    const auto prevSampledIndTextures = cache.shaderInfo.sampledIndTextures;
    populate_pipeline_config(cache.config, prim, fmt);
    cache.shaderInfo = build_shader_info(cache.config.shaderConfig);
#ifndef NDEBUG
    validate_shader_config(cache.config.shaderConfig, cache.shaderInfo, g_gxState.numTexGens);
#endif
    cache.pipelineRef = gfx::pipeline_ref(cache.config);
    // Every fixed-function state seen gets its uber pipeline (remembered in the pipeline cache, so
    // the startup precompile builds it): a shader never seen before then has one to stand in.
    cache.uberRef = g_uberMode != UberMode::Off
                        ? gfx::find_pipeline(uber_pipeline_config(cache.config), gfx::get_render_target_layout())
                        : gfx::PipelineRef{};
    cache.specializedReady = false;
    cache.targetLayoutKey = targetLayoutKey;
    cache.fmt = fmt;
    cache.lineMode = lineMode;
    cache.hasPipeline = true;
    state.dirty = (state.dirty & ~DirtyPipeline) | DirtyUniform;
    if (!hadPipeline || prevSampledTextures != cache.shaderInfo.sampledTextures ||
        prevSampledIndTextures != cache.shaderInfo.sampledIndTextures) {
      cache.bindGeneration = 0;
    }
  }

  const bool bindGroupsValid =
      (state.dirty & DirtyTextures) == 0 && cache.bindGeneration == texture::current_bind_generation();
  if (!bindGroupsValid) {
    const auto prevBindGroup = cache.bindGroups.textureBindGroup;
    resolve_sampled_textures(cache.shaderInfo);
    cache.bindGroups = build_bind_groups(cache.shaderInfo);
    cache.bindGeneration = texture::current_bind_generation();
    state.dirty &= ~DirtyTextures;
    // For texture_size_bias uniform
    if (cache.bindGroups.textureBindGroup != prevBindGroup) {
      state.dirty |= DirtyUniform;
    }
  }

  // Hybrid ubershaders: until the specialized pipeline is built, the draw uses the ubershader
  // (its own uniform block) rather than being skipped.
  bool useUber = false;
  if (g_uberMode == UberMode::Exclusive) {
    useUber = true;
  } else if (g_uberMode == UberMode::Hybrid) {
    if (!cache.specializedReady) {
      cache.specializedReady = gfx::pipeline_ready(cache.pipelineRef);
    }
    useUber = !cache.specializedReady && gfx::pipeline_ready(cache.uberRef);
  }
  if (useUber != cache.uniformUber) {
    state.dirty |= DirtyUniform;
  }
  if (useUber) {
#if defined(__cpp_lib_atomic_ref)
    std::atomic_ref{gfx::detail::resources().stats.uberDraws}.fetch_add(1, std::memory_order_relaxed);
#else
    __atomic_fetch_add(&gfx::detail::resources().stats.uberDraws, 1, __ATOMIC_RELAXED);
#endif
  }

  const bool uniformValid = (state.dirty & DirtyUniform) == 0 && cache.uniformRange.size != 0;
  if (!uniformValid) {
    cache.uniformRange = useUber ? build_uber_uniform(cache.config.shaderConfig, cache.shaderInfo)
                                 : build_uniform(cache.shaderInfo);
    cache.uniformUber = useUber;
    cache.zFreezePlaneGen = state.zFreezePlaneGen;
    cache.nbtCacheGen = state.nbtCacheGen;
    state.dirty &= ~DirtyUniform;
  }
  if (cache.config.shaderConfig.fogRangeEnabled) {
    const auto key = fog_range_lut_key();
    if (!cache.hasFogRange || cache.fogRangeKey != key) {
      cache.fogRange = push_fog_range_lut(key);
      cache.fogRangeKey = key;
      cache.hasFogRange = true;
    }
  }
  immediates.fogRangeBase = cache.fogRange.offset / sizeof(u32);

  state.dirty &= ~DirtyImmediates;

  uint32_t instanceCount = 1;
  if (prim == GX_LINES) {
    instanceCount = vtxCount / 2;
  } else if (prim == GX_LINESTRIP) {
    instanceCount = vtxCount - 1;
  } else if (prim == GX_POINTS) {
    instanceCount = vtxCount;
  }
  cache.lastDrawFmt = fmt;
  gfx::push_draw_command(DrawData{
      .pipeline = useUber ? cache.uberRef : cache.pipelineRef,
      .bindGroups = cache.bindGroups,
      .vertRange = vertRange,
      .idxRange = idxRange,
      .uniformRange = cache.uniformRange,
      .immediateData = immediates,
      .vtxCount = vtxCount,
      .indexCount = numIndices,
      .instanceCount = instanceCount,
      .dstAlpha = state.dstAlpha,
  });
}

static void handle_draw_unmerged(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange) noexcept {
  ZoneScoped;
  u32 numIndices = 0;
  gfx::Range idxRange;

  if (prim != GX_TRIANGLES) {
    ZoneScopedN("build idx buffer");
    static ByteBuffer idxBuf;
    numIndices = prepare_idx_buffer(idxBuf, prim, 0, vtxCount);
    idxRange = gfx::push_indices(idxBuf.data(), idxBuf.size(), 4);
    idxBuf.clear();
  }

  push_gx_draw(prim, fmt, vtxCount, vertRange, idxRange, numIndices);
}

// Truncate vertex count to a valid number for the given primitive type
static constexpr u16 trunc_vtx_count(GXPrimitive prim, u16 vtxCount) noexcept {
  switch (prim) {
  case GX_QUADS:
    return vtxCount & ~3;
  case GX_TRIANGLES:
    return vtxCount - vtxCount % 3;
  case GX_TRIANGLESTRIP:
  case GX_TRIANGLEFAN:
    return vtxCount < 3 ? 0 : vtxCount;
  case GX_LINES:
    return vtxCount & ~1;
  case GX_LINESTRIP:
    return vtxCount < 2 ? 0 : vtxCount;
  default:
    return vtxCount;
  }
}

static void draw_prim(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, ByteReader& reader) noexcept {
  ZoneScoped;
  u32 vtxSize;
  if (g_gxState.lastVtxFmt == fmt)
    LIKELY { vtxSize = g_gxState.lastVtxSize; }
  else
    UNLIKELY { vtxSize = calc_vtx_size(fmt); }

  u32 totalVtxBytes = vtxCount * vtxSize;
  if (totalVtxBytes > reader.remaining())
    UNLIKELY { handle_draw_overrun(totalVtxBytes, reader); }
  const auto vertexData = reader.take(totalVtxBytes);

  vtxCount = trunc_vtx_count(prim, vtxCount);
  if (vtxCount == 0)
    UNLIKELY { return; }

  // Too few vertices for a single primitive: hardware draws nothing. Consume the data and drop
  // the draw, so it cannot become part of a merged batch either.
  // (A quad needs three: see prepare_idx_buffer.)
  const u16 minVerts = (prim == GX_LINES || prim == GX_LINESTRIP) ? 2
                       : prim == GX_POINTS ? 1
                                           : 3;
  if (vtxCount < minVerts) {
    reader.take(totalVtxBytes);
    return;
  }

  const u8* verts = reader.data() + reader.offset();
  log_2d_draw(fmt, verts, vtxCount, vtxSize, static_cast<u8>(prim));
  const int lbMode = g_gxState.letterboxMode ? g_gxState.letterboxMode : g_gxState.noLetterbox ? 1 : 0;
  float bandTop = 1.f, bandBottom = -1.f;
  if (lbMode != 0 && letterbox_bars(fmt, verts, vtxCount, vtxSize, prim, &bandTop, &bandBottom)) {
    bool drop = lbMode == 1;
    if (lbMode == 2) {
      sBarsSeen = true;
      sBarsCopy = g_gxState.dispCopyCount;
      sBandTop = bandTop;
      sBandBottom = bandBottom;
      drop = sZoomCopy == g_gxState.dispCopyCount;  // (this frame's 3D was zoomed)
    }
    if (drop) {
      static bool told = false;
      if (!told) {
        told = true;
        if (lbMode == 2) {
          Log.info("letterbox bars left out (fill)");
        } else {
          Log.info("letterbox bars left out");
        }
      }
      reader.take(totalVtxBytes);
      return;
    }
  }
  // A draw with nothing changed since the previous one (glyphs of a text, pieces of an element)
  // keeps its widescreen scales: no per-draw work, and an element moves as one.
  // (Screen-position sprites each have their own center, draws filling the screen their own
  // extent: always.)
  // (A new scissor counts as a change: it can decide where a HUD piece goes, and its rect follows
  // the draw's scales.)
  // With HUD anchoring on, every 2D draw decides for itself: a full-width bar after a small piece
  // kept the piece's 4:3 scales (the intro scanner's frame bars), a side piece after a centered one
  // stayed in the middle.
  if (!gfx::is_offscreen()) {
    note_hdr_draw(g_gxState.projType != GX_ORTHOGRAPHIC && !render_to_texture_viewport());
  }
  const bool unchanged = g_gxState.dirty == 0 && fmt == sDrawCache.lastDrawFmt && !g_gxState.fillScreen &&
                         !g_gxState.scissorChanged && !is_screen_sprite(static_cast<GXPrimitive>(prim), vtxCount) &&
                         !(g_gxState.hudAnchoring && g_gxState.projType == GX_ORTHOGRAPHIC);
  if (!unchanged) {
    g_gxState.scissorChanged = false;
    auto ps = widescreen_scale(fmt, verts, vtxCount, vtxSize, static_cast<GXPrimitive>(prim));
    if (g_gxState.fillScreen) {
      ps = fill_screen_scale(ps, fmt, verts, vtxCount, vtxSize);
    }
    apply_hud_scissor(ps, widescreen_factor());
    if (ps.x != g_gxState.projXScale || ps.y != g_gxState.projYScale || ps.xOffset != g_gxState.projXOffsetScale ||
        ps.xAdd != g_gxState.projXAdd || ps.yAdd != g_gxState.projYAdd) {
      g_gxState.projXScale = ps.x;
      g_gxState.projYScale = ps.y;
      g_gxState.projXOffsetScale = ps.xOffset;
      g_gxState.projXAdd = ps.xAdd;
      g_gxState.projYAdd = ps.yAdd;
      g_gxState.dirty |= DirtyUniform;
    }
  }

  const bool triangles =
      prim == GX_QUADS || prim == GX_TRIANGLES || prim == GX_TRIANGLESTRIP || prim == GX_TRIANGLEFAN;
  if (g_gxState.zFreeze) {
    update_zfreeze_plane();
    if (sDrawCache.zFreezePlaneGen != g_gxState.zFreezePlaneGen) {
      g_gxState.dirty |= DirtyUniform;
    }
  } else if (triangles) {
    // before any culling: the reference triangle is often drawn with GX_CULL_ALL
    note_zfreeze_reference(fmt, verts + (vtxCount - 3) * vtxSize, vtxSize);
  }
  // binormal / tangent left behind for draws without them (before culling, like zfreeze's)
  note_nbt(fmt, verts + (vtxCount - 1) * vtxSize);
  if (sDrawCache.nbtCacheGen != g_gxState.nbtCacheGen && reads_nbt_cache(fmt)) {
    g_gxState.dirty |= DirtyUniform;
  }

  const bool cleanState = g_gxState.dirty == 0 && fmt == sDrawCache.lastDrawFmt && sDrawCache.lineMode == 0 &&
                          prim != GX_LINES && prim != GX_LINESTRIP && prim != GX_POINTS;
  auto* lastDraw = cleanState ? gfx::get_last_draw_command<DrawData>() : nullptr;
  const bool canMerge = lastDraw != nullptr && lastDraw->instanceCount == 1;

  // The frame's buffers are fixed-size: a draw that would overflow one is dropped (and counted)
  // rather than ending the program. Index bound: lines expand to 12 bytes a vertex at most, and
  // a merge may index the previous plain triangle list as well.
  {
    size_t storageNeed = 64 * 1024;
    for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i) {
      if ((g_gxState.vtxDesc[i] == GX_INDEX8 || g_gxState.vtxDesc[i] == GX_INDEX16) &&
          g_gxState.arrays[i].cachedRange.size == 0) {
        storageNeed += g_gxState.arrays[i].size + 256;
      }
    }
    const size_t idxNeed = size_t(vtxCount) * 12 + (canMerge ? size_t(lastDraw->vtxCount) * 2 : 0) + 64 * 1024;
    if (!gfx::frame_has_room(totalVtxBytes + 64 * 1024, idxNeed, 64 * 1024, storageNeed)) {
      reader.take(totalVtxBytes);
      gfx::note_dropped_draw();
      return;
    }
  }

  // Push raw vertex data to buffer. Merged draws must remain contiguous with the previous range.
  gfx::Range vertRange = gfx::push_verts(vertexData.data(), vtxCount * vtxSize, canMerge ? 0 : 4);

  // Try to merge with previous draw call
  if (canMerge) {
    u32 numIndices = 0;
    gfx::Range idxRange;
    static ByteBuffer idxBuf;
    const bool hadIndexRange = lastDraw->idxRange.size != 0;
    // The merged draw stays non-indexed only if both parts are plain lists of whole triangles;
    // otherwise index both (a previous draw without indices may also be an empty strip/fan,
    // whose leftover vertices must not pair up with this draw's).
    const bool lastPlain = lastDraw->indexCount == 0 && !hadIndexRange;
    const bool indexed = !lastPlain || prim != GX_TRIANGLES || (lastDraw->vtxCount % 3) != 0;
    if (indexed && lastPlain) {
      // Generate triangle index buffer for previous draw
      lastDraw->indexCount = prepare_idx_buffer(idxBuf, GX_TRIANGLES, 0, lastDraw->vtxCount);
    }
    if (indexed) {
      numIndices += prepare_idx_buffer(idxBuf, prim, lastDraw->vtxCount, vtxCount);
      idxRange = gfx::push_indices(idxBuf.data(), idxBuf.size(), hadIndexRange ? 0 : 4);
      idxBuf.clear();
    }
    CHECK(lastDraw->vertRange.offset + lastDraw->vertRange.size == vertRange.offset,
          "Non-consecutive vertex ranges ({} < {})", lastDraw->vertRange.offset + lastDraw->vertRange.size,
          vertRange.offset);
    if (hadIndexRange) {
      CHECK(lastDraw->idxRange.offset + lastDraw->idxRange.size == idxRange.offset,
            "Non-consecutive index ranges ({} < {})", lastDraw->idxRange.offset + lastDraw->idxRange.size,
            idxRange.offset);
    }
    lastDraw->vertRange.size += vertRange.size;
    if (lastDraw->idxRange.size == 0) {
      lastDraw->idxRange = idxRange;
    } else {
      lastDraw->idxRange.size += idxRange.size;
    }
    lastDraw->vtxCount += vtxCount;
    lastDraw->indexCount += numIndices;
    gfx::detail::increment_merged_draw_count();
    return;
  }

  handle_draw_unmerged(prim, fmt, vtxCount, vertRange);
}

static void handle_draw(u8 cmd, ByteReader& reader) noexcept {
  const auto fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
  const auto prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
  draw_prim(prim, fmt, reader.read<u16>(), reader);
}

void handle_aurora(ByteReader& reader) noexcept {
  ZoneScoped;
  const u16 subCmd = reader.read<u16>();

  if (subCmd == GX_AURORA_LOAD_VIEWPORT_RENDER) {
    const f32 left = reader.read<f32>();
    const f32 top = reader.read<f32>();
    const f32 width = reader.read<f32>();
    const f32 height = reader.read<f32>();
    const f32 nearZ = reader.read<f32>();
    const f32 farZ = reader.read<f32>();
    set_render_viewport({
        .left = left,
        .top = top,
        .width = width,
        .height = height,
        .znear = nearZ,
        .zfar = farZ,
    });
  } else if (subCmd == GX_AURORA_LOAD_SCISSOR_RENDER) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    set_render_scissor({left, top, width, height});
  } else if (subCmd == GX_AURORA_LOAD_PROJECTION_FULL) {
    auto& proj = g_gxState.proj;
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 4; ++c) {
        proj[r][c] = reader.read<f32>();
      }
    }
    // Invalidate projection XF regs
    for (u32 reg = 0x20; reg <= 0x26; ++reg) {
      g_gxState.xfRegValid.reset(reg);
    }
    g_gxState.dirty |= DirtyUniform;
  } else if (subCmd >= GX_AURORA_LOAD_ARRAYBASE && subCmd <= (GX_AURORA_LOAD_ARRAYBASE | 0x0f)) {
    const u32 attrIdx = subCmd - GX_AURORA_LOAD_ARRAYBASE + GX_VA_POS;
    const u64 arrayAddr = reader.read<u64>();
    const u32 arraySize = reader.read<u32>();
    const bool le = reader.read<u8>() == 1;

    auto& array = g_gxState.arrays[attrIdx];
    const auto newData = reinterpret_cast<void*>(arrayAddr);
    if (array.data != newData || array.size != arraySize || array.le != le) {
      if (array.le != le) {
        // Endianness is baked into the shader
        g_gxState.dirty |= DirtyPipeline;
      }
      array.data = newData;
      array.size = arraySize;
      array.le = le;
      array.cachedRange = {};
      g_gxState.dirty |= DirtyImmediates;
    }
  } else if (subCmd == GX_AURORA_LOAD_TEXOBJ) {
    const auto texMapId = reader.read<u8>();
    CHECK(texMapId < MaxTextures, "invalid texture map id {}", texMapId);
    auto& slot = g_gxState.loadedTextures[texMapId];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    const u32 newWidth = reader.read<u32>();
    const u32 newHeight = reader.read<u32>();
    const auto newFormat = static_cast<GXTexFmt>(reader.read<u32>());
    const auto newTlut = static_cast<GXTlut>(reader.read<u32>());
    u8 newFlags = slot.flags & ~0x80u; // Reset no-cache flag
    if (reader.read<u8>() != 0) {
      newFlags |= 1u;
    } else {
      newFlags &= ~1u;
    }
    const u32 newTexObjId = reader.read<u32>();
    const u32 newTexDataVersion = reader.read<u32>();
    if (slot.data != newData || slot.mWidth != newWidth || slot.mHeight != newHeight ||
        slot.mFormat != static_cast<u32>(newFormat) || slot.tlut != newTlut || slot.flags != newFlags ||
        slot.texObjId != newTexObjId || slot.texDataVersion != newTexDataVersion) {
      slot.data = newData;
      slot.mWidth = newWidth;
      slot.mHeight = newHeight;
      slot.mFormat = newFormat;
      slot.tlut = newTlut;
      slot.flags = newFlags;
      slot.texObjId = newTexObjId;
      slot.texDataVersion = newTexDataVersion;
      g_gxState.dirty |= DirtyTextures;
    }
  } else if (subCmd == GX_AURORA_SET_TEX_IMG_PTR) {
    const auto texMapId = reader.read<u8>();
    CHECK(texMapId < MaxTextures, "invalid texture map id {}", texMapId);
    auto& slot = g_gxState.loadedTextures[texMapId];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    if (slot.data != newData) {
      slot.data = newData;
      slot.texObjId = 0;
      slot.texDataVersion = 0;
      g_gxState.dirty |= DirtyTextures;
    }
  } else if (subCmd == GX_AURORA_LOAD_TLUT) {
    const auto idx = reader.read<u8>();
    CHECK(idx < MaxTluts, "invalid tlut slot {}", idx);
    auto& slot = g_gxState.loadedTluts[idx];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    const auto newFormat = static_cast<GXTlutFmt>(reader.read<u32>());
    const u16 newNumEntries = reader.read<u16>();
    const u32 newTlutObjId = reader.read<u32>();
    const u32 newTlutDataVersion = reader.read<u32>();
    const u8 newFlags = slot.flags & ~0x80u; // Reset no-cache flag
    if (slot.data != newData || slot.format != newFormat || slot.numEntries != newNumEntries ||
        slot.tlutObjId != newTlutObjId || slot.tlutDataVersion != newTlutDataVersion || slot.flags != newFlags) {
      if (slot.tlutObjId != newTlutObjId || slot.tlutDataVersion != newTlutDataVersion) {
        texture::invalidate_bindings();
      }
      slot.data = newData;
      slot.format = newFormat;
      slot.numEntries = newNumEntries;
      slot.tlutObjId = newTlutObjId;
      slot.tlutDataVersion = newTlutDataVersion;
      slot.flags = newFlags;
      g_gxState.dirty |= DirtyTextures;
    }
  } else if (subCmd == GX2_SET_POLYGON_OFFSET) {
    const f32 frontOffset = reader.read<f32>();
    const f32 frontScale = reader.read<f32>();
    const f32 backOffset = reader.read<f32>();
    const f32 backScale = reader.read<f32>();
    const f32 clamp = reader.read<f32>();
    if (g_gxState.frontOffset != frontOffset || g_gxState.frontScale != frontScale ||
        g_gxState.backOffset != backOffset || g_gxState.backScale != backScale || g_gxState.clamp != clamp) {
      g_gxState.frontOffset = frontOffset;
      g_gxState.frontScale = frontScale;
      g_gxState.backOffset = backOffset;
      g_gxState.backScale = backScale;
      g_gxState.clamp = clamp;
      g_gxState.dirty |= DirtyPipeline;
    }
  } else if (subCmd == GX_AURORA_SET_DRAWS_BLOCKING) {
    const bool blocking = reader.read<u8>() != 0;
    if (g_gxState.drawsBlocking != blocking) {
      g_gxState.drawsBlocking = blocking;
      g_gxState.dirty |= DirtyPipeline;
    }
  } else if (subCmd == GX_AURORA_LOAD_COPY_SRC) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    g_gxState.texCopySrc = {left, top, width, height};
  } else if (subCmd == GX_AURORA_LOAD_COPY_DST) {
    g_gxState.texCopyDstWidth = reader.read<u32>();
    g_gxState.texCopyDstHeight = reader.read<u32>();
    g_gxState.texCopyFmt = static_cast<GXTexFmt>(reader.read<u32>());
    reader.skip(1); // mipmap is not implemented, but remains part of the command payload
    g_gxState.texCopyDstWide = true;
  } else if (subCmd == GX_AURORA_LOAD_COPY_DEST) {
    g_gxState.texCopyDest = reinterpret_cast<const void*>(reader.read<u64>());
  } else if (subCmd == GX_AURORA_LOAD_DISP_COPY_SRC) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    g_gxState.dispCopySrc = {left, top, width, height};
  } else if (subCmd == GX_AURORA_SET_XFB_ADDRESS) {
    g_gxState.xfbAddress = reader.read<u32>();
    g_gxState.repeatXfbCopy = reader.read<u8>() != 0;
  } else if (subCmd == GX_AURORA_LOAD_DISP_COPY_DST) {
    g_gxState.dispCopyDstY = reader.read<s32>();
    g_gxState.xfbHeight = reader.read<u32>();
  } else if (subCmd == GX_AURORA_SET_SCREEN_SPACE_2D) {
    const u8 mode = reader.read<u8>(); // 0 off, 1 screen space, 2 kept at 4:3, centered
    const bool on = mode == 1, kept = mode == 2;
    if (on != g_gxState.screenSpace2D || kept != g_gxState.screenSpaceKept) {
      g_gxState.screenSpace2D = on;
      g_gxState.screenSpaceKept = kept;
      g_gxState.dirty |= DirtyUniform; // (the next draw decides its widescreen scales again)
    }
  } else if (subCmd == GX_AURORA_SET_FILL_SCREEN) {
    const bool on = reader.read<u8>() != 0;
    const f32 shiftX = reader.read<f32>();
    const f32 shiftY = reader.read<f32>();
    if (on != g_gxState.fillScreen || shiftX != g_gxState.fillShiftX || shiftY != g_gxState.fillShiftY) {
      g_gxState.fillScreen = on;
      g_gxState.fillShiftX = shiftX;
      g_gxState.fillShiftY = shiftY;
      g_gxState.dirty |= DirtyUniform; // (the next draw decides its scales again)
    }
  } else if (subCmd == GX_AURORA_READBACK_CAPTURE_PEEKS) {
    readback::handle_capture_peeks(reader);
  } else if (subCmd == GX_AURORA_READBACK_CAPTURE_COPIES) {
    readback::handle_capture_copies(reader);
  } else if (subCmd == GX_AURORA_BEGIN_OFFSCREEN) {
    const u32 width = reader.read<u32>();
    const u32 height = reader.read<u32>();
    gfx::begin_offscreen(width, height);
  } else if (subCmd == GX_AURORA_END_OFFSCREEN) {
    gfx::end_offscreen();
  } else if (subCmd == GX_AURORA_DESTROY_TEXOBJ) {
    evict_texture_object(reader.read<u32>());
  } else if (subCmd == GX_AURORA_DESTROY_TLUT) {
    evict_tlut_object(reader.read<u32>());
  } else if (subCmd == GX_AURORA_DESTROY_COPY_TEX) {
    evict_copy_texture(reinterpret_cast<const void*>(reader.read<u64>()));
  } else if (subCmd == GX_AURORA_DRAW_SIZED) {
    const u8 cmd = reader.read<u8>();
    const u32 byteLen = reader.read<u32>();
    const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    const GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    if (byteLen != 0) {
      u32 vtxSize;
      if (g_gxState.lastVtxFmt == fmt) {
        vtxSize = g_gxState.lastVtxSize;
      } else {
        vtxSize = calc_vtx_size(fmt);
      }
      AURORA_ASSERT(vtxSize != 0 && byteLen % vtxSize == 0,
                    "GX_AURORA_DRAW_SIZED: {} bytes is not a whole number of size-{} vertices", byteLen, vtxSize);
      u32 vtxCount = byteLen / vtxSize;
      AURORA_ASSERT(vtxCount <= 0xFFFF, "GX_AURORA_DRAW_SIZED: too many vertices ({})", vtxCount);
      draw_prim(prim, fmt, static_cast<u16>(vtxCount), reader);
    }
  } else if (subCmd == GX_AURORA_DRAW_INDEXED) {
    ZoneScopedN("DRAW_INDEXED");
    const u8 cmd = reader.read<u8>();
    const u16 vtxCount = reader.read<u16>();
    const u32 indexCount = reader.read<u32>();
    const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    const GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    AURORA_ASSERT(prim == GX_TRIANGLES, "GX_AURORA_DRAW_INDEXED: primitive must be GX_TRIANGLES, got {}",
                  static_cast<u32>(prim));
    const size_t idxBytes = static_cast<size_t>(indexCount) * sizeof(u16);
    // Index data is always host-endian; push it to the GPU buffer as-is
    const auto indexData = reader.take(idxBytes);
    const gfx::Range idxRange = gfx::push_indices(indexData.data(), indexData.size(), 4);
    u32 vtxSize;
    if (g_gxState.lastVtxFmt == fmt) {
      vtxSize = g_gxState.lastVtxSize;
    } else {
      vtxSize = calc_vtx_size(fmt);
    }
    const u32 totalVtxBytes = vtxCount * vtxSize;
    const auto vertexData = reader.take(totalVtxBytes);
    const gfx::Range vertRange = gfx::push_verts(vertexData.data(), vertexData.size(), 4);
    if (indexCount != 0) {
      push_gx_draw(prim, fmt, vtxCount, vertRange, idxRange, indexCount);
    }
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_PUSH) {
    auto label = reader.read_string();
    gfx::push_debug_group(std::move(label));
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_POP) {
    pop_debug_group();
  } else if (subCmd == GX_AURORA_DEBUG_MARKER_INSERT) {
    auto label = reader.read_string();
    gfx::insert_debug_marker(std::move(label));
  } else if (subCmd == GX_AURORA_CLEAR) {
    const auto flags = reader.read<u8>();
    const gfx::ClipRect rect{
        .x = static_cast<int32_t>(reader.read<u32>()),
        .y = static_cast<int32_t>(reader.read<u32>()),
        .width = static_cast<int32_t>(reader.read<u32>()),
        .height = static_cast<int32_t>(reader.read<u32>()),
    };
    const GXColor color{reader.read<u8>(), reader.read<u8>(), reader.read<u8>(), reader.read<u8>()};
    const auto z = reader.read<u32>();
    clear_efb(rect, (flags & 0x08) != 0, (flags & 0x01) != 0, (flags & 0x02) != 0, (flags & 0x04) != 0, color, z);
  }

  else {
    Log.error("Unknown Aurora subcommand: {:04X}", subCmd);
  }
}

void clear_draw_cache() noexcept {
  sDrawCache.bindGeneration = 0;
  sDrawCache.uniformRange = {};
  sDrawCache.fogRange = {};
  sDrawCache.hasFogRange = false;
}

} // namespace aurora::gx::fifo

namespace aurora::gx {
// HDR (AuroraSetHdr): whether a frame draws the 3D scene, counted at every draw to the frame (not
// render-to-texture passes) at any aspect - frames all in 2D (menus, the codec) keep their white at
// paper white instead of expanding it toward the peak
namespace {
u32 sHdrDraws = 0, sHdrPersp = 0;
} // namespace

void note_hdr_draw(bool perspective) noexcept {
  ++sHdrDraws;
  sHdrPersp += perspective ? 1 : 0;
}

bool hdr_frame_scene(bool previous) noexcept {
  const bool scene = sHdrDraws ? sHdrPersp >= 20 : previous;
  sHdrDraws = sHdrPersp = 0;
  return scene;
}
} // namespace aurora::gx
