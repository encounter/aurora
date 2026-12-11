#include "present_target.hpp"

#include "efb.hpp"
#include "frame.hpp"
#include "render_worker.hpp"
#include "../webgpu/gpu_prof.hpp"
#include "../internal.hpp"
#include "../window.hpp"

#include <aurora/gfx.h>
#include <aurora/webgpu.hpp>
#include <tracy/Tracy.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <ranges>
#include <string>
#include <unordered_map>
#include <vector>

namespace aurora::gfx {
namespace present {

struct TargetState {
  std::mutex mutex;
  std::mutex configMutex;
  wgpu::Surface surface;
  WGPUSurface identity = nullptr;
  std::string label;
  std::vector<wgpu::TextureFormat> formats;
  std::vector<wgpu::PresentMode> presentModes;
  AuroraWindowSize size{};
  wgpu::TextureFormat format = wgpu::TextureFormat::Undefined;
  wgpu::CompositeAlphaMode alphaMode = wgpu::CompositeAlphaMode::Auto;
  wgpu::TextureUsage usage = wgpu::TextureUsage::RenderAttachment;
  wgpu::SurfaceConfiguration applied{};
  wgpu::Future lastSubmission{};
  std::atomic<uint64_t> generation = 1;
  std::atomic_bool retired = false;
  uint64_t revision = 1;
  uint64_t appliedRevision = 0;
  bool dirty = true;
  bool vsync = true;
  std::atomic_bool sdlManaged = false;
  std::atomic<PresentTargetStatus> status = PresentTargetStatus::Pending;
};

} // namespace present

namespace {

constexpr Module Log{"aurora::gfx::present"};
std::mutex g_bindMutex;
// aurora_get_present_timing / aurora_get_present_mode (the primary target's)
std::atomic<uint64_t> g_presents{0}, g_acquireNs{0}, g_presentNs{0};
std::atomic<uint32_t> g_presentMode{0};

const char* present_mode_name(wgpu::PresentMode mode) {
  switch (mode) {
  case wgpu::PresentMode::Fifo:
    return "Fifo (V-Sync)";
  case wgpu::PresentMode::FifoRelaxed:
    return "FifoRelaxed (V-Sync, tears when late)";
  case wgpu::PresentMode::Immediate:
    return "Immediate (no V-Sync, tears)";
  case wgpu::PresentMode::Mailbox:
    return "Mailbox (no V-Sync, no tearing)";
  default:
    return "undefined";
  }
}

uint64_t elapsed_ns(std::chrono::steady_clock::time_point since) {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - since).count());
}
std::mutex g_targetsMutex;
std::unordered_map<PresentTargetId, std::shared_ptr<present::TargetState>> g_targets;
PresentTargetId g_nextId = 1;
std::atomic g_xfbTarget = InvalidPresentTarget;

std::shared_ptr<present::TargetState> find_target(PresentTargetId id) {
  std::lock_guard lock{g_targetsMutex};
  const auto it = g_targets.find(id);
  return it != g_targets.end() ? it->second : nullptr;
}

uint32_t logical_extent(uint32_t nativeExtent, float scale) {
  if (!nativeExtent) {
    return 0;
  }
  return static_cast<uint32_t>(
      std::clamp(std::round(nativeExtent / static_cast<double>(scale)), 1.0, static_cast<double>(UINT32_MAX)));
}

AuroraWindowSize target_size(uint32_t width, uint32_t height, float scale) {
  scale = std::isfinite(scale) && scale > 0.f ? scale : 1.f;
  return {
      .width = logical_extent(width, scale),
      .height = logical_extent(height, scale),
      .native_fb_width = width,
      .native_fb_height = height,
      .scale = scale,
  };
}

bool supports(const present::TargetState& target, wgpu::TextureFormat format) {
  return std::ranges::find(target.formats, format) != target.formats.end();
}

