#pragma once
#include <dolphin/gx.h>
#include <aurora/math.hpp>

#include "../internal.hpp"
#include "../gfx/types.hpp"
#include "../gfx/texture.hpp"

#include <absl/container/flat_hash_map.h>
#include <type_traits>
#include <cstring>
#include <bitset>
#include <memory>
#include <array>
#include <cfloat>

#define M_PIF 3.14159265358979323846f

namespace GX {
constexpr u8 MaxLights = 8;
using LightMask = std::bitset<MaxLights>;
} // namespace GX

struct GXLightObj_ {
  GXColor color;
  float a0 = 1.f;
  float a1 = 0.f;
  float a2 = 0.f;
  float k0 = 1.f;
  float k1 = 0.f;
  float k2 = 0.f;
  float px = 0.f;
  float py = 0.f;
  float pz = 0.f;
  float nx = 0.f;
  float ny = 0.f;
  float nz = 0.f;
};
static_assert(sizeof(GXLightObj_) <= sizeof(GXLightObj), "GXLightObj too small!");

#if GX_IS_WII
constexpr float GX_LARGE_NUMBER = -1.0e+18f;
#else
constexpr float GX_LARGE_NUMBER = -1048576.0f;
#endif

namespace aurora::gx {
constexpr bool EnableNormalVisualization = false;
constexpr bool EnableDebugPrints = false;
constexpr bool UseReversedZ = true;

constexpr u32 MaxTextures = GX_MAX_TEXMAP;
constexpr u32 MaxTluts = 20;
constexpr u32 MaxTevStages = GX_MAX_TEVSTAGE;
constexpr u32 MaxColorChannels = 4;
constexpr u32 MaxTevRegs = 4; // TEVPREV, TEVREG0-2
constexpr u32 MaxKColors = GX_MAX_KCOLOR;
constexpr u32 MaxTexMtx = 10;
constexpr u32 MaxPTTexMtx = 20;
constexpr u32 MaxTexCoord = GX_MAX_TEXCOORD;
constexpr u32 MaxVtxAttr = GX_VA_MAX_ATTR;
constexpr u32 MaxTevSwap = GX_MAX_TEVSWAP;
constexpr u32 MaxIndStages = GX_MAX_INDTEXSTAGE;
constexpr u32 MaxIndTexMtxs = 3;
constexpr u32 MaxVtxFmt = GX_MAX_VTXFMT;
constexpr u32 MaxPnMtx = (GX_PNMTX9 / 3) + 1;
constexpr u32 MaxIndexAttr = 12; // VA_POS -> VA_TEX7
constexpr u32 MaxUniformSize = 4096; // the ubershader's block is 3904 bytes (uber.cpp)
constexpr u32 XfRegCount = 0x58; // 0x1000-0x1057

enum DirtyFlag : u8 {
  DirtyPipeline = 1 << 0,
  DirtyTextures = 1 << 1,
  DirtyUniform = 1 << 2,
  DirtyImmediates = 1 << 3,
  DirtyAll = DirtyPipeline | DirtyTextures | DirtyUniform | DirtyImmediates,
};

struct DrawImmediateData {
  u32 vtxStart = 0;
  u32 currentPnMtx = 0;
  u32 fogRangeBase = 0;
  u32 _pad = 0;
  std::array<u32, MaxIndexAttr> arrayStart{};
};
static_assert(std::has_unique_object_representations_v<DrawImmediateData>);
static_assert(sizeof(DrawImmediateData) == 64);

extern wgpu::BindGroup g_emptyTextureBindGroup;

template <typename Arg, Arg Default>
struct TevPass {
  Arg a = Default;
  Arg b = Default;
  Arg c = Default;
  Arg d = Default;

  bool operator==(const TevPass& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const TevPass& rhs) const { return !(*this == rhs); }
};
static_assert(std::has_unique_object_representations_v<TevPass<GXTevColorArg, GX_CC_ZERO>>);
static_assert(std::has_unique_object_representations_v<TevPass<GXTevAlphaArg, GX_CA_ZERO>>);
struct TevOp {
  GXTevOp op = GX_TEV_ADD;
  GXTevBias bias = GX_TB_ZERO;
  GXTevScale scale = GX_CS_SCALE_1;
  GXTevRegID outReg = GX_TEVPREV;
  bool clamp = true;
  u8 _p1 = 0;
  u8 _p2 = 0;
  u8 _p3 = 0;

