#ifndef DOLPHIN_GXAURORA_H
#define DOLPHIN_GXAURORA_H

#include <dolphin/types.h>
#include <dolphin/gx/GXEnum.h>
#include <dolphin/gx/GXStruct.h>

#if __cplusplus
extern "C" {
#endif

//
// Subcommands for GX_AURORA.
//

/**
 * Sets the actual render viewport in native framebuffer coordinates.
 * Must be followed by six f32 values: left, top, width, height, nearz, farz.
 */
#define GX_AURORA_LOAD_VIEWPORT_RENDER 0x0001

/**
 * Sets the actual render scissor in native framebuffer coordinates.
 * Must be followed by four u32 values: left, top, width, height.
 */
#define GX_AURORA_LOAD_SCISSOR_RENDER 0x0002

/**
 * Loads a full 4x4 projection matrix, bypassing GXSetProjection's 6-parameter
 * hardware encoding. Must be followed by sixteen f32 values in row-major order.
 */
#define GX_AURORA_LOAD_PROJECTION_FULL 0x0003

/**
 * Aurora equivalent of CP_REG_ARRAYBASE_ID: sets the base address and size of a vertex array.
 * This command must be followed by a 64-bit memory address, 32-bit size, and 1-byte little-endian flag.
 * The index of the vertex array is given by the lowest 4 bits of the command ID,
 * e.g. writing GX_AURORA_LOAD_ARRAYBASE + 5 will set the vertex array for the sixth vertex attribute.
 * To set strides, use the normal CP_REG_ARRAYSTRIDE_ID register.
 */
#define GX_AURORA_LOAD_ARRAYBASE 0x0010

/**
 * Pushes a debug group to the backend graphics API. These may show in debugging tools such as RenderDoc.
 * Must be followed by a u16 string length and that many UTF-8 characters (no null terminator required).
 * It is considered an error to have unpopped debug groups at the end of the frame. They will be automatically cleared.
 */
#define GX_AURORA_DEBUG_GROUP_PUSH 0x0020

/**
 * Pops a previously pushed debug group.
 * Followed by nothing.
 */
#define GX_AURORA_DEBUG_GROUP_POP 0x0021

/**
 * Sends a debug marker to the backend graphics API.
 * Must be followed by a u16 string length and that many UTF-8 characters (no null terminator required).
 */
#define GX_AURORA_DEBUG_MARKER_INSERT 0x0022

#define GX_AURORA_LOAD_TEXOBJ 0x0030

#define GX_AURORA_LOAD_TLUT 0x0031

#define GX_AURORA_DESTROY_TEXOBJ 0x0032

#define GX_AURORA_DESTROY_TLUT 0x0033

#define GX_AURORA_DESTROY_COPY_TEX 0x0034

#define GX_AURORA_LOAD_COPY_SRC 0x0035

#define GX_AURORA_LOAD_COPY_DST 0x0036

#define GX_AURORA_LOAD_COPY_DEST 0x0037

/**
 * Sets the image data pointer of a texture map, replacing TX_SETIMAGE3 (used by GDSetTexImgPtr).
 * The texture's size, format and other settings are unchanged.
 *
 * Command format:
 *   u8  texture map ID
 *   u64 image data pointer
 */
#define GX_AURORA_SET_TEX_IMG_PTR 0x0038

#define GX_AURORA_BEGIN_OFFSCREEN 0x0039

#define GX_AURORA_END_OFFSCREEN 0x003A

#define GX_AURORA_LOAD_DISP_COPY_SRC 0x003B

/**
 * Where the next display copies land in the external frame buffer, for games that build
 * one XFB from several copies (e.g. top and bottom halves rendered in separate EFB passes).
 * Followed by:
 *   s32 destination line within the XFB (logical lines)
 *   u32 XFB height in logical lines (0 = the copy alone is the XFB, the default)
 */
#define GX_AURORA_LOAD_DISP_COPY_DST 0x003C
#define GX_AURORA_SET_XFB_ADDRESS 0x0043 // u32 guest XFB base, u8 repeat the preceding display copy

/**
 * Widescreen: orthographic draws that follow take their coordinates as screen positions of the
 * target as it is (e.g. corners a game projected from 3D with a camera already widened for the
 * display): no 4:3 layout, no HUD anchoring. Followed by:
 *   u8 1 = on, 0 = off (the default)
 */
#define GX_AURORA_SET_SCREEN_SPACE_2D 0x003D // u8: 0 off, 1 screen space, 2 kept at 4:3, centered

/**
 * The draws that follow fill the target where they cover most of it but stop short of its
 * edges (e.g. a full-screen movie a game places in its 3D scene, sized for 4:3): along each
 * axis an edge inside the target moves out to the target's edge, the draw stretched in
 * between; edges already past it stay. Draws covering less than half of the target either way,
 * or reaching behind the camera, are left alone. Followed by:
 *   u8  1 = on, 0 = off (the default)
 *   f32 x, f32 y: a shift (NDC) the projection carries that is not the frame's, e.g. a scissor
 *       box offset folded into it to render part of the frame; the frame's edges are where
 *       they are without it
 */
#define GX_AURORA_SET_FILL_SCREEN 0x003E

/**
 * Draw primitives with the vertex count derived from a byte length, as written by
 * GXBegin(prim, fmt, GX_AUTO). Must be followed by a u8 draw opcode (vtxfmt|prim),
 * a u32 vertex data byte length, then that many bytes of vertex data. The byte length
 * must be a whole multiple of the current vertex size or zero (no draw).
 */
#define GX_AURORA_DRAW_SIZED 0x0040

/**
 * Draw pre-merged triangles with a prebuilt index buffer, as written by the display
 * list optimizer (aurora::gx::dl::optimize). Must be followed by a u8 draw opcode
 * (vtxfmt | GX_TRIANGLES), a u16 vertex count, a u32 index count, that many u16
 * indices, then vertex count * vertex size bytes of packed vertex data. Index data
 * is always host-endian regardless of stream endianness.
 */
#define GX_AURORA_DRAW_INDEXED 0x0041

/** Sets whether subsequent draws wait for pipeline compilation. Followed by a u8 boolean. */
#define GX_AURORA_SET_DRAWS_BLOCKING 0x0042

/**
 * Asynchronous readback of EFB points.
 *
 * Command format:
 *   u64 stream
 *   u64 sequence
 *   u32 count
 *   u8  alphaReadMode            GXAlphaReadMode
 *   count times:
 *     u64 key
 *     u8  kind                   AuroraReadbackPeekKind
 *     u16 x
 *     u16 y
 */
#define GX_AURORA_READBACK_CAPTURE_PEEKS 0x0050

/**
 * Asynchronous readback of texture copies.
 *
 * Command format:
 *   u64 stream
 *   u64 sequence
 *   u32 count
 *   count times:
 *     u64 key
 *     u64 src                    GXCopyTex dest address
 */
#define GX_AURORA_READBACK_CAPTURE_COPIES 0x0051

/**
 * Clears the current EFB, or a rectangle of it.
 *
 * Command format:
 *   u8  flags (0x01 = color, 0x02 = alpha, 0x04 = depth, 0x08 = whole target)
 *   u32 left, top, width, height (EFB coordinates; ignored for the whole target)
 *   u8  r, g, b, a
 *   u32 z (24-bit, as in GXSetCopyClear)
 */
#define GX_AURORA_CLEAR 0x0052

#define GX2_SET_POLYGON_OFFSET 0x1000

/*
 * Debug marker stuff
 */

/**
 * Pushes a debug group to the backend graphics API. These may show in debugging tools such as RenderDoc.
 * It is considered an error to have unpopped debug groups at the end of the frame. They will be automatically cleared.
 */
void GXPushDebugGroup(const char* label);

/**
 * Pop a debug group previously pushed via GXPushDebugGroup().
 */
void GXPopDebugGroup();

/**
 * Sends a debug marker to the backend graphics API. These may show in debugging tools such as RenderDoc.
 */
void GXInsertDebugMarker(const char* label);

typedef enum _AuroraViewportPolicy {
  AURORA_VIEWPORT_FIT = 0,     // Preserve logical aspect in the content framebuffer
  AURORA_VIEWPORT_STRETCH = 1, // Match content framebuffer aspect to the native surface
  AURORA_VIEWPORT_NATIVE = 2,  // Use active framebuffer pixels directly
} AuroraViewportPolicy;

/**
 * Configures content framebuffer sizing and how GXSetViewport/GXSetScissor parameters are applied to rendering.
 * When AURORA_VIEWPORT_NATIVE is used, GXSetTexCopySrc/GXSetTexCopyDst will use native framebuffer resolution.
 */
void AuroraSetViewportPolicy(AuroraViewportPolicy policy);

/**
 * Widescreen: the content framebuffer gets this display aspect (width / height) instead of the
 * logical one (0 = off, < 0 = the window's aspect). Perspective projections are widened to it;
 * orthographic draws keep their logical aspect, centered, unless they span the whole viewport
 * width (backgrounds, fades, letterbox bars), which stretch to it.
 */
void AuroraSetDisplayAspect(float aspect);

/**
 * With a display aspect set: frames scanned out with fewer lines than the logical frame buffer
 * (letterboxed cinematics) fill the screen instead: presented stretched to the full height, with
 * their 3D framing opened up (vertically, or horizontally if the display is wider still) and their
 * 2D squeezed to keep its shape.
 */
void AuroraSetLetterboxFill(bool fill);

/**
 * CRT gamma correction when presenting: 0 off, 1 the full filter (a component-video CRT's
 * gamma and colors), more than 1 stronger (at most 2).
 */
void AuroraSetColorCorrection(float strength);

/**
 * HDR output: frames are presented on a 16-bit float surface (on Windows shown as scRGB, linear
 * BT.709 with 1.0 = 80 nits), the game's picture with its white at paperWhiteNits and its
 * highlights expanded toward peakNits (frames that draw no 3D scene - menus, all-2D screens - stay
 * at paper white), the ImGui interface at paper white. Only while the surface offers that format;
 * the caller turns it on only on a display in HDR mode. Off: SDR as before.
 */
void AuroraSetHdr(bool enabled, float paperWhiteNits, float peakNits);

/**
 * How HDR frames are sent: 0 scRGB (a 16-bit float surface; Direct3D 12, or Vulkan with the
 * extended linear sRGB color space), 1 HDR10 (a 10-bit surface, PQ-encoded BT.2020; Vulkan with
 * the HDR10 color space). On Vulkan something must give the swap chain that color space: Dawn
 * creates it as sRGB (Twin Snakes Recomp has a layer for it).
 */
void AuroraSetHdrEncoding(int encoding);

/** 1 while frames are presented in HDR (the surface took the HDR format), 0 otherwise. */
int AuroraHdrActive(void);

/**
 * The VI's horizontal scaler: a composed XFB is presented this much wider than its pixels
 * (the display width over the frame buffer's, e.g. 640 / 512 = 1.25 for a game that renders
 * 512 pixels wide and lets the VI stretch them). 1 = no scaling.
 */
void AuroraSetXfbScaleX(float scale);

/**
 * Anisotropic filtering forced on (Dolphin's "Anisotropic Filtering" enhancement): textures that
 * are mipmapped and not point-sampled get at least `level` (1 = off, the game's own request only;
 * 2, 4, 8 or 16), with linear filtering, which anisotropy needs. Takes effect from the next draw.
 */
void AuroraSetForcedAnisotropy(uint16_t level);

/**
 * With a display aspect set: 2D draws (and off-center 3D ones) clearly on the left or right of
 * the logical screen move to that edge of the wider target instead of keeping the 4:3 layout,
 * e.g. for a game's HUD. Consecutive draws without state changes keep the first one's decision.
 */
void AuroraSetHudAnchoring(bool anchor);

/**
 * With HUD anchoring: a window of the HUD is open at one side (-1 left, 1 right, 0 none), laid out
 * in the 4:3 frame from that side's edge (a list there and a panel next to it, e.g. a game's item
 * window): every 2D piece reaching from that side to past the middle goes to that edge with it,
 * so the window stays together.
 */
void AuroraSetHudWindowSide(int side);

/**
 * The HUD window (AuroraSetHudWindowSide) is still opening and the usual HUD is drawn with it (the
 * other side's pieces too): a piece reaching into the far fifth of the 4:3 frame is not taken into
 * the window's rows then. Once the window is fully open its rows may slide out that far.
 */
void AuroraSetHudWindowOpening(bool opening);

/**
 * The player aims in a first-person view (The Twin Snakes' Stinger): its sight's 2D pieces at the
 * sides go to the screen's edges, but markers that follow a target (drawn where the game projects
 * it with its widened view) keep their shape and go where the game put them. Told apart by their
 * shape - slanted lines, tall line boxes, small squares - and by moving. Off while the game is paused.
 */
void AuroraSetHudAimView(bool aiming);

/**
 * Letterbox bars left out: an orthographic draw of two full-width quads, one from the top edge and
 * one from the bottom edge, over a picture drawn to the whole frame (a game's cinematic bars).
 */
void AuroraSetNoLetterbox(bool on);
/**
 * Letterbox bars (letterbox_bars: The Twin Snakes' cutscenes and event cameras): 0 drawn, 1 left out (the
 * whole picture behind them shows), 2 fill - on a widened target the 3D of a letterboxed frame is zoomed
 * so the band between the bars fills the screen, the sides opening up, and the bars are left out (the
 * band's framing kept: nothing the bars hid shows). (AuroraSetNoLetterbox(on): 1 or 0.)
 */
void AuroraSetLetterboxMode(int mode);

/**
 * Ubershaders: 0 off (a draw whose pipeline is still compiling is skipped), 1 hybrid (a generic
 * shader draws it meanwhile; default), 2 exclusive (every draw uses the generic shader: testing).
 */
void AuroraSetUberShaders(int mode);

/**
 * With a display aspect set: perspective projections with these aspects (width / height) were
 * already widened by the game for the wider target, like those at the logical aspect times the
 * widening, and are shown as they are (e.g. a cinematic camera's 2.105 inside a full frame,
 * widened to 2.105 times the widening). At most 8; replaces the previous list.
 */
void AuroraSetWidenedAspects(const float* aspects, u32 count);

/**
 * Retrieves the current content framebuffer size.
 */
void AuroraGetRenderSize(u32* width, u32* height);

/**
 * Flush pending GX state and wait for FIFO processing without signaling a draw-done callback.
 */
void AuroraGXSync(void);

/**
 * When true, GX draws block and wait for their pipeline compilation to complete, if not already done.
 * When false, GX draws are skipped if their pipeline is not yet compiled.
 * Defaults to false ("async pipelines"). Applies to all future draws.
 */
void AuroraSetDrawsBlocking(bool blocking);

/**
 * Sets the actual render viewport in native framebuffer coordinates.
 * Overrides the automatically scaled values set by the logical GXSetViewport.
 */
void GXSetViewportRender(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz);

/**
 * Sets the actual render scissor in native framebuffer coordinates.
 * Overrides the automatically scaled values set by the logical GXSetScissor.
 */
void GXSetScissorRender(u32 left, u32 top, u32 wd, u32 ht);

void GX2SetPolygonOffset(f32 mFrontOffset, f32 mFrontScale, f32 mBackOffset, f32 mBackScale, f32 mClamp);

/**
 * Load an arbitrary 4x4 projection matrix, avoiding the 6-parameter hardware encoding.
 */
void GXSetProjectionFull(const void* mtx);

/**
 * Create an offscreen framebuffer and switch rendering to it.
 * All subsequent GX rendering will target this framebuffer until GXRestoreFrameBuffer() is called.
 * Use GXCopyTex to resolve the offscreen content into a texture.
 */
void GXCreateFrameBuffer(u32 width, u32 height);

/**
 * Restore rendering to the main EFB framebuffer.
 * Must be called after GXCreateFrameBuffer() to resume normal rendering.
 */
void GXRestoreFrameBuffer(void);

/**
 * Clears the current EFB or offscreen framebuffer like GXCopyTex/GXCopyDisp with clear = true.
 * The color and z values match GXSetCopyClear.
 */
void GXClear(GXBool color, GXBool alpha, GXBool depth, GXColor clearColor, u32 clearZ);
/** Same as GXClear, limited to a rectangle in EFB coordinates. */
void GXClearSubrect(GXBool color, GXBool alpha, GXBool depth, GXColor clearColor, u32 clearZ, u32 left, u32 top,
                    u32 width, u32 height);

/*
 * Asynchronous readback APIs
 *
 * On original hardware, GXPeekZ and GXPeekARGB read the EFB contents directly, and GXCopyTex writes directly to
 * CPU-visible memory. On modern hardware, GPU work is broadly asynchronous and attempting to read data back right away
 * would stall our main thread until the GPU finishes all of its current work and writes the results, leaving the GPU
 * idle while we finish our current frame.
 *
 * Instead of trying to replicate the original behavior, Aurora's readback APIs request data and then allow it to be
 * read a few frames later, whenever the GPU has finished the work. For most cases, the delay is imperceptible: a
 * GXPeekZ that determines whether a lens flare is visible will simply have the visibility change delayed by a frame or
 * two.
 *
 * For simplicity's sake, the API is designed for multiple "peeks" or copies to be requested at once, where some games
 * may call GXPeekZ or GXCopyTex back-to-back for different points or formats/regions. Aurora will dispatch and deliver
 * the results in one go.
 *
 * To use it:
 * 1. Create a stream for each logical consumer, such as a lens flare probe.
 * 2. Where the game reads the data, first collect the results of an earlier capture with Get, then
 *    request a new one with Capture. A capture uses the EFB's contents at that point in the frame.
 * 3. Expect no results at first. Keep the previous value or use a default.
 *
 * Each item has a key that you choose and keep stable across frames, such as an actor ID. Results are
 * looked up by key. A stream only holds the results (and therefore keys) of its most recent completed capture.
 *
 *   // Once:
 *   AuroraReadbackStream stream = AuroraReadbackCreateStream();
 *
 *   // Each frame, where the game used to call GXPeekZ:
 *   u32 depth[2];
 *   AuroraReadbackDest results[] = {
 *       {0, &depth[0], sizeof(u32)},
 *       {1, &depth[1], sizeof(u32)},
 *   };
 *   if (AuroraReadbackGet(stream, results, 2)) {
 *     for (int i = 0; i < 2; ++i) {
 *       if (results[i].found) {
 *         visible[i] = depth[i] == 0xFFFFFF;
 *       }
 *     }
 *   }
 *   const AuroraReadbackPeekRequest points[] = {
 *       {0, AURORA_READBACK_PEEK_Z, x[0], y[0]},
 *       {1, AURORA_READBACK_PEEK_Z, x[1], y[1]},
 *   };
 *   AuroraReadbackCapturePeeks(stream, points, 2);
 */

/** Identifies a readback stream. 0 is never a valid stream. */
typedef u64 AuroraReadbackStream;

typedef enum _AuroraReadbackPeekKind {
  AURORA_READBACK_PEEK_Z,    // Depth (GXPeekZ)
  AURORA_READBACK_PEEK_ARGB, // Color (GXPeekARGB w/ alpha from GXPokeAlphaRead)
} AuroraReadbackPeekKind;

typedef struct {
  u64 key;
  AuroraReadbackPeekKind kind;
  u16 x;
  u16 y;
} AuroraReadbackPeekRequest;

typedef struct {
  u64 key;
  const void* src; // dest passed to GXCopyTex (unique identifier; not a real pointer)
} AuroraReadbackCopySrc;

typedef struct {
  u64 key;
  void* dest;   // Written when key found in the latest completed capture
  u32 size;     // Exact size of the result: sizeof(u32) for a peek, or the copy's size (see GXGetTexBufferSize)
  GXBool found; // Set to GX_TRUE when found & written
} AuroraReadbackDest;

/** Creates a stream for one consumer of readback results. */
AuroraReadbackStream AuroraReadbackCreateStream();
void AuroraReadbackDestroyStream(AuroraReadbackStream stream);

/**
 * Requests EFB values at this point in the frame's rendering.
 * Values are read back asynchronously and can be retrieved later with AuroraReadbackGet.
 *
 * Returns GX_TRUE if the capture was accepted. If GX_FALSE, either readback is unavailable (on this GPU, or with MSAA
 * enabled), or the request was invalid (and logged).
 */
GXBool AuroraReadbackCapturePeeks(AuroraReadbackStream stream, const AuroraReadbackPeekRequest* requests, u32 count);

/**
 * Requests the data of earlier GXCopyTex calls, as the hardware would have written it to main memory.
 * Texture data is read back asynchronously and can be retrieved later with AuroraReadbackGet.
 *
 * Returns GX_TRUE if the capture was accepted. If GX_FALSE, either readback is unavailable (on this GPU, or with MSAA
 * enabled), or the request was invalid (and logged).
 */
GXBool AuroraReadbackCaptureCopies(AuroraReadbackStream stream, const AuroraReadbackCopySrc* srcs, u32 count);

/**
 * Captures the current EFB/offscreen pass contents at full resolution RGBA8.
 * Texture data is read back asynchronously and can be retrieved later with AuroraReadbackGet.
 *
 * Returns GX_TRUE if the capture was accepted. If GX_FALSE, the request was invalid (and logged).
 */
GXBool AuroraReadbackCaptureColor(AuroraReadbackStream stream, u64 key, u32* width, u32* height);

/**
 * Retrieves results from the stream's most recent completed capture. A peek result is a u32, as GXPeekZ or GXPeekARGB
 * returns it; a copy result is the texture data as GXCopyTex would have written it to main memory.
 *
 * Returns GX_TRUE if any were found. Each destination's `found` allows you to check individual results. A destination
 * whose size doesn't match its result is not found (and logged).
 */
GXBool AuroraReadbackGet(AuroraReadbackStream stream, AuroraReadbackDest* dests, u32 count);

#if __cplusplus
}
#endif

#endif