// --- HDR output (AuroraSetHdr) -------------------------------------------------------------------
// The primary target takes a 16-bit float format (Windows shows it as scRGB: linear BT.709, 1.0 =
// 80 nits), or with the HDR10 encoding a 10-bit one written PQ-encoded in BT.2020 (Vulkan: whatever
// gives the swap chain its HDR color space - Dawn creates it as sRGB). The game's picture, drawn and resampled in SDR as always, is decoded (gamma 2.2: SDR
// content was made for such displays), its highlights expanded toward the peak (luminance above
// 75% of SDR white rises smoothly to peak / paper white at SDR white, moving halfway toward white
// as it rises, as msr2ds does) and scaled to paper white. The ImGui interface is drawn into a layer
// of its own (color premultiplied by coverage) and put over the picture at paper white; under it
// the picture is not expanded (a see-through backdrop darkens it as in SDR). Frames without the 3D
// scene (menus, the codec: all 2D) are not expanded.
// AURORA_HDR_DUMP=<folder> (tests): every AURORA_HDR_DUMP_EVERY-th HDR frame (default 600, at
// most 20 files) is also drawn into a float texture and written as hdr_<n>.bin: "HDR1", width,
// height (u32), then RGBA half floats (scRGB) row by row.
constexpr const char* kHdrShader = R"""(
@group(0) @binding(0) var game_sampler: sampler;
@group(0) @binding(1) var game_texture: texture_2d<f32>;
@group(0) @binding(2) var ui_texture: texture_2d<f32>;
struct Params {
    rect: vec4<f32>,   // the picture's viewport (pixels)
    hdr: vec4<f32>,    // x paper white / 80, y peak / paper white, z the knee, w how far highlights move toward white
    flags: vec4<f32>,  // x 1: the frame drew the 3D scene, y 1: HDR10 (PQ, BT.2020) instead of scRGB
};
@group(0) @binding(3) var<uniform> params: Params;

var<private> pos: array<vec2<f32>, 3> = array<vec2<f32>, 3>(vec2(-1.0, 1.0), vec2(-1.0, -3.0), vec2(3.0, 1.0));

@vertex
fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
    return vec4<f32>(pos[i], 0.0, 1.0);
}

fn to_linear(c: vec3<f32>) -> vec3<f32> { return pow(max(c, vec3(0.0)), vec3(2.2)); }

// SMPTE ST 2084 (PQ) of absolute luminance
fn pq(nits: vec3<f32>) -> vec3<f32> {
    let y = pow(clamp(nits / 10000.0, vec3(0.0), vec3(1.0)), vec3(0.1593017578125));
    return pow((vec3(0.8359375) + 18.8515625 * y) / (vec3(1.0) + 18.6875 * y), vec3(78.84375));
}

fn expand(c: vec3<f32>) -> vec3<f32> {
    let r = params.hdr.y;
    let k = params.hdr.z;
    let y = dot(c, vec3(0.2126, 0.7152, 0.0722));
    if (y <= k || r <= 1.0) {
        return c;
    }
    let t = min((y - k) / (1.0 - k), 1.0);
    let y2 = y + (r - 1.0) * t * t;
    return mix(c * (y2 / y), vec3(y2), params.hdr.w * t);
}

@fragment
fn fs_main(@builtin(position) fragPos: vec4<f32>) -> @location(0) vec4<f32> {
    let u = textureLoad(ui_texture, vec2<i32>(fragPos.xy), 0);
    let uv = (fragPos.xy - params.rect.xy) / params.rect.zw;
    let inside = all(uv >= vec2(0.0)) && all(uv <= vec2(1.0));
    let g = textureSampleLevel(game_texture, game_sampler, clamp(uv, vec2(0.0), vec2(1.0)), 0.0).rgb *
            select(0.0, 1.0, inside);
    let lin = to_linear(g);
    var e = lin;
    if (params.flags.x > 0.5) {
        e = expand(lin);
    }
    let game = mix(e, lin, smoothstep(0.0, 0.25, u.a)) * params.hdr.x;
    var ui = vec3(0.0);
    if (u.a > 0.0) {
        ui = to_linear(u.rgb / u.a) * params.hdr.x;
    }
    let scrgb = game * (1.0 - u.a) + ui * u.a;
    if (params.flags.y > 0.5) {
        // columns: BT.709 R, G, B in BT.2020
        let to2020 = mat3x3<f32>(vec3(0.6274, 0.0691, 0.0164), vec3(0.3293, 0.9195, 0.0880), vec3(0.0433, 0.0114, 0.8956));
        return vec4(pq(to2020 * (scrgb * 80.0)), 1.0);
    }
    return vec4(scrgb, 1.0);
}
)""";

struct HdrUniform {
  float rect[4];
  float hdr[4];
  float flags[4];
};

struct HdrResources {
  wgpu::RenderPipeline pipeline;     // scRGB (RGBA16Float); also the dumps (AURORA_HDR_DUMP: always scRGB)
  wgpu::RenderPipeline pipelinePq;   // HDR10 (RGB10A2Unorm)
  wgpu::BindGroupLayout layout;
  wgpu::Buffer uniform, dumpUniform;
  wgpu::Texture ui;
  wgpu::TextureView uiView;
  uint32_t uiWidth = 0, uiHeight = 0;
  uint64_t frames = 0;
  int dumps = 0;
};
HdrResources g_hdrRes;

wgpu::RenderPipeline make_hdr_pipeline(const wgpu::ShaderModule& module, const wgpu::PipelineLayout& layout,
                                       wgpu::TextureFormat format) {
  const wgpu::ColorTargetState target{
      .format = format,
      .writeMask = wgpu::ColorWriteMask::All,
  };
  const wgpu::FragmentState fragment{
      .module = module,
      .entryPoint = "fs_main",
      .targetCount = 1,
      .targets = &target,
  };
  const wgpu::RenderPipelineDescriptor desc{
      .label = "HDR present pipeline",
      .layout = layout,
      .vertex = wgpu::VertexState{.module = module, .entryPoint = "vs_main"},
      .primitive = wgpu::PrimitiveState{.topology = wgpu::PrimitiveTopology::TriangleList},
      .multisample = wgpu::MultisampleState{.count = 1, .mask = UINT32_MAX},
      .fragment = &fragment,
  };
  return webgpu::g_device.CreateRenderPipeline(&desc);
}