  bool operator==(const TevOp& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const TevOp& rhs) const { return !(*this == rhs); }
};
static_assert(std::has_unique_object_representations_v<TevOp>);
struct TevStage {
  TevPass<GXTevColorArg, GX_CC_ZERO> colorPass;
  TevPass<GXTevAlphaArg, GX_CA_ZERO> alphaPass;
  TevOp colorOp;
  TevOp alphaOp;
  GXTevKColorSel kcSel = GX_TEV_KCSEL_1;
  GXTevKAlphaSel kaSel = GX_TEV_KASEL_1;
  GXTexCoordID texCoordId = GX_TEXCOORD_NULL;
  GXTexMapID texMapId = GX_TEXMAP_NULL;
  GXChannelID channelId = GX_COLOR_NULL;
  GXTevSwapSel tevSwapRas = GX_TEV_SWAP0;
  GXTevSwapSel tevSwapTex = GX_TEV_SWAP0;
  GXIndTexStageID indTexStage = GX_INDTEXSTAGE0;
  GXIndTexFormat indTexFormat = GX_ITF_8;
  GXIndTexBiasSel indTexBiasSel = GX_ITB_NONE;
  GXIndTexAlphaSel indTexAlphaSel = GX_ITBA_OFF;
  GXIndTexMtxID indTexMtxId = GX_ITM_OFF;
  GXIndTexWrap indTexWrapS = GX_ITW_OFF;
  GXIndTexWrap indTexWrapT = GX_ITW_OFF;
  bool indTexUseOrigLOD = false;
  bool indTexAddPrev = false;
  u8 _p1 = 0;
  u8 _p2 = 0;

  bool operator==(const TevStage& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const TevStage& rhs) const { return !(*this == rhs); }
};
static_assert(std::has_unique_object_representations_v<TevStage>);
struct IndStage {
  GXTexCoordID texCoordId;
  GXTexMapID texMapId;
  GXIndTexScale scaleS;
  GXIndTexScale scaleT;
};
static_assert(std::has_unique_object_representations_v<IndStage>);
// For shader generation
struct ColorChannelConfig {
  GXColorSrc matSrc = GX_SRC_REG;
  GXColorSrc ambSrc = GX_SRC_REG;
  GXDiffuseFn diffFn = GX_DF_NONE;
  GXAttnFn attnFn = GX_AF_NONE;
  bool lightingEnabled = false;
  u8 _p1 = 0;
  u8 _p2 = 0;
  u8 _p3 = 0;

  bool operator==(const ColorChannelConfig& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const ColorChannelConfig& rhs) const { return !(*this == rhs); }
};
static_assert(std::has_unique_object_representations_v<ColorChannelConfig>);
// For uniform generation
struct ColorChannelState {
  Vec4<float> matColor;
  Vec4<float> ambColor;
  GX::LightMask lightMask;
};
struct TcgConfig {
  GXTexGenType type = GX_TG_MTX2x4;
  GXTexGenSrc src = GX_MAX_TEXGENSRC;
  GXTexMtx mtx = GX_IDENTITY;
  GXPTTexMtx postMtx = GX_PTIDENTITY;
  bool normalize = false;
  u8 embossSrc = 0; // Emboss source texcoord (GX_TG_BUMP*)
  u8 _p2 = 0;
  u8 _p3 = 0;

  bool operator==(const TcgConfig& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const TcgConfig& rhs) const { return !(*this == rhs); }
};
static_assert(std::has_unique_object_representations_v<TcgConfig>);
struct FogState {
  GXFogType type = GX_FOG_NONE;
  float a = 0.f;
  float b = 0.5f;
  float c = 0.f;
  Vec4<float> color;
  std::array<u16, 10> rangeK{};
  s16 rangeCenter = 0;
  bool rangeEnabled = false;
  // Raw encoded register values for A/B reconstruction across separate BP writes
  u32 fog0Raw = 0; // 0xEE: encoded A parameter
  u32 fog1Raw = 0; // 0xEF: B mantissa
  u32 fog2Raw = 0; // 0xF0: B shift

