// A renderer that draws nothing, for the first PS Vita build (Phase 1 of the Vita port).
//
// It stands in for Kazarov's Vulkan renderer (gfx/*.cpp, which needs Vulkan 1.3) so the game can be
// compiled, linked and run on the Vita before any real graphics backend exists: every call of
// gfx/gfx.hpp is answered, handles are handed out and remembered so lookups succeed, and nothing is
// drawn. With it the game boots, loads its data and runs its logic, which is what Phase 1 measures
// (memory and CPU time). Phase 2 replaces this file with a vitaGL backend.

#include "gfx/displaylist.hpp"
#include "gfx/gfx.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>

namespace gfx {

namespace {

struct NullTexture {
    TextureInfo info;
};

struct NullState {
    RendererConfig                             config;
    bool                                       initialised = false;
    bool                                       in_frame = false;
    bool                                       recording = false;
    TextureHandle                              target = kMainTarget;
    TextureHandle                              next_texture = 3; // 0 null, 1 main target, 2 previous frame
    MeshHandle                                 next_mesh = 1;
    std::unordered_map<TextureHandle, NullTexture> textures;
    std::map<std::string, TextureHandle, std::less<>> named;
    FrameLayout                                layout;
    UiAnchor                                   anchor;
    float                                      render_scale = 1.0f;
    InterpKey                                  interp_key = 0;
    bool                                       no_interpolation = false;
    Interp2D                                   interp_2d;
    uint32_t                                   window_width = 960;
    uint32_t                                   window_height = 544;
};

NullState &S() {
    static NullState state;
    return state;
}

constexpr std::array<float, 16> kIdentity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

TextureHandle AddTexture(const TextureInfo &info) {
    TextureHandle handle = S().next_texture++;
    S().textures[handle] = {info};
    return handle;
}

TextureInfo TargetInfo(uint32_t w, uint32_t h, bool alpha, bool shares_depth, bool frame) {
    float    scale = S().render_scale;
    uint32_t pw = static_cast<uint32_t>(std::lround(w * scale));
    uint32_t ph = static_cast<uint32_t>(std::lround(h * scale));
    return {w, h, pw, ph, TextureFormat::Rgba8, 1, alpha, true, shares_depth, frame};
}

} // namespace

// --- Lifecycle -------------------------------------------------------------------------------------

std::optional<RenderThreadMode> ParseRenderThreadMode(std::string_view text) {
    std::string lower(text);
    std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower == "off") {
        return RenderThreadMode::Off;
    }
    if (lower == "lockstep") {
        return RenderThreadMode::Lockstep;
    }
    if (lower == "async") {
        return RenderThreadMode::Async;
    }
    return std::nullopt;
}

void RendererInit(SDL_Window *, const RendererConfig &config) {
    S().config = config;
    S().layout = config.layout;
    S().render_scale = config.render_scale > 0.0f ? config.render_scale
                                                  : std::max(1.0f, std::round(S().window_height / config.logical_height));
    S().initialised = true;
}

RendererFeatures ActiveRendererFeatures() { return {0, true, true, true, true, false, false}; }
bool             HeadlessSurfaceAvailable() { return false; }
void             RendererShutdown() { S().initialised = false; }
RenderThreadMode ActiveRenderThreadMode() { return RenderThreadMode::Off; }
bool             OnRenderThread() { return true; }

RenderLease::RenderLease() = default;
RenderLease::~RenderLease() = default;

void SetRenderIdleHook(RenderIdleHook, void *) {}
void WakeRenderThread() {}
void RendererResize() {}
void RendererSuspend() {}
void RendererResume() {}
void SetPresentMode(PresentMode) {}

void         SetFrameTimingEnabled(bool) {}
bool         FrameTimingEnabled() { return false; }
FrameTimings TakeFrameTimings() { return {}; }

void SetAnisotropy(int) {}

bool BeginFrame() {
    S().in_frame = true;
    S().target = kMainTarget;
    return true;
}

void EndFrame() { S().in_frame = false; }
bool InFrame() { return S().in_frame; }

uint32_t ValidationMessageCount() { return 0; }
uint32_t PipelineCount() { return 0; }
double   PipelineCompileSeconds() { return 0.0; }
float    RenderScale() { return S().render_scale; }
void     SetRenderScale(float scale) { S().render_scale = scale > 0.0f ? scale : 1.0f; }

void        SetFrameLayout(const FrameLayout &layout) { S().layout = layout; }
FrameLayout CurrentFrameLayout() { return S().layout; }

// --- Textures --------------------------------------------------------------------------------------

TextureHandle CreateTexture(const TextureDesc &desc) {
    uint32_t lw = desc.logical_width ? desc.logical_width : desc.width;
    uint32_t lh = desc.logical_height ? desc.logical_height : desc.height;
    return AddTexture({lw, lh, desc.width, desc.height, desc.format, desc.mip_levels, desc.has_alpha, false, false,
                       false});
}