void hdr_init() {
  auto& r = g_hdrRes;
  if (r.pipeline) {
    return;
  }
  wgpu::ShaderSourceWGSL source{};
  source.code = kHdrShader;
  const wgpu::ShaderModuleDescriptor moduleDesc{.nextInChain = &source, .label = "HDR present module"};
  const auto module = webgpu::g_device.CreateShaderModule(&moduleDesc);
  const std::array entries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .sampler = wgpu::SamplerBindingLayout{.type = wgpu::SamplerBindingType::Filtering},
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 1,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture = wgpu::TextureBindingLayout{.sampleType = wgpu::TextureSampleType::Float,
                                                .viewDimension = wgpu::TextureViewDimension::e2D},
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 2,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture = wgpu::TextureBindingLayout{.sampleType = wgpu::TextureSampleType::Float,
                                                .viewDimension = wgpu::TextureViewDimension::e2D},
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 3,
          .visibility = wgpu::ShaderStage::Fragment,
          .buffer = wgpu::BufferBindingLayout{.type = wgpu::BufferBindingType::Uniform,
                                              .minBindingSize = sizeof(HdrUniform)},
      },
  };
  const wgpu::BindGroupLayoutDescriptor layoutDesc{
      .label = "HDR present bind group layout",
      .entryCount = entries.size(),
      .entries = entries.data(),
  };
  r.layout = webgpu::g_device.CreateBindGroupLayout(&layoutDesc);
  const wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{.bindGroupLayoutCount = 1, .bindGroupLayouts = &r.layout};
  const auto pipelineLayout = webgpu::g_device.CreatePipelineLayout(&pipelineLayoutDesc);
  r.pipeline = make_hdr_pipeline(module, pipelineLayout, wgpu::TextureFormat::RGBA16Float);
  r.pipelinePq = make_hdr_pipeline(module, pipelineLayout, wgpu::TextureFormat::RGB10A2Unorm);
  const wgpu::BufferDescriptor bufferDesc{
      .label = "HDR present uniform",
      .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
      .size = sizeof(HdrUniform),
  };
  r.uniform = webgpu::g_device.CreateBuffer(&bufferDesc);
  r.dumpUniform = webgpu::g_device.CreateBuffer(&bufferDesc);
}

void hdr_dump(const wgpu::BindGroup& bindGroup, uint32_t width, uint32_t height) { // (bindGroup: dumpUniform's)
  const char* dir = getenv("AURORA_HDR_DUMP");
  auto& r = g_hdrRes;
  if (!dir || !*dir || r.dumps >= 20) {
    return;
  }
  const char* every = getenv("AURORA_HDR_DUMP_EVERY");
  const uint64_t n = every && atoi(every) > 0 ? static_cast<uint64_t>(atoi(every)) : 600;
  if (r.frames % n != 0) {
    return;
  }
  const wgpu::TextureDescriptor texDesc{
      .label = "HDR dump",
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc,
      .size = {width, height, 1},
      .format = wgpu::TextureFormat::RGBA16Float,
  };
  const auto tex = webgpu::g_device.CreateTexture(&texDesc);
  const uint32_t rowBytes = (width * 8 + 255) & ~255u;
  const wgpu::BufferDescriptor bufDesc{
      .label = "HDR dump readback",
      .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
      .size = static_cast<uint64_t>(rowBytes) * height,
  };
  const auto buf = webgpu::g_device.CreateBuffer(&bufDesc);
  auto encoder = webgpu::g_device.CreateCommandEncoder();
  const wgpu::RenderPassColorAttachment attachment{
      .view = tex.CreateView(),
      .loadOp = wgpu::LoadOp::Clear,
      .storeOp = wgpu::StoreOp::Store,
  };
  const wgpu::RenderPassDescriptor passDesc{.colorAttachmentCount = 1, .colorAttachments = &attachment};
  auto pass = encoder.BeginRenderPass(&passDesc);
  pass.SetViewport(0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f);
  pass.SetPipeline(r.pipeline);
  pass.SetBindGroup(0, bindGroup);
  pass.Draw(3);
  pass.End();
  const wgpu::TexelCopyTextureInfo src{.texture = tex};
  const wgpu::TexelCopyBufferInfo dst{.layout = {.offset = 0, .bytesPerRow = rowBytes, .rowsPerImage = height},
                                      .buffer = buf};
  const wgpu::Extent3D size{width, height, 1};
  encoder.CopyTextureToBuffer(&src, &dst, &size);
  const auto cmd = encoder.Finish();
  webgpu::g_queue.Submit(1, &cmd);
  bool ok = false;
  const auto future = buf.MapAsync(wgpu::MapMode::Read, 0, bufDesc.size, wgpu::CallbackMode::WaitAnyOnly,
                                   [&ok](wgpu::MapAsyncStatus status, wgpu::StringView) {
                                     ok = status == wgpu::MapAsyncStatus::Success;
                                   });
  webgpu::g_instance.WaitAny(future, UINT64_MAX);
  if (!ok) {
    return;
  }
  const auto* data = static_cast<const uint8_t*>(buf.GetConstMappedRange(0, bufDesc.size));
  const std::string path = std::string(dir) + "/hdr_" + std::to_string(r.frames) + ".bin";
  if (FILE* f = fopen(path.c_str(), "wb")) {
    const uint32_t head[3] = {0x31524448u, width, height}; // "HDR1"
    fwrite(head, sizeof head, 1, f);
    for (uint32_t y = 0; y < height; ++y) {
      fwrite(data + static_cast<size_t>(y) * rowBytes, width * 8, 1, f);
    }
    fclose(f);
    ++r.dumps;
    Log.info("HDR dump {} ({}x{})", path, width, height);
  }
  buf.Unmap();
}