  bool operator==(const FogState& rhs) const {
    return type == rhs.type && a == rhs.a && b == rhs.b && c == rhs.c && color == rhs.color && rangeK == rhs.rangeK &&
           rangeCenter == rhs.rangeCenter && rangeEnabled == rhs.rangeEnabled;
  }
  bool operator!=(const FogState& rhs) const { return !(*this == rhs); }
};
struct TevSwap {
  GXTevColorChan red = GX_CH_RED;
  GXTevColorChan green = GX_CH_GREEN;
  GXTevColorChan blue = GX_CH_BLUE;
  GXTevColorChan alpha = GX_CH_ALPHA;

  bool operator==(const TevSwap& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const TevSwap& rhs) const { return !(*this == rhs); }
  explicit operator bool() const { return !(*this == TevSwap{}); }
};
static_assert(std::has_unique_object_representations_v<TevSwap>);
struct AlphaCompare {
  GXCompare comp0 = GX_ALWAYS;
  u32 ref0; // would be u8 but extended to avoid padding bytes
  GXAlphaOp op = GX_AOP_AND;
  GXCompare comp1 = GX_ALWAYS;
  u32 ref1;

  bool operator==(const AlphaCompare& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const AlphaCompare& rhs) const { return !(*this == rhs); }
  explicit operator bool() const { return comp0 != GX_ALWAYS || comp1 != GX_ALWAYS; }
};
static_assert(std::has_unique_object_representations_v<AlphaCompare>);
struct IndTexMtxInfo {
  Mat3x2<float> mtx;
  s8 scaleExp = 0;
  // Accumulated adjScale bits from BP registers (2 bits per row, 3 rows)
  u8 adjScaleRaw = 0;

  bool operator==(const IndTexMtxInfo& rhs) const { return mtx == rhs.mtx && scaleExp == rhs.scaleExp; }
  bool operator!=(const IndTexMtxInfo& rhs) const { return !(*this == rhs); }
};
struct TexCoordScale {
  u16 scaleS = 0; // texture width - 1
  u16 scaleT = 0; // texture height - 1
  bool biasS = false;
  bool biasT = false;
  bool cylWrapS = false;
  bool cylWrapT = false;
  bool lineOffset = false;
  bool pointOffset = false;

  bool operator==(const TexCoordScale& rhs) const {
    return scaleS == rhs.scaleS && scaleT == rhs.scaleT && biasS == rhs.biasS && biasT == rhs.biasT &&
           cylWrapS == rhs.cylWrapS && cylWrapT == rhs.cylWrapT && lineOffset == rhs.lineOffset &&
           pointOffset == rhs.pointOffset;
  }
  bool operator!=(const TexCoordScale& rhs) const { return !(*this == rhs); }
};
struct VtxAttrFmt {
  GXCompCnt cnt;
  GXCompType type;
  u8 frac;
  u8 _p1 = 0;
  u8 _p2 = 0;
  u8 _p3 = 0;
};
static_assert(std::has_unique_object_representations_v<VtxAttrFmt>);
struct VtxFmt {
  std::array<VtxAttrFmt, MaxVtxAttr> attrs;
};
static_assert(std::has_unique_object_representations_v<VtxFmt>);
struct PnMtx {
  Mat3x4<float> pos;
  Mat3x4<float> nrm;
};
static_assert(sizeof(PnMtx) == sizeof(Mat3x4<float>) * 2);
struct Light {
  Vec4<float> pos{0.f, 0.f, 0.f};
  Vec4<float> dir{0.f, 0.f, 0.f};
  Vec4<float> color{0.f, 0.f, 0.f, 0.f};
  Vec4<float> cosAtt{0.f, 0.f, 0.f};
  Vec4<float> distAtt{0.f, 0.f, 0.f};