TextureHandle CreatePalette() { return AddTexture({256, 1, 256, 1, TextureFormat::Rgba8, 1, true, false, false, false}); }

TextureHandle CreateRenderTarget(uint32_t logical_width, uint32_t logical_height, bool has_alpha,
                                 bool share_main_depth, bool frame_target) {
    return AddTexture(TargetInfo(logical_width, logical_height, has_alpha, share_main_depth, frame_target));
}

TextureHandle NamedRenderTarget(std::string_view name, uint32_t logical_width, uint32_t logical_height,
                                bool has_alpha, bool share_main_depth, bool frame_target) {
    if (auto found = S().named.find(name); found != S().named.end()) {
        return found->second;
    }
    TextureHandle handle = CreateRenderTarget(logical_width, logical_height, has_alpha, share_main_depth, frame_target);
    S().named.emplace(std::string(name), handle);
    return handle;
}

TextureHandle FindNamedRenderTarget(std::string_view name) {
    auto found = S().named.find(name);
    return found == S().named.end() ? kNullTexture : found->second;
}

void DestroyTexture(TextureHandle texture) {
    S().textures.erase(texture);
    std::erase_if(S().named, [&](const auto &entry) { return entry.second == texture; });
}

bool UpdateTexture(TextureHandle texture, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *, uint32_t) {
    return S().textures.contains(texture);
}

bool UpdateTextureNow(TextureHandle texture, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *,
                      uint32_t) {
    return S().textures.contains(texture);
}

bool UpdatePalette(TextureHandle palette, const uint32_t *, uint32_t, uint32_t) {
    return S().textures.contains(palette);
}

std::optional<TextureInfo> GetTextureInfo(TextureHandle texture) {
    if (texture == kMainTarget || texture == kPreviousFrame) {
        TextureInfo info = TargetInfo(static_cast<uint32_t>(S().config.logical_width),
                                      static_cast<uint32_t>(S().config.logical_height), true, false, true);
        info.pixel_width = S().window_width;
        info.pixel_height = S().window_height;
        return info;
    }
    auto found = S().textures.find(texture);
    if (found == S().textures.end()) {
        return std::nullopt;
    }
    return found->second.info;
}

// Same as Kazarov's (resources.cpp): the PS2's alpha runs 0 to 128.
void ConvertPs2Alpha(uint32_t *rgba, size_t count) {
    auto *bytes = reinterpret_cast<uint8_t *>(rgba);
    for (size_t i = 0; i < count; i++) {
        uint8_t &alpha = bytes[i * 4 + 3];
        alpha = static_cast<uint8_t>(std::min(alpha * 2, 255));
    }
}

// --- Meshes ----------------------------------------------------------------------------------------

MeshHandle CreateMesh(std::span<const Vertex3D> vertices, std::span<const uint32_t> indices) {
    if (vertices.empty() || indices.empty()) {
        return kNullMesh;
    }
    return S().next_mesh++;
}

bool UpdateMeshVertices(MeshHandle mesh, uint32_t, std::span<const Vertex3D>) { return mesh != kNullMesh; }
void DestroyMesh(MeshHandle) {}

MeshTransform IdentityMeshTransform() {
    MeshTransform transform;
    for (float *m : {transform.projection, transform.view, transform.middle, transform.model, transform.local}) {
        std::memcpy(m, kIdentity.data(), sizeof(float) * 16);
    }
    return transform;
}

// The inverse of a matrix whose last row is 0 0 0 1 (column-major, as the game's matrices are).
bool InvertAffineTransform(const float m[16], float inverse[16]) {
    float a = m[0], b = m[4], c = m[8];
    float d = m[1], e = m[5], f = m[9];
    float g = m[2], h = m[6], i = m[10];
    float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (!std::isfinite(det) || std::fabs(det) < 1e-12f) {
        return false;
    }
    float r = 1.0f / det;
    float out[16] = {(e * i - f * h) * r, -(d * i - f * g) * r, (d * h - e * g) * r, 0,
                     -(b * i - c * h) * r, (a * i - c * g) * r, -(a * h - b * g) * r, 0,
                     (b * f - c * e) * r, -(a * f - c * d) * r, (a * e - b * d) * r, 0,
                     0, 0, 0, 1};
    float tx = m[12], ty = m[13], tz = m[14];
    out[12] = -(out[0] * tx + out[4] * ty + out[8] * tz);
    out[13] = -(out[1] * tx + out[5] * ty + out[9] * tz);
    out[14] = -(out[2] * tx + out[6] * ty + out[10] * tz);
    std::memcpy(inverse, out, sizeof(out));
    return true;
}

// --- Drawing (all no-ops) --------------------------------------------------------------------------