// The primary present in HDR: the interface into its layer, then the picture and the layer into the surface
void hdr_present(const wgpu::CommandEncoder& encoder, const wgpu::TextureView& view, const present::Request& request,
                 uint32_t width, uint32_t height, bool pq) {
  hdr_init();
  auto& r = g_hdrRes;
  if (!r.uiView || r.uiWidth != width || r.uiHeight != height) {
    const wgpu::TextureDescriptor uiDesc{
        .label = "HDR interface layer",
        .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
        .size = {width, height, 1},
        .format = webgpu::g_efbFormat,
    };
    r.ui = webgpu::g_device.CreateTexture(&uiDesc);
    r.uiView = r.ui.CreateView();
    r.uiWidth = width;
    r.uiHeight = height;
  }
  {
    const wgpu::RenderPassColorAttachment attachment{
        .view = r.uiView,
        .loadOp = wgpu::LoadOp::Clear,
        .storeOp = wgpu::StoreOp::Store,
        .clearValue = {0.0, 0.0, 0.0, 0.0},
    };
    const wgpu::RenderPassDescriptor passDesc{
        .label = "HDR interface pass",
        .colorAttachmentCount = 1,
        .colorAttachments = &attachment,
        .timestampWrites = webgpu::gpu_prof::pass_writes("ImGui"),
    };
    const auto pass = encoder.BeginRenderPass(&passDesc);
    if (request.imguiDrawData) {
      pass.SetViewport(0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f);
      pass.SetScissorRect(0, 0, width, height);
      imgui::render(pass, request.imguiDrawData);
    }
    pass.End();
  }
  const float paper = webgpu::g_hdr.paper.load(std::memory_order_acquire);
  const float peak = webgpu::g_hdr.peak.load(std::memory_order_acquire);
  const auto& vp = request.viewport;
  HdrUniform u{
      .rect = {vp.left, vp.top, std::max(vp.width, 1.f), std::max(vp.height, 1.f)},
      .hdr = {paper / 80.f, peak / paper, 0.75f, 0.5f},
      .flags = {request.scene3d ? 1.f : 0.f, pq ? 1.f : 0.f, 0.f, 0.f},
  };
  webgpu::g_queue.WriteBuffer(r.uniform, 0, &u, sizeof u);
  u.flags[1] = 0.f;
  webgpu::g_queue.WriteBuffer(r.dumpUniform, 0, &u, sizeof u);
  const auto bind = [&](const wgpu::Buffer& uniform) {
    const std::array entries{
        wgpu::BindGroupEntry{.binding = 0, .sampler = request.source.sampler},
        wgpu::BindGroupEntry{.binding = 1, .textureView = request.source.view},
        wgpu::BindGroupEntry{.binding = 2, .textureView = r.uiView},
        wgpu::BindGroupEntry{.binding = 3, .buffer = uniform, .size = sizeof(HdrUniform)},
    };
    const wgpu::BindGroupDescriptor bindDesc{.layout = r.layout, .entryCount = entries.size(), .entries = entries.data()};
    return webgpu::g_device.CreateBindGroup(&bindDesc);
  };
  const auto bindGroup = bind(r.uniform);
  const wgpu::RenderPassColorAttachment attachment{
      .view = view,
      .loadOp = wgpu::LoadOp::Clear,
      .storeOp = wgpu::StoreOp::Store,
  };
  const wgpu::RenderPassDescriptor passDesc{
      .label = "HDR present pass",
      .colorAttachmentCount = 1,
      .colorAttachments = &attachment,
      .timestampWrites = webgpu::gpu_prof::pass_writes("Present blit"),
  };
  auto pass = encoder.BeginRenderPass(&passDesc);
  pass.SetViewport(0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f);
  pass.SetPipeline(pq ? r.pipelinePq : r.pipeline);
  pass.SetBindGroup(0, bindGroup);
  pass.Draw(3);
  pass.End();
  ++r.frames;
  if (getenv("AURORA_HDR_DUMP")) {
    hdr_dump(bind(r.dumpUniform), width, height);
  }
}

// The primary target's format while HDR is on (Undefined: off, or the surface does not offer it)
wgpu::TextureFormat hdr_target_format(const present::TargetState& target) {
  if (!webgpu::g_hdr.enabled.load(std::memory_order_acquire)) {
    return wgpu::TextureFormat::Undefined;
  }
  const auto format = webgpu::g_hdr.encoding.load(std::memory_order_acquire) == 1 ? wgpu::TextureFormat::RGB10A2Unorm
                                                                                  : wgpu::TextureFormat::RGBA16Float;
  return supports(target, format) ? format : wgpu::TextureFormat::Undefined;
}

uint32_t scissor_coord(double value, uint32_t maximum) {
  return std::isfinite(value) ? static_cast<uint32_t>(std::clamp(value, 0.0, static_cast<double>(maximum))) : 0;
}