  bool operator==(const Light& rhs) const {
    return pos == rhs.pos && dir == rhs.dir && color == rhs.color && cosAtt == rhs.cosAtt && distAtt == rhs.distAtt;
  }
  bool operator!=(const Light& rhs) const { return !(*this == rhs); }
};
static_assert(sizeof(Light) == 80);
struct Fog {
  Vec4<float> color;
  float a = 0.f;
  float b = 0.5f;
  float c = 0.f;
  float rangeCenter = 0.f;
  std::array<Vec4<float>, 3> rangeK;
};
static_assert(sizeof(Fog) == 80);
struct AttrArray {
  const void* data;
  u32 size;
  u8 stride;
  bool le = true;
  gfx::Range cachedRange;
};
inline bool operator==(const AttrArray& lhs, const AttrArray& rhs) {
  return lhs.data == rhs.data && lhs.size == rhs.size && lhs.stride == rhs.stride && lhs.le == rhs.le;
}
inline bool operator!=(const AttrArray& lhs, const AttrArray& rhs) { return !(lhs == rhs); }

struct GXState {
  struct CopyTextureKey {
    const void* dest = nullptr;
    u32 width = 0;
    u32 height = 0;
    GXTexFmt format = GX_TF_I4;

    bool operator==(const CopyTextureKey& rhs) const {
      return dest == rhs.dest && width == rhs.width && height == rhs.height && format == rhs.format;
    }

    template <typename H>
    friend H AbslHashValue(H h, const CopyTextureKey& key) {
      return H::combine(std::move(h), key.dest, key.width, key.height, key.format);
    }
  };

  struct CopyTextureRef {
    gfx::TextureHandle handle;
    u32 revision = 0;
    CopyTextureKey key;
    u32 width = 0;
    u32 height = 0;
    GXPixelFmt pixelFormat = GX_PF_RGB8_Z24;
    uint64_t frame = 0; // texture::frame_count() when the whole texture was last copied

    operator bool() const noexcept { return handle.operator bool(); }
  };