void Draw2D(Primitive, std::span<const Vertex2D>, const TextureBinding &, const DrawState &, const Presentation2D *) {}
bool DepthPlanesAvailable() { return false; }
void DrawDepthPlanes2D(const DepthPlanes2D &, std::span<const Vertex2D, 4>, const TextureBinding &, const DrawState &) {}
void DrawMesh(MeshHandle, uint32_t, uint32_t, const MeshConstants &, const TextureBinding &, const DrawState &,
              const MeshTransform *) {}
void DrawMeshImmediate(std::span<const Vertex3D>, std::span<const uint32_t>, const MeshConstants &,
                       const TextureBinding &, const DrawState &, const MeshTransform *) {}
void DrawMeshProg0(MeshHandle, uint32_t, uint32_t, const MeshConstants &, const Prog0Constants &,
                   const TextureBinding &, const DrawState &, const MeshTransform *, const Prog0Palette *) {}
void DrawMeshImmediateProg0(std::span<const Vertex3D>, std::span<const uint32_t>, const MeshConstants &,
                            const Prog0Constants &, const TextureBinding &, const DrawState &, const MeshTransform *,
                            const Prog0Palette *) {}

// --- Targets and spaces ----------------------------------------------------------------------------

float LogicalWidth() { return S().config.logical_width; }
float LogicalHeight() { return S().config.logical_height; }
LogicalRect LogicalFrame() { return {0.0f, 0.0f, S().config.logical_width, S().config.logical_height}; }
LogicalRect LogicalFrame(TextureHandle) { return LogicalFrame(); }

void          SetRenderTarget(TextureHandle target) { S().target = target; }
TextureHandle CurrentRenderTarget() { return S().target; }

LogicalMapping GetLogicalMapping(TextureHandle target) {
    if (target == kMainTarget || target == kPreviousFrame) {
        // The 4:3 logical frame letterboxed in the Vita's 960x544 screen.
        float scale = S().window_height / S().config.logical_height;
        float offset = (S().window_width - S().config.logical_width * scale) / 2.0f;
        return {scale, scale, offset, 0.0f, S().window_width, S().window_height};
    }
    auto info = GetTextureInfo(target);
    float scale = S().render_scale;
    return {scale, scale, 0.0f, 0.0f, info ? info->pixel_width : 0u, info ? info->pixel_height : 0u};
}

bool CanCopyMainDepth(TextureHandle) { return false; }
bool CopyMainDepthToTarget(const LogicalRect &) { return false; }
LogicalMapping GetUiMapping(TextureHandle target) { return GetLogicalMapping(target); }
void     SetUiAnchor(const UiAnchor &anchor) { S().anchor = anchor; }
UiAnchor CurrentUiAnchor() { return S().anchor; }
LogicalRect VisibleLogicalRect(TextureHandle) { return LogicalFrame(); }

void Clear(bool, const uint8_t[4], bool, float, const LogicalRect *, const LogicalRect *) {}
void ClearStencil(uint8_t, const LogicalRect *) {}
bool CopyTexture(TextureHandle, Rect, TextureHandle, int32_t, int32_t) { return true; }
bool BlitTexture(TextureHandle, Rect, TextureHandle, Rect, Filter) { return true; }
bool SnapshotFrame(TextureHandle) { return true; }
void ReadDepth(uint32_t, float, float, float, float) {}
std::optional<float> DepthResult(uint32_t) { return std::nullopt; }
bool ReadbackFrame(std::vector<uint8_t> &, uint32_t &, uint32_t &) { return false; }
bool ReadbackTexture(TextureHandle, std::vector<uint8_t> &, uint32_t &, uint32_t &) { return false; }
bool WritePng(const std::filesystem::path &, const uint8_t *, uint32_t, uint32_t) { return false; }

// --- Display lists and interpolation ---------------------------------------------------------------

// Nothing is recorded, so a list's containers keep the default memory resource.
DisplayList::DisplayList() = default;
DisplayList::~DisplayList() = default;

void SetInterpKey(InterpKey key, bool no_interpolation, float, bool) {
    S().interp_key = key;
    S().no_interpolation = no_interpolation;
}
InterpKey CurrentInterpKey() { return S().interp_key; }
bool      CurrentNoInterpolation() { return S().no_interpolation; }
void      SetInterp2D(Interp2D interpolation) { S().interp_2d = interpolation; }
Interp2D  CurrentInterp2D() { return S().interp_2d; }

void BeginRecording(RecordingKind) { S().recording = true; }

DisplayListRef EndRecording() {
    S().recording = false;
    return std::make_shared<const DisplayList>();
}

bool Recording() { return S().recording; }
void CutInterpolation() {}
void CutCameraInterpolation() {}
bool RenderList(const DisplayList &, float, const RenderOptions &) { return true; }
bool PresentCanonical() { return true; }
DisplayListStats ListStats(const DisplayList &) { return {}; }

} // namespace gfx