void run_bound(const std::function<void()>& work) {
  render_worker::run([&] {
    std::lock_guard lock{g_bindMutex};
    work();
  });
}

// Drops the target's surface and waits until Dawn no longer references the native window.
void release_surface(present::TargetState& target, const char* reason) {
  window::SurfaceLock activityLock{target.sdlManaged};
  std::lock_guard lock{target.mutex};
  if (!target.surface) {
    return;
  }

  ++target.generation;
  target.status = PresentTargetStatus::Lost;
  const bool configured = target.appliedRevision != 0;
  if (configured) {
    target.surface.Unconfigure();
  }
  target.surface = {};
  target.identity = nullptr;
  target.appliedRevision = 0;
  target.dirty = true;

  if (configured && webgpu::g_backendType == wgpu::BackendType::Vulkan && webgpu::g_queue) {
    webgpu::g_queue.Submit(0, nullptr);
    target.lastSubmission = webgpu::g_queue.OnSubmittedWorkDone(wgpu::CallbackMode::AllowSpontaneous,
                                                                [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {});
  }
  if (target.lastSubmission.id && webgpu::g_instance) {
    while (webgpu::g_instance.WaitAny(target.lastSubmission, 100'000'000) == wgpu::WaitStatus::TimedOut) {}
  }
  target.lastSubmission = {};
  // Tick Dawn after releasing the wrapper to retire native bindings
  if (webgpu::g_instance) {
    webgpu::g_instance.ProcessEvents();
  }
  Log.info("{}: released surface ({})", target.label, reason);
}

bool bind_sdl_surface(present::TargetState& target) {
  window::SurfaceLock activityLock{true};
  if (!window::is_presentable()) {
    return false;
  }

  auto surface = webgpu::create_surface(webgpu::g_instance, {.type = AURORA_SURFACE_SDL_MANAGED}, target.label.c_str());
  wgpu::SurfaceCapabilities caps;
  if (!surface || surface.GetCapabilities(webgpu::g_adapter, &caps) != wgpu::Status::Success ||
      (caps.usages & target.usage) != target.usage ||
      std::find(caps.formats, caps.formats + caps.formatCount, color_format()) == caps.formats + caps.formatCount) {
    Log.warn("{}: failed to bind new surface", target.label);
    return false;
  }

  std::lock_guard lock{target.mutex};
  target.identity = surface.Get();
  target.surface = std::move(surface);
  target.appliedRevision = 0;
  target.dirty = true;
  ++target.generation;
  target.status = PresentTargetStatus::Pending;
  return true;
}

} // namespace

PresentTargetId create_present_target(PresentTargetDesc&& desc) {
  if (!desc.surface || !webgpu::g_adapter || !webgpu::g_device) {
    return InvalidPresentTarget;
  }

  wgpu::SurfaceCapabilities caps;
  if (desc.surface.GetCapabilities(webgpu::g_adapter, &caps) != wgpu::Status::Success || !caps.formatCount ||
      !caps.presentModeCount || !caps.alphaModeCount || (caps.usages & desc.usage) != desc.usage ||
      (desc.usage & wgpu::TextureUsage::RenderAttachment) == wgpu::TextureUsage::None) {
    Log.warn("create_present_target: surface is incompatible with the active adapter");
    return InvalidPresentTarget;
  }

  auto target = std::make_shared<present::TargetState>();
  target->label = desc.label ? desc.label : "Present target";
  target->formats.assign(caps.formats, caps.formats + caps.formatCount);
  target->presentModes.assign(caps.presentModes, caps.presentModes + caps.presentModeCount);
  const std::array preferredFormats{
      desc.preferredFormat, color_format(), wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureFormat::BGRA8Unorm,
      caps.formats[0],
  };
  for (const auto format : preferredFormats) {
    if (format != wgpu::TextureFormat::Undefined && supports(*target, format)) {
      target->format = format;
      break;
    }
  }

  target->alphaMode = caps.alphaModes[0];
  for (size_t i = 0; i < caps.alphaModeCount; ++i) {
    if (caps.alphaModes[i] == desc.preferredAlphaMode) {
      target->alphaMode = desc.preferredAlphaMode;
    }
  }
  target->size = target_size(desc.width, desc.height, desc.scale);
  target->usage = desc.usage;
  target->vsync = desc.vsync;

  std::lock_guard lock{g_targetsMutex};
  for (const auto& [id, existing] : g_targets) {
    if (!existing->retired.load(std::memory_order_acquire) && existing->identity == desc.surface.Get()) {
      Log.warn("create_present_target: surface is already registered");
      return InvalidPresentTarget;
    }
  }

  target->identity = desc.surface.Get();
  target->surface = std::move(desc.surface);
  const auto id = g_nextId++;
  g_targets.emplace(id, std::move(target));
  return id;
}

void destroy_present_target(PresentTargetId id) noexcept {
  std::shared_ptr<present::TargetState> target;
  {
    std::lock_guard lock{g_targetsMutex};
    const auto it = g_targets.find(id);
    if (it == g_targets.end()) {
      return;
    }
    target = it->second;
    target->retired.store(true, std::memory_order_release);
    auto expected = id;
    g_xfbTarget.compare_exchange_strong(expected, InvalidPresentTarget);
  }

  run_bound([&] { release_surface(*target, "destroyed"); });

  std::lock_guard registryLock{g_targetsMutex};
  const auto it = g_targets.find(id);
  if (it != g_targets.end() && it->second == target) {
    g_targets.erase(it);
  }
}