  // Decoded state
  std::array<PnMtx, MaxPnMtx> pnMtx;
  u32 currentPnMtx;
  Mat4x4<float> proj;
  GXProjectionType projType; // for GXGetProjectionv
  FogState fog;
  GXCullMode cullMode = GX_CULL_BACK;
  u8 lineWidth = 0;
  u8 pointSize = 0;
  GXTexOffset lineTexOffset = GX_TO_ZERO;
  GXTexOffset pointTexOffset = GX_TO_ZERO;
  bool lineHalfAspect = false;
  GXBlendMode blendMode = GX_BM_NONE;
  GXBlendFactor blendFacSrc = GX_BL_SRCALPHA;
  GXBlendFactor blendFacDst = GX_BL_INVSRCALPHA;
  GXLogicOp blendOp = GX_LO_CLEAR;
  GXCompare depthFunc = GX_LEQUAL;
  Vec4<float> clearColor{0.f, 0.f, 0.f, 1.f};
  u32 clearDepth = 0xFFFFFF;
  GXPixelFmt pixelFmt = GX_PF_RGB8_Z24;
  GXZFmt16 zFmt = GX_ZC_LINEAR;
  bool zCompLocBeforeTex = false;
  u32 dstAlpha; // u8; UINT32_MAX = disabled
  AlphaCompare alphaCompare;
  std::array<Vec4<float>, MaxTevRegs> colorRegs;
  std::array<Vec4<float>, GX_MAX_KCOLOR> kcolors;
  std::array<ColorChannelConfig, MaxColorChannels> colorChannelConfig;
  std::array<ColorChannelState, MaxColorChannels> colorChannelState;
  std::array<Light, GX::MaxLights> lights;
  std::array<TevStage, MaxTevStages> tevStages;
  std::array<GXTexObj_, MaxTextures> loadedTextures;
  std::array<GXTlutObj_, MaxTluts> loadedTluts;
  std::array<Mat3x4<float>, MaxTexMtx> texMtxs;
  std::array<Mat3x4<float>, MaxPTTexMtx> ptTexMtxs;
  std::array<TcgConfig, MaxTexCoord> tcgs;
  std::array<TexCoordScale, MaxTexCoord> texCoordScales;
  std::array<GXAttrType, MaxVtxAttr> vtxDesc;
  std::array<VtxFmt, MaxVtxFmt> vtxFmts;
  std::array<TevSwap, MaxTevSwap> tevSwapTable{
      TevSwap{},
      TevSwap{GX_CH_RED, GX_CH_RED, GX_CH_RED, GX_CH_ALPHA},
      TevSwap{GX_CH_GREEN, GX_CH_GREEN, GX_CH_GREEN, GX_CH_ALPHA},
      TevSwap{GX_CH_BLUE, GX_CH_BLUE, GX_CH_BLUE, GX_CH_ALPHA},
  };
  std::array<IndStage, MaxIndStages> indStages;
  std::array<IndTexMtxInfo, MaxIndTexMtxs> indTexMtxs;
  std::array<AttrArray, MaxVtxAttr> arrays;
  // zfreeze (GenMode bit 19): primitives take their depth from the plane of the last triangle
  // drawn without it, in render target pixels: depth = dzdx * x + dzdy * y + z0 (as written to
  // the depth buffer, i.e. reversed if UseReversedZ). zFreezePlaneGen counts plane updates.
  // Widescreen: horizontal scale applied to the projection's x row for the current draw
  // (1 / widening factor for perspective and small 2D draws, 1 for full-width 2D draws).
  float projXScale = 1.f;
  float projYScale = 1.f;
  float projXOffsetScale = 1.f; // perspective x offset (row 0, z column) only, on top of projXScale
  float projXAdd = 0.f;         // NDC shift (HUD anchored to a screen edge), after the scales
  float projYAdd = 0.f;         // NDC shift in y (screen-position sprites), after the scales
  // Widescreen HUD: 2D pieces clearly on one side move to that edge (AuroraSetHudAnchoring).
  bool hudAnchoring = false;
  // A window of the HUD open at one side (AuroraSetHudWindowSide): -1 left, 1 right, 0 none.
  int hudWindowSide = 0;
  // That window still opening, drawn with the usual HUD (AuroraSetHudWindowOpening).
  bool hudWindowOpening = false;
  // A first-person aiming view (AuroraSetHudAimView): pieces that move keep their place.
  bool hudAimView = false;
  // Letterbox bars left out (AuroraSetNoLetterbox).
  bool noLetterbox = false;
  int letterboxMode = 0;  // AuroraSetLetterboxMode (noLetterbox: mode 1)
  u32 dispCopyCount = 0;           // display copies so far: frame boundaries for the HUD's bookkeeping
  bool frameScene = true;          // the last frame copied for display drew the 3D scene (HDR: its highlights expand)
  bool scissorChanged = false;     // the game set a scissor since the last draw's widescreen scales
  bool hudScissorAdjusted = false; // the render scissor follows a 2D draw kept at its 4:3 shape
  // GX_AURORA_SET_SCREEN_SPACE_2D: orthographic draws in the target's own screen space
  bool screenSpace2D = false;
  // GX_AURORA_SET_SCREEN_SPACE_2D 2: orthographic draws kept at their 4:3 shape, centered, never
  // moved to an edge (a sniper scope's mask: round, its black outside reaching past the screen)
  bool screenSpaceKept = false;
  // GX_AURORA_SET_FILL_SCREEN: draws stretched out to the target's edges, and the NDC shift
  // their projection carries
  bool fillScreen = false;
  float fillShiftX = 0.f, fillShiftY = 0.f;
  // AuroraSetWidenedAspects: perspective aspects the game already widened for the target
  std::array<float, 8> widenedAspects{};
  u32 widenedAspectCount = 0;
  // Widescreen: letterboxed frames (XFB much shorter than the logical frame buffer, e.g. 304
  // lines for cutscenes) are presented stretched to the full height, their draws compensated.
  bool letterboxFill = false;
  float colorCorrection = 0.f; // CRT gamma correction strength (AuroraSetColorCorrection)
  // The VI's horizontal scaler (AuroraSetXfbScaleX): composed XFBs are presented this much wider
  float xfbScaleX = 1.f;
  bool zFreeze = false;
  Vec4<float> zFreezePlane{0.f, 0.f, 0.f, 0.f};
  u32 zFreezePlaneGen = 0;
  // The binormal and tangent the vertex unit last held (as loaded: before the normal matrix),
  // from the last vertex of the last draw whose format had NBT normals. Hardware uses them for
  // vertices without binormal / tangent data (Rogue Leader's terrain emboss: a dummy triangle
  // with them, then the terrain with normals only). nbtCacheGen counts changes.
  std::array<Vec4<float>, 2> nbtCache{}; // binormal, tangent
  u32 nbtCacheGen = 0;
  bool depthCompare = true;
  bool depthUpdate = true;
  bool colorUpdate = true;
  bool alphaUpdate = true;
  u8 numChans = 0;
  u8 numIndStages = 0;
  u8 numTevStages = 0;
  u8 numTexGens = 0;

