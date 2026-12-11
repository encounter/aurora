#ifndef AURORA_GFX_H
#define AURORA_GFX_H

#ifdef __cplusplus
#include <cstdint>

extern "C" {
#else
#include "stdint.h"
#endif

#if !defined(NDEBUG) && !defined(AURORA_GFX_DEBUG_GROUPS)
#define AURORA_GFX_DEBUG_GROUPS
#endif

void push_debug_group(const char* label);
void pop_debug_group();

typedef struct {
  uint32_t queuedPipelines;
  uint32_t createdPipelines;
  uint32_t drawCallCount;
  uint32_t mergedDrawCallCount;
  uint32_t lastVertSize;
  uint32_t lastUniformSize;
  uint32_t lastIndexSize;
  uint32_t lastStorageSize;
  uint32_t lastTextureUploadSize;
  uint32_t skippedDraws; // since startup: draws skipped because their pipeline was not built yet
  uint32_t uberDraws;    // since startup: draws recorded with the ubershader
} AuroraStats;

const AuroraStats* aurora_get_stats();
float aurora_get_fps();

void aurora_enable_vsync(bool enabled);

// The primary target's presents since startup and the time its render worker spent in them:
// waiting for a surface texture (acquireNs) and in Present (presentNs). With V-Sync, or a driver
// that forces it, the waits for the display show up here.
void aurora_get_present_timing(uint64_t* presents, uint64_t* acquireNs, uint64_t* presentNs);
// The present mode the primary target is configured with (WGPUPresentMode; 0 before the first)
uint32_t aurora_get_present_mode();

#ifdef __cplusplus
}
#endif

#endif