PresentTargetStatus present_target_status(PresentTargetId id) noexcept {
  const auto target = find_target(id);
  if (!target) {
    return PresentTargetStatus::Lost;
  }

  return target->status.load(std::memory_order_acquire);
}

void resize_present_target(PresentTargetId id, uint32_t width, uint32_t height, float scale) noexcept {
  const auto target = find_target(id);
  if (!target) {
    return;
  }

  std::lock_guard lock{target->configMutex};
  const auto size = target_size(width, height, scale);
  if (target->size.width == size.width && target->size.height == size.height &&
      target->size.native_fb_width == size.native_fb_width && target->size.native_fb_height == size.native_fb_height &&
      target->size.scale == size.scale) {
    return;
  }

  target->size = size;
  ++target->revision;
}

bool set_xfb_target(PresentTargetId id) noexcept {
  std::lock_guard registryLock{g_targetsMutex};
  if (id != InvalidPresentTarget) {
    const auto it = g_targets.find(id);
    if (it == g_targets.end()) {
      return false;
    }
    if (it->second->retired.load(std::memory_order_acquire) || !supports(*it->second, color_format())) {
      Log.warn("set_xfb_target: surface does not support the fixed EFB format");
      return false;
    }
  }

  g_xfbTarget.store(id, std::memory_order_release);
  return true;
}

PresentTargetId xfb_target() noexcept { return g_xfbTarget.load(std::memory_order_acquire); }