  // GX2 polygon offset state
  f32 frontOffset = 0.0f;
  f32 frontScale = 0.0f;
  f32 backOffset = 0.0f;
  f32 backScale = 0.0f;
  f32 clamp = 0.0f;

  // View state
  AuroraViewportPolicy viewportPolicy = AURORA_VIEWPORT_FIT;
  gfx::Viewport logicalViewport{0.f, 0.f, 640.f, 480.f, 0.f, 1.f};
  gfx::Viewport renderViewport{0.f, 0.f, 640.f, 480.f, 0.f, 1.f};
  gfx::ClipRect logicalScissor{0, 0, 640, 480};
  gfx::ClipRect renderScissor{0, 0, 640, 480};

  // EFB copy state
  gfx::ClipRect texCopySrc;
  // Source rectangles (logical) of recent texture copies: a draw into a viewport that is one of
  // them renders a texture (shadow maps, reflections) and gets no widescreen scaling
  // (render_to_texture_viewport, command_processor.cpp)
  std::array<gfx::ClipRect, 8> rttRects{};
  u32 rttRectNext = 0;
  GXTexFmt texCopyFmt;
  u32 texCopyDstWidth = 0;
  u32 texCopyDstHeight = 0;
  bool texCopyDstWide = false;
  const void* texCopyDest = nullptr;
  absl::flat_hash_map<const void*, CopyTextureRef> copyTextures;
  gfx::ClipRect dispCopySrc{0, 0, 640, 480};
  bool repeatXfbCopy = false;
  u32 xfbAddress = 0;     // Guest base address of the display-copy destination
  s32 dispCopyDstY = 0; // GX_AURORA_LOAD_DISP_COPY_DST: line within the XFB
  u32 xfbHeight = 0;    // XFB height in logical lines (0 = the copy alone)

  // Cache state
  bool drawsBlocking = false;
  std::array<gfx::TextureBind, MaxTextures> textures;
  u16 lastVtxSize = 0;
  GXVtxFmt lastVtxFmt = GX_MAX_VTXFMT;
  u8 dirty = DirtyAll;

  // Shadow registers
  std::array<u32, 0x100> bpRegCache = [] {
    std::array<u32, 0x100> regs{};
    regs[0xFE] = 0x00FFFFFF;
    return regs;
  }();
  std::bitset<0x100> bpRegValid;
  std::array<u32, 0x100> cpRegCache{};
  std::bitset<0x100> cpRegValid;
  std::array<u32, XfRegCount> xfRegCache{};
  std::bitset<XfRegCount> xfRegValid;

  void clearVtxSizeCache() { lastVtxFmt = GX_MAX_VTXFMT; }
};
extern GXState g_gxState;

// Widescreen: the per-draw projection scales (see widescreen_scale in command_processor.cpp)
// applied to a projection as the vertex shader receives it.
inline void apply_widescreen_scale(Mat4x4<float>& proj) noexcept {
  const auto& s = g_gxState;
  if (s.projXScale != 1.f || s.projXOffsetScale != 1.f) {
    const float x = s.projXScale;
    proj.m0 = proj.m0 * Vec4{x, x, x * s.projXOffsetScale, x};
  }
  if (s.projXAdd != 0.f) {
    // x_ndc += add: x_clip += add * w
    proj.m0 = proj.m0 + proj.m3 * Vec4{s.projXAdd, s.projXAdd, s.projXAdd, s.projXAdd};
  }
  if (s.projYScale != 1.f) {
    const float y = s.projYScale;
    proj.m1 = proj.m1 * Vec4{y, y, y, y};
  }
  if (s.projYAdd != 0.f) {
    proj.m1 = proj.m1 + proj.m3 * Vec4{s.projYAdd, s.projYAdd, s.projYAdd, s.projYAdd};
  }
}struct ShaderInfo;

void initialize() noexcept;
void shutdown() noexcept;
void update() noexcept;
void set_viewport_policy(AuroraViewportPolicy policy) noexcept;
void clear_static_texture_cache() noexcept;
void clear_copy_texture_cache() noexcept;
void evict_copy_texture(const void* dest) noexcept;
void evict_texture_object(u32 texObjId) noexcept;
void evict_tlut_object(u32 tlutObjId) noexcept;
Vec2<uint32_t> logical_fb_size() noexcept;
bool is_radar_camera_rect(float left, float top, float width, float height) noexcept;
gfx::Viewport map_logical_viewport(const gfx::Viewport& logicalViewport) noexcept;
gfx::ClipRect map_logical_scissor(const gfx::ClipRect& logicalScissor) noexcept;
void set_logical_viewport(const gfx::Viewport& viewport) noexcept;
void set_render_viewport(const gfx::Viewport& viewport) noexcept;
void set_logical_scissor(const gfx::ClipRect& scissor) noexcept;
void set_render_scissor(const gfx::ClipRect& scissor) noexcept;
void copy_tex(const void* dest, GXBool clear) noexcept;
void copy_disp(GXBool clear) noexcept;
void clear_efb(const gfx::ClipRect& logicalRect, bool wholeTarget, bool clearColor, bool clearAlpha, bool clearDepth,
               GXColor color, u32 z) noexcept;
const gfx::TextureBind& get_texture(GXTexMapID id) noexcept;
void resolve_sampled_textures(const ShaderInfo& info) noexcept;

inline float clear_depth_value(u32 z) {
  const float normalizedDepth = static_cast<float>(z) / 16777215.f;
  return UseReversedZ ? (1.f - normalizedDepth) : normalizedDepth;
}

inline float clear_depth_value() { return clear_depth_value(g_gxState.clearDepth); }

static inline bool requires_load_conversion(const GXTexObj_& obj) {
  switch (obj.format()) {
  case GX_TF_I4:
  case GX_TF_I8:
  case GX_TF_C4:
  case GX_TF_C8:
  case GX_TF_C14X2:
  case GX_TF_R8_PC:
    return true;
  default:
    return false;
  }
}
static inline bool is_palette_format(u32 fmt) { return fmt == GX_TF_C4 || fmt == GX_TF_C8 || fmt == GX_TF_C14X2; }
static inline bool is_depth_format(u32 fmt) {
  return fmt == GX_TF_Z8 || fmt == GX_TF_Z16 || fmt == GX_TF_Z24X8 || fmt == GX_CTF_Z4 || fmt == GX_CTF_Z8M ||
         fmt == GX_CTF_Z8L || fmt == GX_CTF_Z16L;
}

struct AttrConfig {
  u8 attrType = GX_NONE; // GXAttrType
  u8 cnt = 0xFF;         // Actual count; not GXCompCnt
  u8 compType = 0xFF;    // GXCompType
  u8 offset = 0;         // Offset within vertex
  u8 stride = 0;         // Array stride
  u8 frac = 0;
  bool le = true;
  bool nbt3 = false; // GX_NRM_NBT3
};

enum class DstAlphaMode : u8 { None, Replace, DualSource };

struct ShaderConfig {
  u8 fogType = GX_FOG_NONE;
  u8 vtxStride = 0;
  u8 lineMode : 2 = 0; // 1 = GX_LINES, 2 = GX_LINESTRIP, 3 = GX_POINTS
  u8 fogRangeEnabled : 1 = false;
  u8 zFreeze : 1 = false; // depth from the zfreeze reference plane (GenMode bit 19)
  u8 pad1 : 4 = 0;
  u8 pad2 = 0;
  std::array<AttrConfig, MaxVtxAttr> attrs;
  std::array<TevSwap, MaxTevSwap> tevSwapTable;
  std::array<TevStage, MaxTevStages> tevStages;
  u32 tevStageCount = 0;
  std::array<ColorChannelConfig, MaxColorChannels> colorChannels;
  std::array<TcgConfig, MaxTexCoord> tcgs;
  AlphaCompare alphaCompare;
  std::array<IndStage, MaxIndStages> indStages{};
  u32 numIndStages = 0;