namespace present {

bool is_sdl_xfb() noexcept {
  const auto target = find_target(xfb_target());
  return target && !target->retired.load(std::memory_order_acquire) &&
         target->sdlManaged.load(std::memory_order_acquire);
}

TargetSnapshot snapshot(PresentTargetId id, bool primary) {
  const auto target = find_target(id);
  if (!target) {
    return {};
  }

  std::lock_guard lock{target->configMutex};
  if (target->retired.load(std::memory_order_acquire)) {
    return {};
  }

  const auto mode = webgpu::select_present_mode(target->presentModes, target->vsync);
  return {
      .state = target,
      .id = id,
      .generation = target->generation.load(std::memory_order_acquire),
      .revision = target->revision,
      .size = target->size,
      .format = primary ? (hdr_target_format(*target) != wgpu::TextureFormat::Undefined ? hdr_target_format(*target)
                                                                                       : color_format())
                        : target->format,
      .presentMode = mode,
      .alphaMode = target->alphaMode,
      .usage = target->usage,
      .sdlManaged = target->sdlManaged.load(std::memory_order_acquire),
  };
}

void submit(const Request& request) {
  const auto& snapshot = request.target;
  if (!snapshot.state || !request.source.view) {
    return;
  }

  window::SurfaceLock activityLock{snapshot.sdlManaged};
  auto& target = *snapshot.state;
  std::lock_guard lock{target.mutex};
  if (target.retired.load(std::memory_order_acquire) ||
      snapshot.generation != target.generation.load(std::memory_order_acquire) || !target.surface) {
    return;
  }

  const auto width = snapshot.size.native_fb_width;
  const auto height = snapshot.size.native_fb_height;
  if (!width || !height || (snapshot.sdlManaged && !window::is_presentable())) {
    target.status = PresentTargetStatus::TransientUnavailable;
    return;
  }

  AURORA_ASSERT(render_worker::is_worker_thread(), "Surface configuration must run on the render worker");
  if (target.dirty || target.appliedRevision != snapshot.revision || target.applied.format != snapshot.format ||
      target.applied.presentMode != snapshot.presentMode) {
    const bool modeChanged =
        target.applied.presentMode != snapshot.presentMode || target.applied.format != snapshot.format;
    if (modeChanged) {
      Log.info("{}: presenting with {}, surface format {}, {}x{}", target.label, present_mode_name(snapshot.presentMode),
               static_cast<uint32_t>(snapshot.format), width, height);
    }
    if (request.primary) {
      g_presentMode.store(static_cast<uint32_t>(snapshot.presentMode), std::memory_order_relaxed);
    }
    target.applied = {
        .device = webgpu::g_device,
        .format = snapshot.format,
        .usage = snapshot.usage,
        .width = width,
        .height = height,
        .alphaMode = snapshot.alphaMode,
        .presentMode = snapshot.presentMode,
    };
    target.surface.Configure(&target.applied);
    target.appliedRevision = snapshot.revision;
    target.dirty = false;
  }

  wgpu::SurfaceTexture surfaceTexture;
  {
    ZoneScopedN("Acquire texture");
    const auto t0 = std::chrono::steady_clock::now();
    target.surface.GetCurrentTexture(&surfaceTexture);
    if (request.primary) {
      g_acquireNs.fetch_add(elapsed_ns(t0), std::memory_order_relaxed);
    }
  }

  switch (surfaceTexture.status) {
  case wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal:
    target.dirty = true;
    [[fallthrough]];
  case wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal:
    break;
  case wgpu::SurfaceGetCurrentTextureStatus::Timeout:
  case wgpu::SurfaceGetCurrentTextureStatus::Outdated:
    target.status = PresentTargetStatus::TransientUnavailable;
    target.dirty = true;
    return;
  case wgpu::SurfaceGetCurrentTextureStatus::Lost:
    target.status = PresentTargetStatus::Lost;
    target.dirty = true;
    return;
  default:
    target.status = PresentTargetStatus::Error;
    return;
  }
  if (!surfaceTexture.texture) {
    target.status = PresentTargetStatus::TransientUnavailable;
    return;
  }

  auto view = surfaceTexture.texture.CreateView();
  const auto encoderLabel = target.label + " encoder";
  const wgpu::CommandEncoderDescriptor encoderDesc{
      .label = encoderLabel.c_str(),
  };
  auto encoder = webgpu::g_device.CreateCommandEncoder(&encoderDesc);
  const bool hdr = request.primary && !request.rmlBindGroup &&
                   (snapshot.format == wgpu::TextureFormat::RGBA16Float || snapshot.format == wgpu::TextureFormat::RGB10A2Unorm);
  if (request.primary) {
    webgpu::g_hdr.active.store(hdr, std::memory_order_release);
  }
  if (hdr) {
    hdr_present(encoder, view, request, width, height, snapshot.format == wgpu::TextureFormat::RGB10A2Unorm);
  } else {
  const wgpu::RenderPassColorAttachment attachment{
      .view = view,
      .loadOp = wgpu::LoadOp::Clear,
      .storeOp = wgpu::StoreOp::Store,
  };
  const wgpu::RenderPassDescriptor passDesc{
      .label = "EFB copy render pass",
      .colorAttachmentCount = 1,
      .colorAttachments = &attachment,
      .timestampWrites = webgpu::gpu_prof::pass_writes("Present blit"),
  };
  auto pass = encoder.BeginRenderPass(&passDesc);
  const auto& viewport = request.viewport;
  pass.SetViewport(viewport.left, viewport.top, viewport.width, viewport.height, 0.f, 1.f);
  const auto x = scissor_coord(std::floor(viewport.left), width);
  const auto y = scissor_coord(std::floor(viewport.top), height);
  pass.SetScissorRect(x, y, scissor_coord(std::ceil(viewport.left + viewport.width), width) - x,
                      scissor_coord(std::ceil(viewport.top + viewport.height), height) - y);

  pass.SetPipeline(webgpu::copy_pipeline(snapshot.format));
  pass.SetBindGroup(0, request.rmlBindGroup && !request.rmlOverlay ? request.rmlBindGroup
                                                                   : webgpu::create_copy_bind_group(request.source));
  pass.Draw(3);
  if (request.rmlBindGroup && request.rmlOverlay) {
    pass.SetPipeline(webgpu::copy_pipeline(snapshot.format, true));
    pass.SetBindGroup(0, request.rmlBindGroup);
    pass.Draw(3);
  }
  pass.End();

  if (request.primary && request.imguiDrawData) {
    const wgpu::RenderPassColorAttachment imguiAttachment{
        .view = view,
        .loadOp = wgpu::LoadOp::Load,
        .storeOp = wgpu::StoreOp::Store,
    };
    const wgpu::RenderPassDescriptor imguiPassDesc{
        .label = "ImGui render pass",
        .colorAttachmentCount = 1,
        .colorAttachments = &imguiAttachment,
        .timestampWrites = webgpu::gpu_prof::pass_writes("ImGui"),
    };
    const auto imguiPass = encoder.BeginRenderPass(&imguiPassDesc);
    imguiPass.SetViewport(0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f);
    imguiPass.SetScissorRect(0, 0, width, height);
    imgui::render(imguiPass, request.imguiDrawData);
    imguiPass.End();
  }
  } // (SDR)

  const auto bufferLabel = target.label + " command buffer";
  const wgpu::CommandBufferDescriptor bufferDesc{
      .label = bufferLabel.c_str(),
  };
  const auto buffer = encoder.Finish(&bufferDesc);
  {
    ZoneScopedN("Queue Submit");
    webgpu::g_queue.Submit(1, &buffer);
  }
  wgpu::ConvertibleStatus status = wgpu::Status::Error;
  {
    ZoneScopedN("Present");
    const auto t0 = std::chrono::steady_clock::now();
    status = target.surface.Present();
    if (request.primary) {
      g_presentNs.fetch_add(elapsed_ns(t0), std::memory_order_relaxed);
      g_presents.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (status) {
    target.status = PresentTargetStatus::Ready;
    if (request.primary) {
      after_present();
    }
  } else {
    target.status = PresentTargetStatus::Lost;
    target.dirty = true;
  }

  target.lastSubmission = webgpu::g_queue.OnSubmittedWorkDone(wgpu::CallbackMode::AllowSpontaneous,
                                                              [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {});
}

void shutdown() {
  while (true) {
    PresentTargetId id;
    {
      std::lock_guard lock{g_targetsMutex};
      if (g_targets.empty()) {
        break;
      }
      id = g_targets.begin()->first;
    }
    destroy_present_target(id);
  }
}

void release_sdl_surfaces(const char* reason) {
  std::vector<std::shared_ptr<TargetState>> targets;
  {
    std::lock_guard lock{g_targetsMutex};
    for (const auto& target : g_targets | std::views::values) {
      if (target->sdlManaged.load(std::memory_order_acquire)) {
        targets.push_back(target);
      }
    }
  }
  if (targets.empty()) {
    return;
  }

  run_bound([&] {
    for (const auto& target : targets) {
      release_surface(*target, reason);
    }
  });
}

void set_vsync(bool enabled) noexcept {
  const auto target = find_target(xfb_target());
  if (!target) {
    return;
  }

  std::lock_guard lock{target->configMutex};
  if (target->vsync != enabled) {
    target->vsync = enabled;
    ++target->revision;
  }
}

void resize_sdl_target(PresentTargetId id, uint32_t width, uint32_t height, uint32_t nativeWidth, uint32_t nativeHeight,
                       float scale) noexcept {
  const auto target = find_target(id);
  if (!target) {
    return;
  }

  std::lock_guard lock{target->configMutex};
  scale = std::isfinite(scale) && scale > 0.f ? scale : 1.f;
  if (target->size.width == width && target->size.height == height && target->size.native_fb_width == nativeWidth &&
      target->size.native_fb_height == nativeHeight && target->size.scale == scale) {
    return;
  }

  target->size = {
      .width = width,
      .height = height,
      .native_fb_width = nativeWidth,
      .native_fb_height = nativeHeight,
      .scale = scale,
  };
  ++target->revision;
}

bool bind_xfb_surface(wgpu::Surface&& surface, const AuroraSurfaceDesc& desc) {
  const auto previous = xfb_target();
  PresentTargetId next = InvalidPresentTarget;
  if (desc.type != AURORA_SURFACE_HEADLESS) {
    if (!surface || (desc.type != AURORA_SURFACE_SDL_MANAGED && (!desc.width || !desc.height))) {
      return false;
    }

    const auto size = desc.type == AURORA_SURFACE_SDL_MANAGED ? window::refresh_window_size()
                                                              : target_size(desc.width, desc.height, desc.scale);
    next = create_present_target({
        .label = "Primary XFB",
        .surface = std::move(surface),
        .width = size.native_fb_width,
        .height = size.native_fb_height,
        .scale = size.scale,
        .preferredFormat = color_format(),
        .vsync = webgpu::vsync_enabled(),
    });
    if (next == InvalidPresentTarget) {
      return false;
    }
    const auto replacement = find_target(next);
    if (!replacement || !supports(*replacement, color_format())) {
      destroy_present_target(next);
      return false;
    }
    if (desc.type == AURORA_SURFACE_SDL_MANAGED) {
      {
        std::lock_guard lock{replacement->configMutex};
        replacement->sdlManaged = true;
      }
      resize_sdl_target(next, size.width, size.height, size.native_fb_width, size.native_fb_height, size.scale);
    }
  }

  destroy_present_target(previous);
  if (!set_xfb_target(next)) {
    return false;
  }
  if (desc.type != AURORA_SURFACE_SDL_MANAGED) {
    efb::set_display_size(desc.width, desc.height, desc.scale);
  }
  return true;
}

bool replace_xfb_surface(const AuroraSurfaceDesc& desc) {
  wgpu::Surface surface;
  if (desc.type != AURORA_SURFACE_HEADLESS) {
    if (desc.type != AURORA_SURFACE_SDL_MANAGED && (!desc.width || !desc.height)) {
      return false;
    }
    window::SurfaceLock activityLock{desc.type == AURORA_SURFACE_SDL_MANAGED};
    surface = webgpu::create_surface(webgpu::g_instance, desc, "Primary XFB");
  }
  return bind_xfb_surface(std::move(surface), desc);
}

bool ensure_sdl_target() {
  const auto id = xfb_target();
  const auto target = find_target(id);
  if (!target) {
    return false;
  }
  const auto status = target->status.load(std::memory_order_acquire);
  if (status != PresentTargetStatus::Lost && status != PresentTargetStatus::Error) {
    return true;
  }

  const auto size = window::refresh_window_size();
  bool bound = false;
  run_bound([&] {
    release_surface(*target, "rebinding");
    bound = bind_sdl_surface(*target);
  });
  if (!bound) {
    return false;
  }
  resize_sdl_target(id, size.width, size.height, size.native_fb_width, size.native_fb_height, size.scale);
  Log.info("{}: bound new surface ({}x{})", target->label, size.native_fb_width, size.native_fb_height);
  return true;
}

} // namespace present
} // namespace aurora::gfx

void aurora_get_present_timing(uint64_t* presents, uint64_t* acquireNs, uint64_t* presentNs) {
  if (presents) {
    *presents = aurora::gfx::g_presents.load(std::memory_order_relaxed);
  }
  if (acquireNs) {
    *acquireNs = aurora::gfx::g_acquireNs.load(std::memory_order_relaxed);
  }
  if (presentNs) {
    *presentNs = aurora::gfx::g_presentNs.load(std::memory_order_relaxed);
  }
}

uint32_t aurora_get_present_mode() { return aurora::gfx::g_presentMode.load(std::memory_order_relaxed); }