  bool operator==(const ShaderConfig& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
};
static_assert(std::has_unique_object_representations_v<ShaderConfig>);

struct PipelineConfig;
struct PipelineOptions;

struct GXBindGroups {
  gfx::BindGroupRef textureBindGroup;
};
// Output info from shader generation
struct ShaderInfo {
  std::bitset<MaxTexCoord> sampledTexCoords;
  std::bitset<MaxTextures> sampledTextures;
  std::bitset<MaxKColors> sampledKColors;
  std::bitset<MaxColorChannels / 2> sampledColorChannels;
  std::bitset<MaxTevRegs> loadsTevReg;
  std::bitset<MaxTevRegs> writesTevReg;
  std::bitset<MaxPTTexMtx> usesPTTexMtx;
  std::bitset<MaxVtxAttr> indexAttr;
  std::bitset<MaxIndStages> usedIndStages;
  std::bitset<MaxTextures> sampledIndTextures;
  std::bitset<MaxIndTexMtxs> usedIndTexMtxs;
  u32 uniformSize = 0;
  bool usesFog : 1 = false;
  bool lightingEnabled : 1 = false;
  u8 lineMode : 2 = 0;
  bool zFreeze : 1 = false;
  bool nbtCache : 1 = false; // binormal / tangent read without NBT data: GXState::nbtCache (uniform)
};
struct BindGroupRanges {
  std::array<gfx::Range, MaxIndexAttr> vaRanges{};
};
void populate_pipeline_config(PipelineConfig& config, GXPrimitive primitive, GXVtxFmt fmt) noexcept;
// Clears state the shader does not read (konst selectors of stages without a KONST input), so
// equal shaders share one pipeline; also applied to configs loaded from the pipeline cache.
void normalize_pipeline_config(PipelineConfig& config) noexcept;
// False for configs no draw can produce (rows a since-fixed bug stored in the pipeline cache:
// e.g. a texgen count past 8 wrote texture sizes into alphaCompare, which aborts shader builds).
bool pipeline_config_valid(const PipelineConfig& config) noexcept;
wgpu::RenderPipeline build_pipeline(const PipelineConfig& config, const gfx::RenderTargetLayout& layout,
                                    const PipelineOptions& options, ArrayRef<wgpu::VertexBufferLayout> vtxBuffers,
                                    wgpu::ShaderModule shader, const char* label) noexcept;
std::string build_shader_source(const ShaderConfig& config, DstAlphaMode dstAlphaMode,
                                uint32_t normalAttachment = UINT32_MAX) noexcept;
wgpu::ShaderModule build_shader(const ShaderConfig& config, const gfx::RenderTargetLayout& layout,
                                DstAlphaMode dstAlphaMode) noexcept;
GXBindGroups build_bind_groups(const ShaderInfo& info) noexcept;

u8 comp_type_size(GXAttr attr, GXCompType type) noexcept;
u8 comp_cnt_count(GXAttr attr, GXCompCnt cnt) noexcept;

constexpr bool efb_has_alpha(GXPixelFmt format) noexcept { return format == GX_PF_RGBA6_Z24; }
// HDR (AuroraSetHdr): each draw counted (command_processor.cpp); at a display copy, whether that
// frame drew the 3D scene (previous: kept for a copy with nothing drawn, the same picture again)
void note_hdr_draw(bool perspective) noexcept;
bool hdr_frame_scene(bool previous) noexcept;
} // namespace aurora::gx
