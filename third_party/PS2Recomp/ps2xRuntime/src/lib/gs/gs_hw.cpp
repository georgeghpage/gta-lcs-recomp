// [gta-recomp] Hardware GS renderer (D3D11 through the RHI). See runtime/gs/gs_hw.h.
#include "runtime/ps2_pad.h" // [gta-recomp] the frame's input time
#include "runtime/ps2_present.h" // [gta-recomp] ps2NoteFramesTaken
#include "runtime/ps2_perf.h" // [gta-recomp]
#include "runtime/gs/gs_hw.h"
#include "runtime/gs/ps2_gs_memory.h" // [gta-recomp] RectBlocks (lazy uploads)
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_draw_source.h" // [gta-recomp] DrawSources
#include "gs_upload_layout.h" // [gta-recomp] cached cross-format bit offsets
#include "gs_native_batch.h" // [gta-recomp] native strip eligibility counters
#include "gs_texture_job.h" // [gta-recomp] first-use ownership

#include "runtime/ps2_control.h" // [gta-recomp] keys: physical or injected

#include "render/gs_shaders.h" // [gta-recomp] D3D11 (RHI) execution
#include "rhi/rhi.h"
#include "rhi/metal/host_trace.h" // [gta-recomp] displayed GS composition identity
#include "rhi/metal/thermal_policy.h" // [gta-recomp] defer optional HUD jobs
#include "runtime/ps2_hle_survey.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future> // [gta-recomp] Sharp HUD's helper
#include <thread>
#include <mutex>
#include <map>
#include <new>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cmath>  // [gta-recomp] libstdc++ (Linux) does not bring it in
#include "runtime/ps2_host_std.h"
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

namespace
{
    std::atomic<float> g_hudSqueeze{1.0f}; // [gta-recomp] gsHwSetHudSqueeze
    std::atomic<GSHwAnchorFn> g_hudClassifier{nullptr}; // [gta-recomp] gsHwSetHudClassifier
    std::atomic<bool> g_hudLayer{false};                // [gta-recomp] gsHwSetHudLayer
    std::atomic<GSHwGlyphFn> g_glyphClassifier{nullptr}; // [gta-recomp] gsHwSetGlyphClassifier
    std::atomic<GSHwTexGlyphFn> g_texGlyphClassifier{nullptr}; // [gta-recomp] gsHwSetTextureGlyphClassifier
    std::atomic<GSHwTextureTagFn> g_textureTagger{nullptr};    // [gta-recomp] gsHwSetTextureTagger
    // [gta-recomp] gsHwSetGlyphAtlas: the atlas the GS stage was handed last (that thread only) and its number
    struct GlyphAtlas
    {
        uint32_t w = 0, h = 0;
        std::shared_ptr<const std::vector<uint32_t>> pixels;
        uint64_t generation = 0;
    };
    GlyphAtlas g_glyphAtlas;
    std::atomic<uint64_t> g_glyphDraws{0};
    constexpr uint64_t kGlyphAtlasKey = 0xF1F1F1F100000000ull; // its texture key: no GS texture key has these high bits
    std::atomic<uint32_t> g_outputW{0}, g_outputH{0};   // [gta-recomp] gsHwSetOutputSize
    std::atomic<float> g_aspectWidening{1.0f};          // [gta-recomp] gsHwSetAspectWidening
    std::atomic<bool> g_reducedPostFx{false};           // [gta-recomp] gsHwSetReducedPostFx
    std::atomic<bool> g_trailsBlur{true};                // [gta-recomp] gsHwSetTrailsBlur
    std::atomic<int> g_hudUpscale{1};                    // [gta-recomp] gsHwSetHudUpscale
    std::atomic<bool> g_hudPackOn{false};                // [gta-recomp] gsHwSetHudPack
    std::atomic<bool> g_fill2d{false};                   // [gta-recomp] gsHwSetFill2d
    std::string g_hudPackDir;                            // (set before rendering starts)
    std::atomic<uint32_t> g_frameW{0}, g_frameH{0};     // [gta-recomp] gsHwSetFrameSize
    struct TargetRole                                   // [gta-recomp] gsHwSetTargetRole
    {
        uint32_t fbp = 0, fbw = 0;
        const char *name = "";
        bool windowScale = false;
    };
    TargetRole g_targetRoles[16];
    std::atomic<uint32_t> g_targetRoleCount{0};
    const TargetRole *targetRole(uint32_t fbp, uint32_t fbw)
    {
        const uint32_t n = g_targetRoleCount.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < n; ++i)
            if (g_targetRoles[i].fbp == fbp && (g_targetRoles[i].fbw == fbw || fbw == 0u))
                return &g_targetRoles[i];
        return nullptr;
    }
    struct TargetFilter                                 // [gta-recomp] gsHwSetTargetFilter
    {
        uint32_t fbp = 0, fbw = 0;
        std::atomic<int> mode{0};
    };
    TargetFilter g_targetFilters[4];
    std::atomic<uint32_t> g_targetFilterCount{0};
    std::mutex g_targetFilterMutex; // registration only (readers take the count)
    // the filter mode for draws into (fbp, fbw): 0 none, 1 always, 2 when the source is above 1x
    int targetFilter(uint32_t fbp, uint32_t fbw)
    {
        const uint32_t n = g_targetFilterCount.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < n; ++i)
            if (g_targetFilters[i].fbp == fbp && g_targetFilters[i].fbw == fbw)
                return g_targetFilters[i].mode.load(std::memory_order_relaxed);
        return 0;
    }
    // [gta-recomp] any role at fbp (whatever its width) wants the window's scale
    bool windowScaleAt(uint32_t fbp)
    {
        const uint32_t n = g_targetRoleCount.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < n; ++i)
            if (g_targetRoles[i].fbp == fbp && g_targetRoles[i].windowScale)
                return true;
        return false;
    }
}

namespace
{
    thread_local uint32_t t_uploadSourceAddress = 0, t_uploadSourceBytes = 0; // [gta-recomp] gsHwSetUploadSource
    std::unordered_map<uint32_t, uint64_t> g_rasterTextures;                // [gta-recomp] raster address -> texture key
}

void gsHwSetUploadSource(uint32_t address, uint32_t bytes)
{
    t_uploadSourceAddress = address;
    t_uploadSourceBytes = bytes;
}

void gsHwTakeUploadSource(uint32_t &address, uint32_t &bytes)
{
    address = t_uploadSourceAddress;
    bytes = t_uploadSourceBytes;
    t_uploadSourceAddress = t_uploadSourceBytes = 0u;
}

uint64_t gsHwTextureForRaster(uint32_t address)
{
    const auto it = g_rasterTextures.find(address);
    return it != g_rasterTextures.end() ? it->second : 0u;
}

void gsHwSetTargetRole(uint32_t fbp, uint32_t fbw, const char *name, bool windowScale)
{
    const uint32_t n = g_targetRoleCount.load(std::memory_order_relaxed);
    if (n >= 16u)
        return;
    g_targetRoles[n] = {fbp, fbw, name ? name : "", windowScale};
    g_targetRoleCount.store(n + 1u, std::memory_order_release);
}

void gsHwSetTargetFilter(uint32_t fbp, uint32_t fbw, int mode)
{
    std::lock_guard<std::mutex> lock(g_targetFilterMutex);
    const uint32_t n = g_targetFilterCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i)
        if (g_targetFilters[i].fbp == fbp && g_targetFilters[i].fbw == fbw)
        {
            g_targetFilters[i].mode.store(mode, std::memory_order_relaxed);
            return;
        }
    if (n >= 4u)
        return;
    g_targetFilters[n].fbp = fbp;
    g_targetFilters[n].fbw = fbw;
    g_targetFilters[n].mode.store(mode, std::memory_order_relaxed);
    g_targetFilterCount.store(n + 1u, std::memory_order_release);
}

void gsHwSetFrameSize(uint32_t width, uint32_t height)
{
    g_frameW.store(width, std::memory_order_relaxed);
    g_frameH.store(height, std::memory_order_relaxed);
}

void gsHwSetAspectWidening(float widening) { g_aspectWidening.store(widening, std::memory_order_relaxed); }
void gsHwSetReducedPostFx(bool on) { g_reducedPostFx.store(on, std::memory_order_relaxed); }
void gsHwSetTrailsBlur(bool on) { g_trailsBlur.store(on, std::memory_order_relaxed); }
void gsHwSetHudUpscale(int k) { g_hudUpscale.store(k == 2 || k == 4 ? k : 1, std::memory_order_relaxed); }
void gsHwSetHudPackDir(const char *dir) { g_hudPackDir = dir ? dir : ""; }
void gsHwPreloadHudPack(); // [gta-recomp] below, after hudpack::
void gsHwSetHudPack(bool on)
{
    g_hudPackOn.store(on, std::memory_order_relaxed);
    if (on)
        gsHwPreloadHudPack();
}
void gsHwSetFill2d(bool on) { g_fill2d.store(on, std::memory_order_relaxed); }

// [gta-recomp] gsHwShownInputNs (gs_hw.h)
static int64_t steadyNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(ps2x::hostNow().time_since_epoch()).count();
}
// [gta-recomp] gsHwFrameBuildNs: input snapshot -> frame ready for the window (game, render worker, GS stage), the 95th
// percentile of the last 64 frames - the frame lead's estimate (docs/PERFORMANCE.md 19). GS stage thread writes.
static std::atomic<int64_t> g_frameBuildNs{0};
static void noteFrameBuild(int64_t inputNs, int64_t readyNs)
{
    static int64_t recent[64] = {};
    static uint32_t count = 0;
    if (inputNs <= 0 || readyNs <= inputNs || readyNs - inputNs > 200000000ll)
        return;
    recent[count++ % 64u] = readyNs - inputNs;
    const uint32_t n = std::min<uint32_t>(count, 64u);
    int64_t sorted[64];
    std::copy(recent, recent + n, sorted);
    std::nth_element(sorted, sorted + n * 95 / 100, sorted + n);
    g_frameBuildNs.store(sorted[n * 95 / 100], std::memory_order_relaxed);
}
int64_t gsHwFrameBuildNs() { return g_frameBuildNs.load(std::memory_order_relaxed); }

// PS2X_RHI_STATS=1: where a shown frame's input delay goes before the GPU, every 5 s (the RHI reports the total)
static void noteDelayStages(int64_t inputNs, int64_t queuedNs, int64_t takenNs)
{
    static const bool on = std::getenv("PS2X_RHI_STATS") != nullptr;
    static double toQueue = 0.0, inQueue = 0.0;
    static uint64_t n = 0;
    static int64_t last = takenNs;
    if (!on || inputNs <= 0 || queuedNs < inputNs || takenNs < queuedNs)
        return;
    toQueue += (queuedNs - inputNs) / 1e6;
    inQueue += (takenNs - queuedNs) / 1e6;
    ++n;
    if (takenNs - last >= 5000000000ll)
    {
        std::fprintf(stderr, "[gs-hw] input delay by stage: input -> queued %.1f ms (game, render worker, GS stage), queued -> taken %.1f ms\n",
                     toQueue / n, inQueue / n);
        toQueue = inQueue = 0.0;
        n = 0;
        last = takenNs;
    }
}
static std::atomic<int64_t> g_shownInputNs{0};
int64_t gsHwShownInputNs() { return g_shownInputNs.load(std::memory_order_relaxed); }

// [gta-recomp] gsHwSetShowEveryFrame (gs_hw.h). PS2X_HW_QUEUE=<n> / PS2X_HW_BATCH_MAX=<n> (0: all) override either mode.
static std::atomic<bool> g_showEveryFrame{false};
void gsHwSetShowEveryFrame(bool on) { g_showEveryFrame.store(on, std::memory_order_relaxed); }
namespace
{
    size_t envCount(const char *name, size_t fallback)
    {
        const char *e = std::getenv(name);
        return e && *e ? std::strtoul(e, nullptr, 0) : fallback;
    }
    size_t frameQueueDepth()
    {
        static const size_t forced = envCount("PS2X_HW_QUEUE", 0u);
        return forced ? forced : (g_showEveryFrame.load(std::memory_order_relaxed) ? 1u : 3u);
    }
    size_t frameBatchMax() // 0: no limit
    {
        static const size_t forced = envCount("PS2X_HW_BATCH_MAX", ~size_t(0));
        return forced != ~size_t(0) ? forced : (g_showEveryFrame.load(std::memory_order_relaxed) ? 1u : 0u);
    }
}

void gsHwSetHudSqueeze(float factor) { g_hudSqueeze.store(factor, std::memory_order_relaxed); }
void gsHwSetHudClassifier(GSHwAnchorFn fn) { g_hudClassifier.store(fn, std::memory_order_relaxed); }
void gsHwSetHudLayer(bool on) { g_hudLayer.store(on, std::memory_order_relaxed); }
void gsHwSetGlyphClassifier(GSHwGlyphFn fn) { g_glyphClassifier.store(fn, std::memory_order_relaxed); }
void gsHwSetTextureGlyphClassifier(GSHwTexGlyphFn fn) { g_texGlyphClassifier.store(fn, std::memory_order_relaxed); }
void gsHwSetTextureTagger(GSHwTextureTagFn fn) { g_textureTagger.store(fn, std::memory_order_relaxed); }
void gsHwSetGlyphAtlas(uint32_t width, uint32_t height, std::shared_ptr<const std::vector<uint32_t>> pixels)
{
    g_glyphAtlas.w = width;
    g_glyphAtlas.h = height;
    g_glyphAtlas.pixels = std::move(pixels);
    ++g_glyphAtlas.generation;
}
uint64_t gsHwGlyphDraws() { return g_glyphDraws.load(std::memory_order_relaxed); }
void gsHwSetOutputSize(uint32_t width, uint32_t height)
{
    g_outputW.store(width, std::memory_order_relaxed);
    g_outputH.store(height, std::memory_order_relaxed);
}

GSHwOptions GSHwOptions::fromEnvironment()
{
    GSHwOptions o;
    if (const char *s = std::getenv("PS2X_HW_SCALE"))
    {
        // [gta-recomp] 0: the native frame (the picture's targets at the window's resolution, the rest at 1x)
        const int v = std::atoi(s);
        o.nativeFrame = v == 0 && s[0] == '0';
        o.scale = o.nativeFrame ? 1u : std::clamp<uint32_t>(static_cast<uint32_t>(v), 1u, 8u);
    }
    if (const char *s = std::getenv("PS2X_HW_MSAA")) // [gta-recomp] 2, 4, 8
    {
        const int v = std::atoi(s);
        o.msaa = v >= 8 ? 8u : v >= 4 ? 4u : v >= 2 ? 2u : 1u;
    }
    if (const char *s = std::getenv("PS2X_HW_ANISO")) // [gta-recomp] 2..16
        o.anisotropy = static_cast<uint32_t>(std::clamp(std::atoi(s), 0, 16));
    return o;
}

namespace
{
    // ------------------------------------------------------------------------------------------------------
    // Recorded data (game thread -> main thread)
    // ------------------------------------------------------------------------------------------------------
    struct HwVertex
    {
        float x, y, z;    // PS2 pixels in the target; depth 0..1
        float s, t, q;    // STQ, or U/V in texels with q = 1 (FST)
        uint8_t r, g, b, a;
        float fog;        // 0..1 (1 = no fog)
    };

    // Everything that selects GPU state for a draw. Compared bytewise to merge consecutive primitives.
    struct HwState
    {
        uint32_t fbp, fbw, fpsm, fbmsk;
        uint32_t zbp, zpsm;
        uint16_t scx0, scy0, scx1, scy1;
        uint8_t zte, ztst, zmsk, ate, atst, aref, afail, abe;
        uint8_t ba, bb, bc, bd, fix, tme, tfx, tcc;
        uint8_t fst, linear, wms, wmt, fge, fogR, fogG, fogB;
        uint8_t iip, mode, texIsRt, rtFull; // rtFull [gta-recomp]: 1 a render target read 1:1 (rtFullScale); 2 a
                                            // minifying copy into a filtered target (gsHwSetTargetFilter, markFiltered)
        uint8_t filterX4, filterY4;         // [gta-recomp] rtFull 2: one target pixel's footprint in source texels, x4
        uint16_t filterU, filterV;          // [gta-recomp] rtFull 2: the source's extent the copy reads (texels)
        uint16_t filterSpare;               // (no padding: HwState is compared bytewise)
        uint16_t tw, th, minu, maxu, minv, maxv;
        uint32_t rtFbp;
        uint16_t rtOx, rtOy;
        uint64_t texKey;
    };
    static_assert(std::is_trivially_copyable_v<HwState>);

    enum class CmdType : uint8_t
    {
        Draw,
        TexCreate,
        TexDelete,
        RtUpload,
        RtDrop,
        Clear,
        DepthFill,
        MeshCreate, // [gta-recomp] packet-level HLE (GSNativeDraw)
        MeshDelete,
        NativeDraw,
        HudDraw, // [gta-recomp] a DrawCmd for the native HUD layer (gsHwSetHudLayer)
    };

    struct Cmd
    {
        CmdType type;
        uint32_t index; // into the frame's typed array
    };

    struct DrawCmd
    {
        HwState s;
        uint32_t first, count;
        uint32_t source = 0u; // [gta-recomp] gsCurrentDrawSource() when recorded (DrawSources)
        // [gta-recomp] a HudDraw's widescreen squeeze, applied in the layer after its pixel snapping (appendHudDraw):
        // x' = pivot + (x - pivot) * squeeze in GS pixel-centre coordinates, the scissor alike (1 = none)
        float hudPivot = 0.0f, hudSqueeze = 1.0f;
    };

    // [gta-recomp] A texture made on a helper thread (a free-threaded device: D3D11, Vulkan; HwBackend::makeTextureEarly): its
    // pixels go there, the texture comes back; the main thread takes it when it executes the TexCreate.
    struct EarlyTexture
    {
        struct FrozenUpload
        {
            std::shared_ptr<const gsUploadLayout::Map> layout;
            std::vector<uint8_t> source;
            uint32_t palette[256];
        };

        uint32_t w = 0, h = 0;
        bool mipChain = false; // anisotropic filtering: buildMipChain there
        bool adaptive = false;
        std::unique_ptr<const FrozenUpload> upload;
        std::vector<uint32_t> pixels, mips;
        size_t bytes = 0;
        std::unique_ptr<rhi::Texture> made;
        gsTextureJob::Claim claim;

        void make(rhi::Device &dev);
    };

    struct TexCreate
    {
        uint64_t key;
        uint32_t w, h;
        std::vector<uint32_t> pixels;
        std::vector<uint32_t> mips; // [gta-recomp] anisotropic filtering: levels 1.. after each other (buildMipChain)
        std::shared_ptr<EarlyTexture> early; // [gta-recomp] being made on a helper thread (pixels moved there)
    };

    // [gta-recomp] The levels of a texture: level 0 (pixels) then its mips, as createTextureLevels takes them.
    uint32_t mipLevels(const std::vector<uint32_t> &pixels, const std::vector<uint32_t> &mips, uint32_t w, uint32_t h,
                       const void *(&levels)[16])
    {
        uint32_t count = 0;
        levels[count++] = pixels.data();
        size_t at = 0;
        for (uint32_t lw = w, lh = h; (lw > 1u || lh > 1u) && count < 16u;)
        {
            lw = std::max(1u, lw >> 1), lh = std::max(1u, lh >> 1);
            levels[count++] = mips.data() + at;
            at += size_t(lw) * lh;
        }
        return count;
    }

    // [gta-recomp] The mip chain of a w x h RGBA8 texture, levels 1.. down to 1x1 one after the other: each texel the
    // rounded mean of the 2x2 texels above it (edge texels repeated where a level is 1 wide or high) - what
    // GenerateMips / linear blits made on the GPU before, built on the GS stage instead (PERFORMANCE.md 21: a burst of new
    // textures was a burst of render-target textures and mip passes on the main thread).
    void buildMipChain(const std::vector<uint32_t> &base, uint32_t w, uint32_t h, std::vector<uint32_t> &out)
    {
        out.clear();
        size_t total = 0;
        for (uint32_t lw = w, lh = h; lw > 1u || lh > 1u;)
        {
            lw = std::max(1u, lw >> 1), lh = std::max(1u, lh >> 1);
            total += size_t(lw) * lh;
        }
        out.resize(total);
        const uint32_t *src = base.data();
        uint32_t *dst = out.data();
        for (uint32_t sw = w, sh = h; sw > 1u || sh > 1u;)
        {
            const uint32_t dw = std::max(1u, sw >> 1), dh = std::max(1u, sh >> 1);
            for (uint32_t y = 0; y < dh; ++y)
            {
                const uint32_t *r0 = src + size_t(std::min(2u * y, sh - 1u)) * sw;
                const uint32_t *r1 = src + size_t(std::min(2u * y + 1u, sh - 1u)) * sw;
                for (uint32_t x = 0; x < dw; ++x)
                {
                    const uint32_t x0 = std::min(2u * x, sw - 1u), x1 = std::min(2u * x + 1u, sw - 1u);
                    const uint32_t a = r0[x0], b = r0[x1], c = r1[x0], d = r1[x1];
                    // two channels at a time in 16-bit lanes: (a + b + c + d + 2) >> 2 per channel
                    const uint32_t lo = ((a & 0x00FF00FFu) + (b & 0x00FF00FFu) + (c & 0x00FF00FFu) + (d & 0x00FF00FFu) + 0x00020002u) >> 2;
                    const uint32_t hi = (((a >> 8) & 0x00FF00FFu) + ((b >> 8) & 0x00FF00FFu) + ((c >> 8) & 0x00FF00FFu) +
                                         ((d >> 8) & 0x00FF00FFu) + 0x00020002u) >> 2;
                    dst[size_t(y) * dw + x] = (lo & 0x00FF00FFu) | ((hi & 0x00FF00FFu) << 8);
                }
            }
            src = dst;
            dst += size_t(dw) * dh;
            sw = dw, sh = dh;
        }
    }

    void EarlyTexture::make(rhi::Device &dev)
    {
        if (upload && pixels.empty())
            upload->layout->unpack(upload->source, pixels, upload->palette);
        rhi::TextureDesc d{w, h, rhi::Format::RGBA8, rhi::UsageSampled, "gs texture"};
        if (mipChain)
        {
            buildMipChain(pixels, w, h, mips);
            const void *levels[16];
            made = dev.createTextureLevels(d, levels, mipLevels(pixels, mips, w, h, levels));
        }
        else
            made = dev.createTexture(d, pixels.data(), w * 4u);
        bytes = (pixels.size() + mips.size()) * 4u;
        if (made || !adaptive)
        {
            std::vector<uint32_t>().swap(pixels);
            std::vector<uint32_t>().swap(mips);
            upload.reset();
        }
    }

    struct RtUpload
    {
        uint32_t fbp, fbw, x, y, w, h;
        std::vector<uint32_t> pixels;
    };

    struct ClearCmd
    {
        HwState s; // target + scissor
        uint32_t rgba;
    };

    // [gta-recomp] A flat colour draw into the memory of a depth buffer, as a depth clear of the rows it covers.
    struct DepthFillCmd
    {
        uint32_t zbp, width, y0, y1; // depth-buffer pixels
        float value;                 // 0..1, same scale as HwVertex::z
    };

    // [gta-recomp] static vertex data of a native draw, kept on the GPU by content
    struct MeshCreate
    {
        uint64_t key = 0;
        uint32_t stride = 0, count = 0;
        std::vector<uint8_t> bytes;
    };

    struct NativeDrawCmd
    {
        HwState s;
        uint64_t meshKey = 0;
        uint32_t kind = 0, drawCount = 0;
        bool transient = false;
        uint32_t transientOffset = 0; // bytes into the frame's nativeBytes
        float constants[128] = {};    // the kind's 124 + (XYOFFSET x, y in pixels, Z scale, 0)
    };

    struct Frame
    {
        std::vector<Cmd> cmds;
        std::vector<HwVertex> vertices;
        std::vector<DrawCmd> draws;
        std::vector<TexCreate> textures;
        std::vector<uint64_t> texDeletes;
        std::vector<RtUpload> rtUploads;
        std::vector<uint32_t> rtDrops;
        std::vector<ClearCmd> clears;
        std::vector<DepthFillCmd> depthFills;
        std::vector<MeshCreate> meshes;
        std::vector<uint64_t> meshDeletes;
        std::vector<NativeDrawCmd> nativeDraws;
        std::vector<uint8_t> nativeBytes; // transient native vertices
        uint64_t nativeVertices = 0;
        bool had3d = false; // [gta-recomp] any depth-tested or native draw (widescreen presentation)
        int64_t inputNs = 0; // [gta-recomp] the input snapshot the game read for this frame (gsHwShownInputNs)
        int64_t queuedNs = 0, takenNs = 0; // [gta-recomp] put in / taken from the queue (PS2X_RHI_STATS: input delay by stage)
        int64_t builtNs = 0; // [gta-recomp] the game finished recording it (before any queue wait): the motion blur's clock
        int8_t wide3d = -1; // [gta-recomp] recorded for a wide picture (frameWide): draws squeezed into the buffer; -1: not asked
        int8_t shown = -1;  // [gta-recomp] its shape, decided when executed (decideShape): 1 wide, 0 4:3
        bool menu = false;  // [gta-recomp] has primitives the classifier names as the game's menu (GSHwAnchorMenu)
        bool cover = false; // [gta-recomp] gsHwSetFill2d: a full-screen picture was enlarged to cover the frame and
                            // no other textured 2D drawn since (a loading screen, not a menu over its backdrop)
        uint64_t privRegs[15]{};
        // Display from CPU VRAM when no render target holds the displayed buffer.
        std::vector<uint32_t> cpuDisplay;
        uint32_t cpuDisplayW = 0, cpuDisplayH = 0;
        bool displayFromRt = false;
        uint32_t displayFbp = 0, displayX = 0, displayY = 0, displayW = 0, displayH = 0;
    };

    struct NativeBatchStats : gsNativeBatch::Stats
    {
        static bool enabled()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_NATIVE_BATCH_STATS");
                return e && *e == '1';
            }();
            return on;
        }

        void note(const Frame &frame, size_t ci, const NativeDrawCmd &draw)
        {
            const NativeDrawCmd *previous = nullptr;
            if (ci && frame.cmds[ci - 1].type == CmdType::NativeDraw)
                previous = &frame.nativeDraws[frame.cmds[ci - 1].index];
            gsNativeBatch::Stats::note(previous, draw, GSNativeDraw::VcsWorld);
        }

        void report(const char *stage)
        {
            const auto now = ps2x::hostNow();
            if (now - last < std::chrono::seconds(5))
                return;
            last = now;
            const auto n = [](uint64_t x) { return static_cast<unsigned long long>(x); };
            std::fprintf(stderr, "[native-batch] stage=%s world=%llu other=%llu runs=%llu longest=%zu possible_saved=%llu "
                                 "same_mesh=%llu different_mesh=%llu barrier=%llu kind=%llu ineligible=%llu state=%llu transform=%llu\n",
                         stage, n(world), n(other), n(runs), longest, n(outcomes[0]), n(sameMesh), n(differentMesh),
                         n(outcomes[1]), n(outcomes[2]), n(outcomes[3]), n(outcomes[4]), n(outcomes[5]));
            static_cast<gsNativeBatch::Stats &>(*this) = {};
        }

        std::chrono::steady_clock::time_point last = ps2x::hostNow();
    };

    // [gta-recomp] Draw sources (gsHwDrawSourceReport): per executed frame, what the native renderer drew (native draws,
    // HUD layer, native post-effect passes) and what was still drawn from GS primitives, by where their GIF packets came
    // from (runtime/gs/gs_draw_source.h: a VU1 program, a C++ reproduction of one, PATH2, PATH3). Totals go to the perf
    // counters; the per-kind table is kept once asked for. Main thread (the executor and the control channel).
    class DrawSources
    {
    public:
        DrawSources()
        {
            const char *e = std::getenv("PS2X_HW_DRAW_SOURCES");
            m_log = e && e[0] && e[0] != '0';
            m_table = m_log;
        }

        void gsDraw(const Frame &f, const DrawCmd &d)
        {
            if (gsDrawSourcePacked(d.source)) // recorded from whole packets, not through the GS front end
            {
                ++m_frame.packed;
                m_frame.packedVertices += d.count;
                return;
            }
            ++m_frame.gs;
            m_frame.gsVertices += d.count;
            const uint32_t path = gsDrawSourcePath(d.source);
            ++(path == 1u ? (gsDrawSourceNative(d.source) ? m_frame.hle : m_frame.vu1) : path == 2u ? m_frame.path2 : m_frame.path3);
            if (!m_table)
                return;
            const HwState &s = d.s;
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            bool far = true;
            for (uint32_t i = 0; i < d.count; ++i)
            {
                const HwVertex &v = f.vertices[d.first + i];
                x0 = std::min(x0, v.x);
                x1 = std::max(x1, v.x);
                y0 = std::min(y0, v.y);
                y1 = std::max(y1, v.y);
                far = far && v.z >= 0.99999f;
            }
            // covers its whole scissor (screen effects, fades, copies)
            const bool full = x0 <= s.scx0 + 1.0f && x1 >= s.scx1 && y0 <= s.scy0 + 1.0f && y1 >= s.scy1;
            const uint64_t key = (uint64_t(gsDrawSourceProgram(d.source)) << 48) | (uint64_t(d.source & 7u) << 45) |
                                 (uint64_t(s.fbp & 0x1FFu) << 36) | (uint64_t(s.fbw & 0x3Fu) << 30) | (uint64_t(s.tme & 1u) << 29) |
                                 (uint64_t(s.texIsRt & 1u) << 28) | (uint64_t(s.mode & 3u) << 26) | (uint64_t(s.abe & 1u) << 25) |
                                 (uint64_t(s.zte & 1u) << 24) | (uint64_t(s.ztst & 3u) << 22) | (uint64_t(s.zmsk & 1u) << 21) |
                                 (uint64_t(s.fst & 1u) << 20) | (uint64_t(s.fge & 1u) << 19) | (uint64_t(s.ate & 1u) << 18) |
                                 (uint64_t(full) << 17) | (uint64_t(far) << 16) |
                                 (uint64_t((s.ba & 3u) | (s.bb & 3u) << 2 | (s.bc & 3u) << 4 | (s.bd & 3u) << 6) << 8);
            Kind &k = m_kinds[key];
            ++k.draws;
            k.vertices += d.count;
            k.state = s;
        }
        void nativeDraw() { ++m_frame.native; }
        void hudDraw() { ++m_frame.hud; }
        void postDraws(uint32_t n) { m_frame.post += n; }

        // end of an executed frame
        void endFrame()
        {
            using C = ps2perf::Counter;
            ps2perf::add(C::GsDraws, m_frame.gs);
            ps2perf::add(C::GsVertices, m_frame.gsVertices);
            ps2perf::add(C::GsVu1, m_frame.vu1);
            ps2perf::add(C::GsHle, m_frame.hle);
            ps2perf::add(C::GsPath2, m_frame.path2);
            ps2perf::add(C::GsPath3, m_frame.path3);
            ps2perf::add(C::NativeDraws, m_frame.native);
            ps2perf::add(C::HudDraws, m_frame.hud);
            ps2perf::add(C::PostDraws, m_frame.post);
            ps2perf::add(C::PackedDraws, m_frame.packed);
            ps2perf::add(C::PackedVertices, m_frame.packedVertices);
            m_frame = {};
            ++m_frames;
            if (m_log)
            {
                const auto now = ps2x::hostNow();
                if (now - m_lastLog >= std::chrono::seconds(5))
                {
                    m_lastLog = now;
                    std::fprintf(stderr, "%s", report(true).c_str());
                }
            }
        }

        std::string report(bool reset)
        {
            if (!m_table)
            {
                m_table = true;
                m_frames = 0;
                m_kinds.clear();
                return "[gsdraws] collecting from now\n";
            }
            std::vector<std::pair<uint64_t, Kind>> kinds(m_kinds.begin(), m_kinds.end());
            std::sort(kinds.begin(), kinds.end(), [](const auto &a, const auto &b) { return a.second.draws > b.second.draws; });
            const double n = std::max<double>(1.0, static_cast<double>(m_frames));
            std::string out;
            char line[512];
            double draws = 0.0, vertices = 0.0;
            for (const auto &[key, k] : kinds)
            {
                draws += k.draws;
                vertices += k.vertices;
            }
            std::snprintf(line, sizeof(line), "[gsdraws] %llu frames: %.1f GS-path draws, %.0f vertices per frame, %zu kinds\n",
                          static_cast<unsigned long long>(m_frames), draws / n, vertices / n, kinds.size());
            out += line;
            for (const auto &[key, k] : kinds)
            {
                const uint32_t src = static_cast<uint32_t>(key >> 45) & 7u, prog = static_cast<uint32_t>(key >> 48);
                char from[32];
                if ((src & 3u) == 1u)
                    std::snprintf(from, sizeof(from), "%s:0x%04x", (src & 4u) ? "hle" : "vu1", prog);
                else
                    std::snprintf(from, sizeof(from), "path%u", src & 3u);
                const HwState &s = k.state;
                static const char *const kModes[] = {"tri", "line", "point", "?"};
                static const char *const kZtst[] = {"never", "always", "gequal", "greater"};
                std::snprintf(line, sizeof(line),
                              "[gsdraws] %8.2f draws %9.1f verts  %-11s fb %3u/%-2u %-5s %s%s blend %s(%u%u%u%u) z %s%s%s%s%s%s%s\n",
                              k.draws / n, k.vertices / n, from, s.fbp, s.fbw, kModes[s.mode & 3u],
                              s.tme ? (s.texIsRt ? "tex=rt" : "tex") : "flat", s.tme ? (s.fst ? " uv" : " stq") : "",
                              s.abe ? "on" : "off", s.ba, s.bb, s.bc, s.bd, s.zte ? kZtst[s.ztst & 3u] : "off",
                              s.zmsk ? " nowrite" : "", s.ate ? " atest" : "", s.fge ? " fog" : "",
                              (key >> 17) & 1u ? " full" : "", (key >> 16) & 1u ? " far" : "",
                              s.texIsRt ? (" rt=" + std::to_string(s.rtFbp)).c_str() : "");
                out += line;
            }
            if (reset)
            {
                m_frames = 0;
                m_kinds.clear();
            }
            return out;
        }

    private:
        struct Kind
        {
            uint64_t draws = 0, vertices = 0;
            HwState state{}; // the latest draw's
        };
        struct Counts
        {
            uint64_t gs = 0, gsVertices = 0, vu1 = 0, hle = 0, path2 = 0, path3 = 0, native = 0, hud = 0, post = 0;
            uint64_t packed = 0, packedVertices = 0;
        };
        Counts m_frame;
        uint64_t m_frames = 0;
        bool m_log = false, m_table = false;
        std::unordered_map<uint64_t, Kind> m_kinds;
        std::chrono::steady_clock::time_point m_lastLog = ps2x::hostNow();
    };

    std::mutex g_drawSourcesMutex;
    DrawSources g_drawSources; // guarded by g_drawSourcesMutex (the executor and gsHwDrawSourceReport)

    // [gta-recomp] The GS samples pixel X (coverage, colour, texture coordinates) at its integer position X; D3D at
    // X + 0.5. Draws move by half a pixel so each pixel samples where the GS would: without it a plain bilinear copy
    // (u = x + 0.5: texel X's centre on the GS) averaged texels X and X + 1, and VCS copies its frame every frame
    // (the shown picture, motion blur) - softer than the PS2 and shifted. PS2X_HW_PIXEL_CENTRE=0 = before.
    float gsPixelCentreOffset()
    {
        static const float offset = [] {
            const char *e = std::getenv("PS2X_HW_PIXEL_CENTRE");
            return (e && e[0] == '0') ? 0.0f : 0.5f;
        }();
        return offset;
    }

    // GS page geometry per PSM: 8 KiB pages.
    // [gta-recomp] PS2X_HW_LOG_DROPS, read once (it is tested per upload - thousands of times a second)
    bool logDrops()
    {
        static const bool on = std::getenv("PS2X_HW_LOG_DROPS") != nullptr;
        return on;
    }
    // [gta-recomp] PS2X_HW_RT_REUSE=0: render targets re-created as before - a new texture at every drop and growth, the
    // reflection map's FBP scaled by each draw's width (HwBackend::makeTarget, scaleFor)
    bool reuseTargets()
    {
        static const bool on = [] {
            const char *e = std::getenv("PS2X_HW_RT_REUSE");
            return !(e && e[0] == '0');
        }();
        return on;
    }
    // [gta-recomp] PS2X_GPU_TIMING (the RHI's GPU timer): a marker around each draw, named by its kind and target
    bool gpuTimingMarkers()
    {
        static const bool on = std::getenv("PS2X_GPU_TIMING") != nullptr;
        return on;
    }

    void pageSize(uint32_t psm, uint32_t &w, uint32_t &h)
    {
        switch (psm)
        {
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: w = 64; h = 64; break;
        case GS_PSM_T8: case GS_PSM_T8H: w = 128; h = 64; break;
        case GS_PSM_T4: case GS_PSM_T4HL: case GS_PSM_T4HH: w = 128; h = 128; break;
        default: w = 64; h = 32; break;
        }
        // T8H/T4HL/T4HH live in a CT32 layout
        if (psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH)
        {
            w = 64;
            h = 32;
        }
    }

    // Pages [first, first+count) touched by a w x h rect at (x,y) of a buffer at `blockBase` (256-byte blocks).
    void pageRange(uint32_t blockBase, uint32_t bufWidth64, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   uint32_t &first, uint32_t &last)
    {
        uint32_t pw, ph;
        pageSize(psm, pw, ph);
        const uint32_t perRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bufWidth64, 1u) * 64u + pw - 1u) / pw);
        const uint32_t basePage = blockBase / 32u;
        const uint32_t row0 = y / ph, row1 = (y + std::max<uint32_t>(h, 1u) - 1u) / ph;
        (void)x;
        (void)w;
        first = basePage + row0 * perRow;
        last = basePage + (row1 + 1u) * perRow + ((blockBase % 32u) ? 1u : 0u); // exclusive
    }

    uint64_t mix64(uint64_t h, uint64_t v)
    {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        return h * 0xFF51AFD7ED558CCDull;
    }

    // ------------------------------------------------------------------------------------------------------
    // [gta-recomp] Execution on the renderer's RHI device (main thread). Render targets keep PS2 rows top-down
    // (texture row = PS2 row); the vertex shader flips Y for D3D's NDC.
    // ------------------------------------------------------------------------------------------------------
    // [gta-recomp] Sharp HUD (gsHwSetHudUpscale): xBR (Hyllian's level-1 rule) 2x, applied twice for 4x. Each texel E
    // becomes 2x2; a corner of it whose direction shows an edge through it (the weighted colour distances along the
    // corner's diagonal clearly lower than across) takes the mean of E and the nearer of its two neighbours - diagonals
    // and curves come out smooth - and every other new texel is E itself, so edges stay sharp. (Texture upscaling's
    // hybrid of 2026-11-15, reverted, filled those with bilinear: no sharper than the original filtered.) The HUD's
    // atlases are clamped at the texture's border, not wrapped.
    namespace hudxbr
    {
        inline int ch(uint32_t c, int s) { return static_cast<int>((c >> s) & 0xFFu); }

        // xBR's colour distance: luma over chroma; alpha too (the fonts' and icons' cut-out edges)
        inline int dist(uint32_t a, uint32_t b)
        {
            const int dr = ch(a, 0) - ch(b, 0), dg = ch(a, 8) - ch(b, 8), db = ch(a, 16) - ch(b, 16), da = ch(a, 24) - ch(b, 24);
            const int y = std::abs(dr * 299 + dg * 587 + db * 114) / 1000;
            const int u = std::abs(dr * -169 + dg * -331 + db * 500) / 1000;
            const int v = std::abs(dr * 500 + dg * -419 + db * -81) / 1000;
            return 48 * y + 7 * u + 6 * v + 32 * std::abs(da);
        }

        inline uint32_t mix(uint32_t a, uint32_t b)
        {
            uint32_t out = 0;
            for (int s = 0; s < 32; s += 8)
                out |= static_cast<uint32_t>((ch(a, s) + ch(b, s) + 1) / 2) << s;
            return out;
        }

        void step2x(const std::vector<uint32_t> &src, uint32_t w, uint32_t h, std::vector<uint32_t> &dst)
        {
            dst.assign(size_t(w) * h * 4u, 0u);
            auto at = [&](int x, int y) {
                return src[size_t(std::clamp(y, 0, static_cast<int>(h) - 1)) * w + size_t(std::clamp(x, 0, static_cast<int>(w) - 1))];
            };
            for (int y = 0; y < static_cast<int>(h); ++y)
                for (int x = 0; x < static_cast<int>(w); ++x)
                {
                    const uint32_t E = at(x, y);
                    for (int q = 0; q < 4; ++q)
                    {
                        // the corner toward (sx, sy); the neighbours named as in xBR for the bottom-right one
                        const int sx = (q & 1) ? 1 : -1, sy = (q & 2) ? 1 : -1;
                        auto n = [&](int ox, int oy) { return at(x + ox * sx, y + oy * sy); };
                        const uint32_t F = n(1, 0), H = n(0, 1), I = n(1, 1), D = n(-1, 0), B = n(0, -1);
                        const uint32_t C = n(1, -1), G = n(-1, 1), F4 = n(2, 0), I4 = n(2, 1), H5 = n(0, 2), I5 = n(1, 2);
                        uint32_t out = E;
                        const int e = dist(E, C) + dist(E, G) + dist(I, F4) + dist(I, H5) + 4 * dist(H, F);
                        const int i = dist(H, D) + dist(H, I5) + dist(F, I4) + dist(F, B) + 4 * dist(E, I);
                        if (e < i && dist(E, F) > 0 && dist(E, H) > 0)
                            out = mix(E, dist(E, F) <= dist(E, H) ? F : H);
                        const size_t ox = size_t(2 * x + ((q & 1) ? 1 : 0)), oy = size_t(2 * y + ((q & 2) ? 1 : 0));
                        dst[oy * (size_t(w) * 2u) + ox] = out;
                    }
                }
        }

        // k = 2 or 4; w, h updated
        void apply(std::vector<uint32_t> &pixels, uint32_t &w, uint32_t &h, uint32_t k)
        {
            std::vector<uint32_t> tmp;
            for (uint32_t f = 1; f < k; f *= 2)
            {
                step2x(pixels, w, h, tmp);
                pixels.swap(tmp);
                w *= 2u;
                h *= 2u;
            }
        }
    }

    // [gta-recomp] HUD texture pack (gsHwSetHudPack): replacement images for the HUD's textures, prepared by
    // tools/hud_pack.py into <data>/hud_pack: index.txt (one line per probe: probe w h, full W H, probe file, full file,
    // name), each image as raw RGBA8 (rows top-down), and for each a probe - the image box-averaged down to a size the
    // game's texture may have (colour weighted by alpha, alpha the mean). A HUD texture is matched to the probes of its
    // own size by content: the mean of the alpha difference and the colour difference weighted by the larger alpha
    // (0..255); the best under kMatchLimit wins. By content, not by the texture's key: the same picture comes with
    // several keys (the health bar: 64 of them in one session, one content each of two).
    namespace hudpack
    {
        constexpr float kMatchLimit = 110.0f; // the difference's bound, with alike: the right pairs measured up to 98 (a
                                              // font), two wrong ones that passed alike 127 and 169 (glows)
        constexpr float kShapeCorr = 0.65f;   // alike: the alpha's and the brightness's correlation, each

        struct Entry
        {
            uint32_t pw = 0, ph = 0, fw = 0, fh = 0;
            std::string full, name;
            std::vector<uint32_t> probe;
            bool map = false; // a map tile (the radar's, the pause map's): matched by structure (see match)
        };

        bool readRaw(const std::string &path, size_t texels, std::vector<uint32_t> &out)
        {
            FILE *f = std::fopen(path.c_str(), "rb");
            if (!f)
                return false;
            out.assign(texels, 0u);
            const size_t n = std::fread(out.data(), 4, texels, f);
            std::fclose(f);
            return n == texels;
        }

        // the index and every probe, once (on the first match: a helper thread)
        const std::vector<Entry> &entries(const std::string &dir)
        {
            static std::mutex mutex;
            static std::string loadedFrom;
            static std::vector<Entry> list;
            std::lock_guard<std::mutex> lock(mutex);
            if (loadedFrom == dir)
                return list;
            loadedFrom = dir;
            list.clear();
            FILE *f = std::fopen((dir + "/index.txt").c_str(), "r");
            if (!f)
                return list;
            char line[1024];
            while (std::fgets(line, sizeof(line), f))
            {
                Entry e;
                char probe[256] = {}, full[256] = {}, name[512] = {};
                if (std::sscanf(line, "%u %u %u %u %255s %255s %511[^\n]", &e.pw, &e.ph, &e.fw, &e.fh, probe, full, name) < 6)
                    continue;
                if (!e.pw || !e.ph || e.fw % e.pw || e.fh % e.ph || e.fw / e.pw != e.fh / e.ph)
                    continue; // (tools/hud_pack.py makes a PCSX2 image of another shape the texture's)
                if (!readRaw(dir + "/" + probe, size_t(e.pw) * e.ph, e.probe))
                    continue;
                e.full = dir + "/" + full;
                e.name = name;
                e.map = e.name.rfind("Map/Map_", 0) == 0 || e.name.rfind("map/map_", 0) == 0;
                list.push_back(std::move(e));
            }
            std::fclose(f);
            std::fprintf(stderr, "[gs-hw] HUD texture pack: %zu probes from %s\n", list.size(), dir.c_str());
            return list;
        }

        inline int ch(uint32_t c, int s) { return static_cast<int>((c >> s) & 0xFFu); }

        // Over the texels either picture shows (alpha above 8 of 128): a mostly empty texture - a radar tile of sea -
        // averaged over all its texels was "close" to any sparse image (it took the rocket launcher's sight). Under 5% of
        // texels shown: no match. Alpha is the PS2's scale (128 opaque) on both sides (tools/hud_pack.py converts).
        float difference(const std::vector<uint32_t> &a, const std::vector<uint32_t> &b)
        {
            double e = 0.0;
            size_t shown = 0;
            for (size_t i = 0; i < a.size(); ++i)
            {
                const uint32_t x = a[i], y = b[i];
                const int ax = ch(x, 24), ay = ch(y, 24);
                if (std::max(ax, ay) <= 8)
                    continue;
                ++shown;
                const double w = std::min(std::max(ax, ay), 128) / 128.0;
                e += 2.0 * std::abs(ax - ay) +
                     w * (std::abs(ch(x, 0) - ch(y, 0)) + std::abs(ch(x, 8) - ch(y, 8)) + std::abs(ch(x, 16) - ch(y, 16))) / 3.0;
            }
            if (a.empty() || shown * 20 < a.size())
                return 1e9f;
            return static_cast<float>(e / static_cast<double>(shown));
        }

        // Pearson's correlation; false when either side does not vary (a one-colour ring, an opaque picture's alpha)
        bool pearson(const std::vector<float> &a, const std::vector<float> &b, float &out)
        {
            const size_t n = a.size();
            double ma = 0, mb = 0;
            for (size_t i = 0; i < n; ++i)
            {
                ma += a[i];
                mb += b[i];
            }
            ma /= double(n);
            mb /= double(n);
            double c = 0, va = 0, vb = 0;
            for (size_t i = 0; i < n; ++i)
            {
                c += (a[i] - ma) * (b[i] - mb);
                va += (a[i] - ma) * (a[i] - ma);
                vb += (b[i] - mb) * (b[i] - mb);
            }
            if (va < 1e-3 * double(n) || vb < 1e-3 * double(n))
                return false;
            out = static_cast<float>(c / std::sqrt(va * vb));
            return true;
        }

        // The same drawing, not only close colours: the alpha (the shape) and the brightness times alpha (the drawing)
        // correlate, each at least kShapeCorr where it can be measured, and one of them can. Measured on 21 pairs from
        // the user's pack (2026-11-17): the right ones 0.72..0.99, the wrong ones - a particle's glow taken for a radar
        // icon, the moon for a radio logo, an X for the N, a loading screen for the memory card's - at most 0.61 on the
        // side that tells them apart; a colour difference alone ranked several wrong ones above right fonts.
        bool alike(const std::vector<uint32_t> &a, const std::vector<uint32_t> &b)
        {
            std::vector<float> aa(a.size()), ab(a.size()), la(a.size()), lb(a.size());
            for (size_t i = 0; i < a.size(); ++i)
            {
                aa[i] = static_cast<float>(ch(a[i], 24));
                ab[i] = static_cast<float>(ch(b[i], 24));
                la[i] = (0.299f * ch(a[i], 0) + 0.587f * ch(a[i], 8) + 0.114f * ch(a[i], 16)) * aa[i] / 128.0f;
                lb[i] = (0.299f * ch(b[i], 0) + 0.587f * ch(b[i], 8) + 0.114f * ch(b[i], 16)) * ab[i] / 128.0f;
            }
            float ca = 0.0f, cl = 0.0f;
            const bool hasA = pearson(aa, ab, ca), hasL = pearson(la, lb, cl);
            return (hasA || hasL) && (!hasA || ca >= kShapeCorr) && (!hasL || cl >= kShapeCorr);
        }

        // A picture's structure at 32 x 32: the brightness (weighted by alpha) and alpha of each cell.
        struct Structure
        {
            float luma[32 * 32], alpha[32 * 32];
        };
        bool structure(const std::vector<uint32_t> &px, uint32_t w, uint32_t h, Structure &out)
        {
            if (w < 32 || h < 32 || w % 32 || h % 32)
                return false;
            const uint32_t fx = w / 32, fy = h / 32;
            for (uint32_t y = 0; y < 32; ++y)
                for (uint32_t x = 0; x < 32; ++x)
                {
                    double l = 0.0, a = 0.0;
                    for (uint32_t yy = y * fy; yy < y * fy + fy; ++yy)
                        for (uint32_t xx = x * fx; xx < x * fx + fx; ++xx)
                        {
                            const uint32_t c = px[size_t(yy) * w + xx];
                            const double al = ch(c, 24);
                            l += (0.299 * ch(c, 0) + 0.587 * ch(c, 8) + 0.114 * ch(c, 16)) * al;
                            a += al;
                        }
                    out.luma[y * 32 + x] = a > 0.0 ? static_cast<float>(l / a) : 0.0f;
                    out.alpha[y * 32 + x] = static_cast<float>(a / (fx * fy));
                }
            return true;
        }
        // the brightness's correlation where both have land (alpha), weighted by it; 0 with too little land
        float correlation(const Structure &p, const Structure &q)
        {
            double ws = 0, ma = 0, mb = 0;
            int n = 0;
            for (int i = 0; i < 32 * 32; ++i)
                if (const float w = std::min(p.alpha[i], q.alpha[i]); w > 16.0f)
                {
                    ws += w;
                    ma += p.luma[i] * w;
                    mb += q.luma[i] * w;
                    ++n;
                }
            if (n < 20 || ws <= 0.0)
                return 0.0f;
            ma /= ws;
            mb /= ws;
            double cov = 0, va = 0, vb = 0;
            for (int i = 0; i < 32 * 32; ++i)
                if (const float w = std::min(p.alpha[i], q.alpha[i]); w > 16.0f)
                {
                    const double da = p.luma[i] - ma, db = q.luma[i] - mb;
                    cov += da * db * w;
                    va += da * da * w;
                    vb += db * db * w;
                }
            return va > 0 && vb > 0 ? static_cast<float>(cov / std::sqrt(va * vb)) : 0.0f;
        }

        // The pack's image for a game texture (w x h, its pixels): empty when none is close enough. Map tiles go by
        // structure - the pack redraws them in another style (black roads with white edges where the PS2's are grey
        // and half-transparent), so colours differ, but the roads and coasts are where they are: the brightness's
        // correlation, measured 0.80..0.94 for the right tile against at most 0.57 for the next (26 radar tiles);
        // a tile needs 0.7 and 0.2 over the next. Everything else by the colour / alpha difference under kMatchLimit.
        std::vector<uint32_t> match(const std::string &dir, const std::vector<uint32_t> &pixels, uint32_t w, uint32_t h,
                                    uint32_t &outW, uint32_t &outH, std::string &outName, float &outErr)
        {
            const Entry *best = nullptr;
            float bestErr = 1e9f;
            const Entry *bestMap = nullptr;
            float mapCorr = 0.0f, mapNext = 0.0f;
            Structure mine{};
            const bool haveStructure = structure(pixels, w, h, mine);
            for (const Entry &e : entries(dir))
            {
                if (e.pw != w || e.ph != h)
                    continue;
                if (e.map)
                {
                    // the radar's tiles are 128 x 128 (the pause map is one 512 x 512 picture): a smaller texture is
                    // not a tile - the Liberty City Free Radio logo (64 x 64, on the Sound page) was taken for one by
                    // its structure and drawn as a strip of map (the user, 2026-11-17)
                    if (w != 128u || h != 128u)
                        continue;
                    Structure theirs{};
                    if (!haveStructure || !structure(e.probe, e.pw, e.ph, theirs))
                        continue;
                    const float c = correlation(mine, theirs);
                    if (c > mapCorr)
                    {
                        mapNext = mapCorr;
                        mapCorr = c;
                        bestMap = &e;
                    }
                    else if (c > mapNext)
                        mapNext = c;
                    continue;
                }
                if (const float d = difference(pixels, e.probe); d < bestErr && alike(pixels, e.probe))
                {
                    bestErr = d;
                    best = &e;
                }
            }
            std::vector<uint32_t> out;
            if (bestMap && mapCorr >= 0.7f && mapCorr - mapNext >= 0.2f)
            {
                best = bestMap;
                bestErr = 0.0f;
                outErr = mapCorr; // (the correlation, for the log)
            }
            else
            {
                outErr = bestErr;
                static const float limit = std::getenv("PS2X_HUD_PACK_LIMIT") ? std::strtof(std::getenv("PS2X_HUD_PACK_LIMIT"), nullptr) : kMatchLimit;
                if (!best || bestErr > limit)
                {
                    // A radio logo the pack redrew (the PSP's design: Liberty City Stories' The Liberty Jam with its
                    // white rim and "THE", Double Clef's colours): the same shape and drawing, other colours - the
                    // difference or one correlation fails. The Radio/ images of the logos' size, by the alpha's and
                    // the brightness's correlations summed: the best at 1.2 and 0.05 over the next (measured on the
                    // Audio page, 2026-11-17: Double Clef 1.43 / 0.91, The Liberty Jam 1.23 / 1.16; the page's
                    // particles and clouds at most 1.03 with any logo).
                    if (w != 64u || h != 64u)
                        return {};
                    const Entry *radio = nullptr;
                    float top = -2.0f, next = -2.0f;
                    std::vector<float> aa(pixels.size()), la(pixels.size());
                    for (size_t i = 0; i < pixels.size(); ++i)
                    {
                        aa[i] = static_cast<float>(ch(pixels[i], 24));
                        la[i] = (0.299f * ch(pixels[i], 0) + 0.587f * ch(pixels[i], 8) + 0.114f * ch(pixels[i], 16)) * aa[i] / 128.0f;
                    }
                    for (const Entry &e : entries(dir))
                    {
                        if (e.pw != w || e.ph != h || (e.name.rfind("Radio/", 0) != 0 && e.name.rfind("radio/", 0) != 0))
                            continue;
                        std::vector<float> ab(e.probe.size()), lb(e.probe.size());
                        for (size_t i = 0; i < e.probe.size(); ++i)
                        {
                            ab[i] = static_cast<float>(ch(e.probe[i], 24));
                            lb[i] = (0.299f * ch(e.probe[i], 0) + 0.587f * ch(e.probe[i], 8) + 0.114f * ch(e.probe[i], 16)) * ab[i] / 128.0f;
                        }
                        float ca = -1.0f, cl = -1.0f;
                        if (!pearson(aa, ab, ca) || !pearson(la, lb, cl))
                            continue;
                        const float score = ca + cl;
                        if (score > top)
                        {
                            next = top;
                            top = score;
                            radio = &e;
                        }
                        else if (score > next)
                            next = score;
                    }
                    if (!radio || top < 1.2f || top - next < 0.05f)
                        return {};
                    best = radio;
                    outErr = top;
                }
            }
            if (!readRaw(best->full, size_t(best->fw) * best->fh, out))
                return {};
            outW = best->fw;
            outH = best->fh;
            outName = best->name;
            return out;
        }
    }

    struct DrawConstants // render/shaders/gs_draw.hlsl, cbuffer Draw
    {
        float targetRtFix[4];
        int32_t tmeTfxTccFst[4];
        int32_t linearIipFgeAte[4];
        int32_t atstArefAfailRt[4];
        int32_t texSizeWrap[4];
        int32_t region[4];
        float rtOrigin[4];
        int32_t blendCPremul[4];
        float fogColor[4];
        float filterSize[4]; // [gta-recomp] a filtered read (sampleRtFiltered): footprint xy, source size zw (texels)
        float filterDest[4]; // [gta-recomp] ... and the target's own scale xy (only its pixels a texel read takes are filtered)
    };

    struct QuadConstants // render/shaders/gs_util.hlsl, cbuffer Quad
    {
        float rect[4];
        float uvRect[4];
        float color[4];
        float params[4];
    };

    // GS blend (A - B) * C / 128 + D as a fixed-function blend (C from the shader's second output); false when not
    // expressible (drawn unblended).
    struct GsBlend
    {
        bool enable = false;
        rhi::BlendFactor src = rhi::BlendFactor::One;
        rhi::BlendFactor dst = rhi::BlendFactor::Zero;
        rhi::BlendOp op = rhi::BlendOp::Add;
        int premul = 0; // 0: none, 1: rgb *= C, 2: rgb *= 1 + C
    };

    bool gsBlend(const HwState &s, GsBlend &b)
    {
        using F = rhi::BlendFactor;
        using O = rhi::BlendOp;
        b = GsBlend{};
        if (!s.abe)
            return true;
        const int A = s.ba, B = s.bb, D = s.bd;
        O op = O::Add;
        F src = F::One, dst = F::Zero;
        if (A == B)
        {
            // (X - X) * C + D = D
            if (D == 0) { src = F::One; dst = F::Zero; }
            else if (D == 1) { src = F::Zero; dst = F::One; }
            else { src = F::Zero; dst = F::Zero; }
        }
        else if (A == 0 && B == 1)
        {
            if (D == 1) { src = F::Src1Alpha; dst = F::InvSrc1Alpha; }                          // Cs*C + Cd*(1-C)
            else if (D == 0) { b.premul = 2; op = O::Subtract; src = F::One; dst = F::Src1Alpha; } // Cs*(1+C) - Cd*C
            else { src = F::Src1Alpha; dst = F::Src1Alpha; op = O::Subtract; }                 // (Cs - Cd)*C
        }
        else if (A == 0 && B == 2)
        {
            b.premul = 1; // Cs*C + D
            src = F::One;
            dst = (D == 1) ? F::One : F::Zero;
            if (D == 0) { b.premul = 2; src = F::One; dst = F::Zero; }
        }
        else if (A == 1 && B == 0)
        {
            if (D == 0) { src = F::InvSrc1Alpha; dst = F::Src1Alpha; } // Cs*(1-C) + Cd*C
            else return false;
        }
        else if (A == 2 && B == 0)
        {
            b.premul = 1; // D - Cs*C
            if (D == 1) { op = O::ReverseSubtract; src = F::One; dst = F::One; }
            else { src = F::Zero; dst = F::Zero; }
        }
        else if (A == 2 && B == 1)
        {
            if (D == 1) { src = F::Zero; dst = F::InvSrc1Alpha; }                               // Cd*(1-C)
            else if (D == 0) { op = O::ReverseSubtract; src = F::One; dst = F::Src1Alpha; }       // Cs - Cd*C
            else return false;
        }
        else if (A == 1 && B == 2)
        {
            if (D == 0) { src = F::One; dst = F::Src1Alpha; }  // Cs + Cd*C
            else if (D == 2) { src = F::Zero; dst = F::Src1Alpha; } // Cd*C
            else return false;
        }
        else
        {
            return false;
        }
        b.enable = true;
        b.src = src;
        b.dst = dst;
        b.op = op;
        return true;
    }

    // F12 / PS2X_HW_DUMP: one line per draw of the dumped frame (state + bounds).
    void logDraw(const Frame &f, const DrawCmd &d)
    {
        const HwState &s = d.s;
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f;
        uint32_t rgbaOr = 0, fogMin = 255;
        for (uint32_t i = 0; i < d.count; ++i)
        {
            const HwVertex &v = f.vertices[d.first + i];
            x0 = std::min(x0, v.x); x1 = std::max(x1, v.x); y0 = std::min(y0, v.y); y1 = std::max(y1, v.y);
            z0 = std::min(z0, v.z); z1 = std::max(z1, v.z);
            rgbaOr |= v.r | (v.g << 8) | (v.b << 16) | (uint32_t(v.a) << 24);
            fogMin = std::min<uint32_t>(fogMin, static_cast<uint32_t>(v.fog * 255.0f));
        }
        std::fprintf(stderr,
                     "[draw] n=%u fbp=%u zbp=%u zte=%u ztst=%u zmsk=%u tme=%u tex(psm? key=%llx %ux%u rt=%u) tfx=%u tcc=%u abe=%u blend=%u%u%u%u fix=%u ate=%u atst=%u aref=%u afail=%u fge=%u fogMin=%u fogCol=%u,%u,%u fbmsk=%x prim=%u iip=%u fst=%u lin=%u wrap=%u,%u bounds=(%.0f,%.0f)-(%.0f,%.0f) z=%.8f..%.8f rgbaOr=%08x sc=%u,%u-%u,%u\n",
                     d.count, s.fbp, s.zbp, s.zte, s.ztst, s.zmsk, s.tme, (unsigned long long)s.texKey, s.tw, s.th, s.texIsRt,
                     s.tfx, s.tcc, s.abe, s.ba, s.bb, s.bc, s.bd, s.fix, s.ate, s.atst, s.aref, s.afail, s.fge, fogMin,
                     s.fogR, s.fogG, s.fogB, s.fbmsk, s.mode, s.iip, s.fst, s.linear, s.wms, s.wmt, x0, y0, x1, y1, z0, z1, rgbaOr,
                     s.scx0, s.scy0, s.scx1, s.scy1);
        if (s.texIsRt) // [gta-recomp] which render target a frame copy / screen effect reads, and where in it
            std::fprintf(stderr, "[draw]   src rt fbp=%u at %u,%u tex %ux%u tbw? st=(%.1f,%.1f)\n", s.rtFbp, s.rtOx, s.rtOy, s.tw, s.th,
                         d.count ? f.vertices[d.first].s : 0.0f, d.count ? f.vertices[d.first].t : 0.0f);
        // PS2X_HW_DUMP_ALLVERTS=1: every vertex of every draw (post-effect strips)
        static const bool allVerts = std::getenv("PS2X_HW_DUMP_ALLVERTS") != nullptr;
        if (d.count <= 96 || s.texIsRt || allVerts) // [gta-recomp] small draws (overlays, fades) and copies: their vertices
            for (uint32_t i = 0; i < (allVerts ? d.count : std::min<uint32_t>(d.count, 96u)); ++i)
            {
                const HwVertex &v = f.vertices[d.first + i];
                std::fprintf(stderr, "[draw]   v%u (%.1f, %.1f, %.6f) rgba %02x %02x %02x %02x stq %.4f %.4f %.3f\n", i, v.x, v.y, v.z,
                             v.r, v.g, v.b, v.a, v.s, v.t, v.q);
            }
    }

    void writePpm(const std::string &path, const uint8_t *rgba, uint32_t w, uint32_t h)
    {
        if (FILE *f = std::fopen(path.c_str(), "wb"))
        {
            std::fprintf(f, "P6 %u %u 255 ", w, h);
            for (size_t i = 0; i < size_t(w) * h; ++i)
                std::fwrite(&rgba[i * 4u], 1, 3, f);
            std::fclose(f);
            std::fprintf(stderr, "[gs-hw] dumped %s (%ux%u)\n", path.c_str(), w, h);
        }
    }

    class RhiExecutor
    {
    public:
        RhiExecutor(rhi::Device &device, uint32_t scale, uint32_t msaa, uint32_t anisotropy)
            : m_dev(device), m_scale(scale), m_msaa(msaa), m_anisotropy(anisotropy > 1u ? anisotropy : 0u)
        {
            // [gta-recomp] Metal target extents, readers and nominal attachment payloads.
            if (const char *e = std::getenv("PS2X_HW_TARGET_TRACE"); e && *e == '1' && device.backend() == rhi::Backend::Metal)
                m_targetTrace = std::make_unique<TargetTrace>();
            const render::GsShaders &sh = render::gsShaders(m_dev.backend()); // [gta-recomp] the device's backend (DXBC / SPIR-V)
            m_drawCb = m_dev.createBuffer({sizeof(DrawConstants), rhi::BufferUsage::Constant, true, "gs draw constants"});
            m_quadCb = m_dev.createBuffer({sizeof(QuadConstants), rhi::BufferUsage::Constant, true, "gs quad constants"});
            m_worldCb = m_dev.createBuffer({128u * sizeof(float), rhi::BufferUsage::Constant, true, "gs native draw constants"});
            m_point = m_dev.createSampler({rhi::Filter::Nearest, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
            m_linear = m_dev.createSampler({rhi::Filter::Linear, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
            for (int u = 0; u < 2; ++u) // [gta-recomp] the GS bilinear's texels by Gather, per wrap mode (U, V: repeat / clamp)
                for (int v = 0; v < 2; ++v)
                    m_gatherSampler[u][v] = m_dev.createSampler({rhi::Filter::Nearest, u ? rhi::Wrap::Repeat : rhi::Wrap::Clamp,
                                                                 v ? rhi::Wrap::Repeat : rhi::Wrap::Clamp});
            if (m_anisotropy) // [gta-recomp] per wrap mode (U, V: repeat / clamp)
                for (int u = 0; u < 2; ++u)
                    for (int v = 0; v < 2; ++v)
                        m_anisoSampler[u][v] = m_dev.createSampler({rhi::Filter::Linear, u ? rhi::Wrap::Repeat : rhi::Wrap::Clamp,
                                                                    v ? rhi::Wrap::Repeat : rhi::Wrap::Clamp, m_anisotropy});
            rhi::PipelineDesc q;
            q.vertex = sh.quadVS;
            q.topology = rhi::Topology::TriangleStrip;
            q.pixel = sh.blitPS;
            q.name = "gs blit";
            m_blit = m_dev.createPipeline(q);
            q.pixel = sh.fillColorPS;
            q.name = "gs fill colour";
            m_fillColor = m_dev.createPipeline(q);
            q.pixel = sh.fillDepthPS;
            q.blend.writeMask = 0;
            q.depth = {true, true, rhi::Compare::Always};
            q.name = "gs fill depth";
            m_fillDepth = m_dev.createPipeline(q);
            m_ready = m_drawCb && m_quadCb && m_worldCb && m_point && m_linear && m_blit && m_fillColor && m_fillDepth;
        }

        bool ready() const { return m_ready; }

        // [gta-recomp] Native frame: the picture's targets at w x h (0: the integer scale like every other target)
        void setFrameSize(uint32_t w, uint32_t h)
        {
            m_frameScale = (w >= 64u && h >= 64u && w <= 8192u && h <= 8192u) ? Scale{w / 640.0f, h / 448.0f} : Scale{0.0f, 0.0f};
        }
        rhi::Device &device() { return m_dev; }
        rhi::Texture *display() const { return m_display.get(); }
        uint32_t displayWidth() const { return m_display ? m_display->desc().width : m_displayW * m_scale; }
        uint32_t displayHeight() const { return m_display ? m_display->desc().height : m_displayH * m_scale; }

        bool m_exec2d = false; // [gta-recomp] execute: the frame has no 3D (the pack's flat2d)
        void execute(const Frame &f, bool logDraws)
        {
            m_execWide = f.shown != 0; // [gta-recomp] the shape the frame's drawing is for (shapeOf)
            m_exec2d = !f.had3d;       // [gta-recomp] a frame without 3D: every 2D draw may take a pack's image
            m_dev.pushMarker("gs frame");
            const size_t bytes = f.vertices.size() * sizeof(HwVertex);
            if (bytes)
            {
                if (!m_vb || m_vbCapacity < bytes)
                {
                    m_vbCapacity = std::max<size_t>(bytes + bytes / 2, 1u << 20);
                    m_vb = m_dev.createBuffer({m_vbCapacity, rhi::BufferUsage::Vertex, true, "gs vertices", true});
                }
                m_dev.updateBuffer(*m_vb, f.vertices.data(), bytes);
            }
            if (!f.nativeBytes.empty())
            {
                if (!m_nativeVb || m_nativeVbCapacity < f.nativeBytes.size())
                {
                    m_nativeVbCapacity = std::max<size_t>(f.nativeBytes.size() + f.nativeBytes.size() / 2, 1u << 20);
                    m_nativeVb = m_dev.createBuffer({m_nativeVbCapacity, rhi::BufferUsage::Vertex, true, "gs native transient vertices", true});
                }
                m_dev.updateBuffer(*m_nativeVb, f.nativeBytes.data(), f.nativeBytes.size());
            }
            std::lock_guard<std::mutex> sourcesLock(g_drawSourcesMutex); // [gta-recomp] DrawSources
            DrawSources &sources = g_drawSources;
            for (size_t ci = 0; ci < f.cmds.size(); ++ci)
            {
                const Cmd &c = f.cmds[ci];
                // [gta-recomp] VCS's bloom / trails chains as native passes (nativePost): the commands it took are done
                if (c.type == CmdType::Draw)
                    if (const size_t taken = nativePost(f, ci, logDraws))
                    {
                        uint32_t draws = 0;
                        for (size_t i = ci; i < ci + taken && i < f.cmds.size(); ++i)
                            draws += f.cmds[i].type == CmdType::Draw ? 1u : 0u;
                        sources.postDraws(draws);
                        ci += taken - 1;
                        continue;
                    }
                switch (c.type)
                {
                case CmdType::TexCreate:
                {
                    const TexCreate &t = f.textures[c.index];
                    if (m_logTextureJobs)
                    {
                        auto &seen = m_recentTextureKeys[mix64(0, t.key) & (m_recentTextureKeys.size() - 1u)];
                        m_textureRecreates += seen && *seen == t.key;
                        seen = t.key;
                    }
                    rhi::TextureDesc d;
                    d.width = t.w;
                    d.height = t.h;
                    d.usage = rhi::UsageSampled;
                    d.name = "gs texture";
                    d.mipLevels = m_anisotropy ? 0u : 1u; // [gta-recomp] anisotropic filtering samples a mip chain
                    const auto createStart = ps2x::hostNow(); // [gta-recomp] tex_create_us / tex_kb
                    if (t.early) // [gta-recomp] made on a helper thread (makeTextureEarly): usually done long before
                    {
                        EarlyTexture &job = *t.early;
                        if (job.adaptive && job.claim.take())
                        {
                            job.make(m_dev); // the queued helper will see the claim and leave it alone
                            job.claim.finish();
                            ++m_textureInline;
                        }
                        else
                        {
                            if (job.adaptive && !job.claim.ready())
                            {
                                const auto waiting = ps2x::hostNow();
                                job.claim.wait();
                                m_textureWaitUs += std::chrono::duration_cast<std::chrono::microseconds>(ps2x::hostNow() - waiting).count();
                                ++m_textureWaits;
                            }
                            else
                                job.claim.wait();
                            if (job.adaptive && !job.made)
                            {
                                ++m_textureRetries;
                                job.make(m_dev);
                            }
                        }
                        m_textures[t.key] = std::move(job.made);
                    }
                    else if (!t.mips.empty()) // [gta-recomp] the chain built on the GS stage: one plain creation (buildMipChain)
                    {
                        const void *levels[16];
                        m_textures[t.key] = m_dev.createTextureLevels(d, levels, mipLevels(t.pixels, t.mips, t.w, t.h, levels));
                    }
                    else
                        m_textures[t.key] = m_dev.createTexture(d, t.pixels.data(), t.w * 4u);
                    ps2perf::add(ps2perf::Counter::TexCreateUs, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                                    ps2x::hostNow() - createStart).count()));
                    ps2perf::add(ps2perf::Counter::TexKBytes,
                                 ((t.early ? t.early->bytes : (t.pixels.size() + t.mips.size()) * 4u) + 1023u) / 1024u);
                    // [gta-recomp] PS2X_HW_DUMP_TEX=<key hex>: write that decoded texture (hw_tex_<key>.ppm, alpha dropped)
                    static const uint64_t dumpTex = std::getenv("PS2X_HW_DUMP_TEX") ? std::strtoull(std::getenv("PS2X_HW_DUMP_TEX"), nullptr, 16) : 0u;
                    if (dumpTex && t.key == dumpTex)
                    {
                        char name[64];
                        std::snprintf(name, sizeof(name), "hw_tex_%llx.ppm", static_cast<unsigned long long>(t.key));
                        writePpm(name, reinterpret_cast<const uint8_t *>(t.pixels.data()), t.w, t.h);
                        std::vector<uint32_t> alpha(t.pixels.size());
                        for (size_t i = 0; i < alpha.size(); ++i)
                            alpha[i] = (t.pixels[i] >> 24) * 0x010101u; // alpha as grey
                        std::snprintf(name, sizeof(name), "hw_tex_%llx_alpha.ppm", static_cast<unsigned long long>(t.key));
                        writePpm(name, reinterpret_cast<const uint8_t *>(alpha.data()), t.w, t.h);
                    }
                    break;
                }
                case CmdType::TexDelete:
                {
                    const auto deleteStart = ps2x::hostNow(); // [gta-recomp] tex_create_us: releases too
                    m_textures.erase(f.texDeletes[c.index]);
                    if (m_logTextureJobs)
                        ++m_textureEvictions;
                    m_hudUp.erase(f.texDeletes[c.index]); // [gta-recomp] its Sharp HUD copy goes with it
                    m_hudUpJobs.erase(f.texDeletes[c.index]);
                    ps2perf::add(ps2perf::Counter::TexCreateUs, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                                    ps2x::hostNow() - deleteStart).count()));
                    break;
                }
                case CmdType::RtDrop:
                    endPass();
                    dropRt(f.rtDrops[c.index]);
                    m_hud.erase(f.rtDrops[c.index]);
                    break;
                case CmdType::RtUpload:
                    hudSceneDraw(f.rtUploads[c.index].fbp);
                    rtUpload(f.rtUploads[c.index]);
                    break;
                case CmdType::Clear:
                    hudSceneDraw(f.clears[c.index].s.fbp);
                    clear(f.clears[c.index]);
                    break;
                case CmdType::HudDraw:
                {
                    const DrawCmd &d = f.draws[c.index];
                    sources.hudDraw();
                    if (logDraws)
                    {
                        std::fprintf(stderr, "[draw] (hud layer)\n");
                        logDraw(f, d);
                    }
                    m_shapeOf[d.s.fbp] = m_execWide; // [gta-recomp] the pause menu draws only into the layer
                    HudLayer &layer = m_hud[d.s.fbp];
                    if (layer.stale || layer.closed)
                    {
                        layer.vertices.clear();
                        layer.draws.clear();
                        layer.stale = layer.closed = false;
                    }
                    appendHudDraw(layer, f, d);
                    break;
                }
                case CmdType::DepthFill:
                    depthFill(f.depthFills[c.index], logDraws);
                    break;
                case CmdType::Draw:
                {
                    if (logDraws)
                        logDraw(f, f.draws[c.index]);
                    // [gta-recomp] PS2X_HW_SKIP=<mask> (diagnostics): 1 skips draws that sample a render target (frame
                    // copies, screen effects), 2 skips untextured full-screen draws, 4 skips everything but native draws
                    static const unsigned skip = std::getenv("PS2X_HW_SKIP") ? std::strtoul(std::getenv("PS2X_HW_SKIP"), nullptr, 0) : 0u;
                    const HwState &ds = f.draws[c.index].s;
                    hudOnDraw(ds);
                    if (skip && (((skip & 1u) && ds.texIsRt) || (skip & 4u)))
                        break;
                    sources.gsDraw(f, f.draws[c.index]);
                    const bool timed = gpuTimingMarkers();
                    if (timed)
                    {
                        char name[96];
                        std::snprintf(name, sizeof(name), "gs draw fbp %u%s%s tex %llx %ux%u", ds.fbp,
                                      ds.tme ? (ds.texIsRt ? " tex=rt" : " tex") : "", ds.abe ? " blend" : "",
                                      static_cast<unsigned long long>(ds.tme ? ds.texKey : 0u), ds.tw, ds.th);
                        m_dev.pushMarker(name);
                    }
                    draw(ds, f.draws[c.index].first, f.draws[c.index].count, nullptr);
                    if (timed)
                    {
                        endPass();
                        m_dev.popMarker();
                    }
                    // [gta-recomp] PS2X_HW_DUMP_STEPS=1: while draws are logged, write the target after every draw that
                    // covers the whole screen or reads a render target (where a frame goes black, step by step)
                    static const bool steps = std::getenv("PS2X_HW_DUMP_STEPS") != nullptr;
                    if (steps && logDraws)
                    {
                        const DrawCmd &dc = f.draws[c.index];
                        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                        for (uint32_t i = 0; i < dc.count; ++i)
                        {
                            const HwVertex &v = f.vertices[dc.first + i];
                            x0 = std::min(x0, v.x), x1 = std::max(x1, v.x), y0 = std::min(y0, v.y), y1 = std::max(y1, v.y);
                        }
                        const bool full = x0 <= 1.0f && x1 >= 639.0f && y0 <= 1.0f && y1 >= 447.0f;
                        auto it = m_rts.find(ds.fbp);
                        if ((full || ds.texIsRt) && it != m_rts.end())
                        {
                            endPass();
                            static int step = 0;
                            dumpTexture(readable(it->second, it->second.h), "step" + std::to_string(step++) + "_fbp" + std::to_string(ds.fbp));
                        }
                    }
                    break;
                }
                case CmdType::MeshCreate:
                {
                    const MeshCreate &m = f.meshes[c.index];
                    m_meshes[m.key] = m_dev.createBuffer({m.bytes.size(), rhi::BufferUsage::Vertex, false, "gs native mesh"}, m.bytes.data());
                    break;
                }
                case CmdType::MeshDelete:
                    m_meshes.erase(f.meshDeletes[c.index]);
                    break;
                case CmdType::NativeDraw:
                {
                    const NativeDrawCmd &n = f.nativeDraws[c.index];
                    if (NativeBatchStats::enabled())
                        m_nativeBatchStats.note(f, ci, n);
                    if (logDraws)
                        std::fprintf(stderr, "[draw] native kind=%u n=%u mesh=%016llx fbp=%u zbp=%u tme=%u abe=%u fge=%u\n", n.kind, n.drawCount,
                                     (unsigned long long)n.meshKey, n.s.fbp, n.s.zbp, n.s.tme, n.s.abe, n.s.fge);
                    hudSceneDraw(n.s.fbp);
                    sources.nativeDraw();
                    const bool timed = gpuTimingMarkers();
                    if (timed)
                    {
                        char name[96];
                        std::snprintf(name, sizeof(name), "native kind %u fbp %u%s%s%s", n.kind, n.s.fbp, n.s.tme ? " tex" : "",
                                      n.s.abe ? " blend" : "", n.s.zte ? "" : " noz");
                        m_dev.pushMarker(name);
                    }
                    draw(n.s, 0, n.drawCount, &n);
                    if (timed)
                    {
                        endPass();
                        m_dev.popMarker();
                    }
                    break;
                }
                }
            }
            sources.endFrame();
            if (NativeBatchStats::enabled())
                m_nativeBatchStats.report("execute");
            if (m_logTextureJobs && ps2x::hostNow() - m_lastTextureJobs >= std::chrono::seconds(5))
            {
                std::fprintf(stderr, "[texture-jobs] inline=%llu waits=%llu wait_us=%llu retries=%llu\n",
                             (unsigned long long)m_textureInline, (unsigned long long)m_textureWaits,
                             (unsigned long long)m_textureWaitUs, (unsigned long long)m_textureRetries);
                m_textureInline = m_textureWaits = m_textureWaitUs = m_textureRetries = 0;
                uint64_t bytes = 0;
                for (const auto &[key, texture] : m_textures)
                {
                    if (!texture)
                        continue;
                    const auto &desc = texture->desc();
                    for (uint32_t w = desc.width, h = desc.height, mip = 0; ; w = std::max(1u, w >> 1), h = std::max(1u, h >> 1))
                    {
                        bytes += uint64_t(w) * h * 4u;
                        ++mip;
                        if ((w == 1 && h == 1) || (desc.mipLevels && mip >= desc.mipLevels))
                            break;
                    }
                }
                std::fprintf(stderr, "[texture-cache] textures=%zu nominal_bytes=%llu evictions=%llu recent_recreates=%llu\n",
                             m_textures.size(), (unsigned long long)bytes, (unsigned long long)m_textureEvictions,
                             (unsigned long long)m_textureRecreates);
                m_textureEvictions = m_textureRecreates = 0;
                m_lastTextureJobs = ps2x::hostNow();
            }
            endPass();
            m_dev.popMarker();
        }

        void composeDisplay(const Frame &f)
        {
            m_displayW = f.displayW;
            m_displayH = f.displayH;
            uint32_t w = m_displayW * m_scale, h = m_displayH * m_scale;
            // [gta-recomp] native HUD layer: the picture at the output size (its aspect), the HUD drawn over it there
            const HudLayer *layer = nullptr;
            if ((g_hudLayer.load(std::memory_order_relaxed) || m_frameScale.x > 0.0f) && w && h)
            {
                uint32_t ow = g_outputW.load(std::memory_order_relaxed), oh = g_outputH.load(std::memory_order_relaxed);
                // PS2X_HW_OUTPUT=WxH (testing): the output size of a full-screen window whatever the window
                static const std::pair<uint32_t, uint32_t> forced = [] {
                    unsigned fw = 0, fh = 0;
                    if (const char *e = std::getenv("PS2X_HW_OUTPUT"))
                        if (std::sscanf(e, "%ux%u", &fw, &fh) != 2)
                            fw = fh = 0;
                    return std::pair<uint32_t, uint32_t>(fw, fh);
                }();
                if (forced.first && forced.second)
                {
                    ow = forced.first;
                    oh = forced.second;
                }
                if (ow >= 64u && oh >= 64u && ow <= 8192u && oh <= 8192u)
                {
                    // never below the render targets' resolution (a small window; screenshots are taken larger)
                    const double up = std::max(1.0, static_cast<double>(h) / oh);
                    w = static_cast<uint32_t>(std::lround(ow * up));
                    h = static_cast<uint32_t>(std::lround(oh * up));
                }
                auto it = m_hud.find(f.displayFbp);
                if (f.displayFromRt && it != m_hud.end() && !it->second.stale && !it->second.draws.empty())
                    layer = &it->second;
                static const bool rtLog = std::getenv("PS2X_HW_RT_LOG") != nullptr; // [gta-recomp] the targets, every 5 s
                static auto rtLast = ps2x::hostNow();
                if (rtLog && ps2x::hostNow() - rtLast > std::chrono::seconds(5))
                {
                    rtLast = ps2x::hostNow();
                    for (const auto &[fbp, rt] : m_rts)
                    {
                        const TargetRole *role = targetRole(fbp, 0u);
                        std::fprintf(stderr, "[gs-hw] target fbp %u: %ux%u PS2 pixels, %ux%u texels (scale %.2f x %.2f, %u samples)%s%s\n", fbp,
                                     rt.w, rt.h, rt.color ? rt.color->desc().width : 0u, rt.color ? rt.color->desc().height : 0u, rt.scale.x,
                                     rt.scale.y, rt.samples, role ? " - " : "", role ? role->name : "");
                    }
                }
                static const bool log = std::getenv("PS2X_HW_HUD_LOG") != nullptr; // the layers, every 2 s
                static auto last = ps2x::hostNow();
                if (log && ps2x::hostNow() - last > std::chrono::seconds(2))
                {
                    last = ps2x::hostNow();
                    std::string s;
                    for (const auto &[fbp, l] : m_hud)
                        s += " " + std::to_string(fbp) + (l.stale ? "(stale," : "(") + std::to_string(l.draws.size()) + " draws)";
                    std::fprintf(stderr, "[gs-hw] hud layer: display fbp %u at %u,%u fromRt %d, output %ux%u, layers:%s\n", f.displayFbp,
                                 f.displayX, f.displayY, f.displayFromRt ? 1 : 0, w, h, s.c_str());
                }
            }
            if (!w || !h)
                return;
            if (!m_display || m_display->desc().width != w || m_display->desc().height != h)
            {
                endPass();
                m_display = m_dev.createTexture({w, h, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "gs display"});
            }
            auto it = m_rts.find(f.displayFbp);
            if (f.displayFromRt && it != m_rts.end())
            {
                // the PS2 frame buffer's alpha is not shown: written as 1
                Rt &rt = it->second;
                // Include the possible bilinear neighbor at the display crop edge.
                rhi::Texture &shown = readable(rt, f.displayY + f.displayH + 1u);
                const float tw = static_cast<float>(shown.desc().width), th = static_cast<float>(shown.desc().height);
                const Scale rs = rt.scale;
                const float x0 = f.displayX * rs.x, y0 = f.displayY * rs.y;
                const float sw = m_displayW * rs.x, sh = m_displayH * rs.y;
                const bool scaled = std::fabs(w - sw) > 0.5f || std::fabs(h - sh) > 0.5f;
                blit(shown, {x0 / tw, y0 / th, (x0 + sw) / tw, (y0 + sh) / th}, *m_display, 0, 0, w, h, scaled, true);
                if (layer)
                    drawHudLayer(*layer, f.displayX, f.displayY);
            }
            else if (!f.cpuDisplay.empty())
            {
                static int logged = 0; // [gta-recomp] normal for uploaded images (loading screens), suspicious in play
                if (logged < 50 && f.had3d)
                {
                    ++logged;
                    std::fprintf(stderr, "[gs-hw] 3D frame displayed from CPU VRAM: fbp=%u fromRt=%d; targets:%s\n", f.displayFbp,
                                 f.displayFromRt ? 1 : 0, describeTargets().c_str());
                }
                auto tmp = m_dev.createTexture({f.cpuDisplayW, f.cpuDisplayH, rhi::Format::RGBA8, rhi::UsageSampled, "gs cpu display"},
                                               f.cpuDisplay.data(), f.cpuDisplayW * 4u);
                if (tmp)
                    blit(*tmp, {0.0f, 0.0f, 1.0f, 1.0f}, *m_display, 0, 0, w, h, true, true);
            }
            else
            {
                // [gta-recomp] nothing to show: a black frame. Logged - a candidate for the black-flash bug
                static int logged = 0;
                if (logged < 50)
                {
                    ++logged;
                    std::fprintf(stderr, "[gs-hw] display filled black: fbp=%u fromRt=%d %ux%u at %u,%u; targets:%s\n", f.displayFbp,
                                 f.displayFromRt ? 1 : 0, f.displayW, f.displayH, f.displayX, f.displayY, describeTargets().c_str());
                }
                fill(m_display.get(), nullptr, 0, 0, w, h, {0.0f, 0.0f, 0.0f, 1.0f}, 0.0f);
            }
            endPass();
            if (m_targetTrace)
                reportTargets();
        }

        // F12 / PS2X_HW_DUMP: render targets and the display as PPM files.
        void dump()
        {
            endPass();
            std::vector<uint8_t> px;
            for (auto &[fbp, rt] : m_rts)
                dumpTexture(readable(rt, rt.h), "rt_" + std::to_string(fbp));
            if (m_display)
                dumpTexture(*m_display, "display");
        }

        std::string describeTargets() const
        {
            std::string s;
            for (const auto &[fbp, rt] : m_rts)
                s += " " + std::to_string(fbp) + "(" + std::to_string(rt.w) + "x" + std::to_string(rt.h) + ")";
            return s;
        }

    private:
        // [gta-recomp] target pixels per PS2 pixel: the integer internal scale, or for the picture's own targets in the
        // native frame the window's size over 640x448 (setFrameSize)
        struct Scale
        {
            float x = 1.0f, y = 1.0f;
            bool operator==(const Scale &o) const { return x == o.x && y == o.y; }
            bool operator!=(const Scale &o) const { return !(*this == o); }
        };
        struct Rt
        {
            std::unique_ptr<rhi::Texture> color;
            uint32_t w = 0, h = 0; // PS2 pixels
            Scale scale;
            uint32_t samples = 1;                    // [gta-recomp] MSAA (GSHwOptions::msaa)
            std::unique_ptr<rhi::Texture> resolved;  // multisampled: what reads see (readable)
            bool dirty = false;                      // multisampled: drawn since the last resolve
            uint32_t fbp = 0, tracedWriteEnd = 0;    // [gta-recomp] target diagnostics (guest rows, exclusive)
        };
        struct Depth
        {
            std::unique_ptr<rhi::Texture> tex;
            uint32_t w = 0, h = 0; // PS2 pixels
            Scale scale;
        };

        // [gta-recomp] Only the RHI executor updates these counters. FBP/ZBP are 9-bit GS registers.
        enum class GrowthSource { DrawScissor, ClearScissor, Upload, Post, Copy, Depth };

        struct TargetTrace
        {
            struct Color
            {
                std::array<unsigned, 6> grows{};
                unsigned remembered = 0, drops = 0, dirtyResolves = 0, resolvesCreated = 0;
                unsigned aliases = 0, feedback = 0, unknownReads = 0;
                uint32_t firstW = 0, firstH = 0, firstNewW = 0, firstNewH = 0;
                uint32_t lastOldW = 0, lastOldH = 0, lastW = 0, lastH = 0;
                uint32_t lastRequestW = 0, lastRequestH = 0;
                GrowthSource firstSource = GrowthSource::DrawScissor, lastSource = GrowthSource::DrawScissor;
                uint32_t maxWriteEnd = 0, maxReadEnd = 0, maxReadAfterWriteEnd = 0;
                bool grew = false, touched = false;
            };
            std::array<Color, 512> color{};
            std::map<uint32_t, unsigned> depthGrowth;
            unsigned colorAllocations = 0, spareReuses = 0, spareEvictions = 0;
            unsigned historyCopies = 0;
            uint32_t historyLargestW = 0, historyLargestH = 0;
            uint64_t historyCopyBytes = 0, frameCopyBytes = 0, trailsWriteBackBytes = 0;
            std::chrono::steady_clock::time_point last = ps2x::hostNow();
        };

        static uint64_t targetBytes(const rhi::Texture *texture)
        {
            if (!texture)
                return 0;
            const auto &d = texture->desc();
            // GS RGBA8 and D32F, one level. Excludes private tiling, compression and in-flight retired resources.
            return uint64_t(d.width) * d.height * texture->actualSamples() * 4u;
        }

        void reportTargets()
        {
            auto &trace = *m_targetTrace;
            const auto now = ps2x::hostNow();
            if (now - trace.last < std::chrono::seconds(5))
                return;
            const auto number = [](uint64_t n) { return static_cast<unsigned long long>(n); };
            constexpr const char *source[] = {"draw_scissor", "clear_scissor", "upload", "post", "copy_scissor", "depth"};
            uint64_t colorBytes = 0, depthBytes = 0, resolveBytes = 0, spareBytes = 0;
            for (uint32_t fbp = 0; fbp < trace.color.size(); ++fbp)
            {
                const auto it = m_rts.find(fbp);
                const Rt *rt = it != m_rts.end() ? &it->second : nullptr;
                const auto bytes = targetBytes(rt ? rt->color.get() : nullptr);
                const auto resolved = targetBytes(rt ? rt->resolved.get() : nullptr);
                colorBytes += bytes;
                resolveBytes += resolved;
                const auto &stats = trace.color[fbp];
                if (!stats.touched && !rt)
                    continue;
                const rhi::Texture *t = rt ? rt->color.get() : nullptr;
                std::fprintf(stderr,
                             "[gs-target] fbp=%u guest=%ux%u texels=%ux%u samples=%u color_bytes=%llu resolve_bytes=%llu "
                             "grows_draw=%u grows_clear=%u grows_upload=%u grows_post=%u grows_copy=%u grows_depth=%u remembered=%u "
                             "first=%ux%u>%ux%u/%s last=%ux%u>%ux%u/%s request=%ux%u drops=%u dirty_resolves=%u resolve_allocations=%u "
                             "aliases=%u self_aliases=%u unknown_reads=%u write_end_upper=%u read_end_upper=%u read_after_write_end_upper=%u\n",
                             fbp, rt ? rt->w : 0u, rt ? rt->h : 0u, t ? t->desc().width : 0u, t ? t->desc().height : 0u,
                             t ? t->actualSamples() : 0u, number(bytes), number(resolved), stats.grows[0], stats.grows[1],
                             stats.grows[2], stats.grows[3], stats.grows[4], stats.grows[5], stats.remembered, stats.firstW, stats.firstH,
                             stats.firstNewW, stats.firstNewH, stats.grew ? source[static_cast<size_t>(stats.firstSource)] : "-",
                             stats.lastOldW, stats.lastOldH, stats.lastW, stats.lastH,
                             stats.grew ? source[static_cast<size_t>(stats.lastSource)] : "-", stats.lastRequestW, stats.lastRequestH,
                             stats.drops, stats.dirtyResolves, stats.resolvesCreated, stats.aliases, stats.feedback, stats.unknownReads,
                             stats.maxWriteEnd, stats.maxReadEnd, stats.maxReadAfterWriteEnd);
            }
            for (const auto &[key, depth] : m_depth)
            {
                const auto *t = depth.tex.get();
                const auto bytes = targetBytes(t);
                depthBytes += bytes;
                const auto growth = trace.depthGrowth.find(key);
                std::fprintf(stderr, "[gs-target] depth_key=%08x guest=%ux%u texels=%ux%u samples=%u depth_bytes=%llu grows=%u\n",
                             key, depth.w, depth.h, t ? t->desc().width : 0u, t ? t->desc().height : 0u,
                             t ? t->actualSamples() : 0u, number(bytes), growth != trace.depthGrowth.end() ? growth->second : 0u);
            }
            for (const auto &spare : m_spareTargets)
                spareBytes += targetBytes(spare.get());
            std::fprintf(stderr, "[gs-target] pools color_bytes=%llu depth_bytes=%llu resolve_bytes=%llu spare_bytes=%llu "
                                 "spares=%zu color_allocations=%u spare_reuses=%u spare_evictions=%u\n",
                         number(colorBytes), number(depthBytes), number(resolveBytes), number(spareBytes), m_spareTargets.size(),
                         trace.colorAllocations, trace.spareReuses, trace.spareEvictions);
            uint64_t historyRetained = 0;
            for (const auto &picture : m_blurHistory)
                historyRetained += targetBytes(picture.tex.get());
            std::fprintf(stderr, "[gs-target] effects seconds=%.6f history_copies=%u history_largest=%ux%u history_copy_bytes=%llu "
                                 "frame_copy_bytes=%llu history_retained_bytes=%llu trails_surface_bytes=%llu trails_writeback_bytes=%llu\n",
                         std::chrono::duration<double>(now - trace.last).count(),
                         trace.historyCopies, trace.historyLargestW, trace.historyLargestH, number(trace.historyCopyBytes),
                         number(trace.frameCopyBytes), number(historyRetained), number(targetBytes(m_postTrails.get())),
                         number(trace.trailsWriteBackBytes));
            trace.color.fill({});
            trace.depthGrowth.clear();
            trace.colorAllocations = trace.spareReuses = trace.spareEvictions = 0;
            trace.historyCopies = trace.historyLargestW = trace.historyLargestH = 0;
            trace.historyCopyBytes = trace.frameCopyBytes = trace.trailsWriteBackBytes = 0;
            trace.last = now;
        }

        void traceWrite(Rt &rt, uint32_t end)
        {
            if (!m_targetTrace)
                return;
            auto &stats = m_targetTrace->color[rt.fbp];
            stats.touched = true;
            const uint32_t bound = std::min(rt.h, end);
            stats.maxWriteEnd = std::max(stats.maxWriteEnd, bound);
            rt.tracedWriteEnd = std::max(rt.tracedWriteEnd, bound);
        }

        void traceRead(const Rt &rt, uint32_t end)
        {
            if (!m_targetTrace)
                return;
            auto &stats = m_targetTrace->color[rt.fbp];
            stats.touched = true;
            if (!end)
            {
                ++stats.unknownReads;
                return;
            }
            const uint32_t bound = std::min(rt.h, end);
            stats.maxReadEnd = std::max(stats.maxReadEnd, bound);
            if (rt.tracedWriteEnd)
                stats.maxReadAfterWriteEnd = std::max(stats.maxReadAfterWriteEnd, bound);
        }

        // the picture's targets (640 wide: the drawn frame, the shown copy, the Z buffer) take the native frame's scale;
        // [gta-recomp] so do the targets the game names windowScale (gsHwSetTargetRole: the reflection map), unless the GS
        // bloom draws into the same memory (its look is its 1x buffers). One scale per FBP (the GPU target is one per FBP):
        // the native bloom's write-back into FBP 420 at width 4 takes the reflection map's scale too - by its own width's
        // role it flipped the target between the two scales, a new texture and a rescaling blit each time, several times a
        // frame (PS2X_HW_RT_REUSE=0: by the draw's width as before)
        Scale scaleFor(uint32_t fbp, uint32_t fbw) const
        {
            if (m_frameScale.x > 0.0f && fbw == 10u)
                return m_frameScale;
            static const bool roles = [] {
                const char *e = std::getenv("PS2X_HW_REFLECTION_SCALE");
                return !(e && e[0] == '0');
            }();
            if (m_frameScale.x > 0.0f && roles && (postNative() & 1u))
            {
                if (reuseTargets() ? windowScaleAt(fbp) : [&] {
                        const TargetRole *r = targetRole(fbp, fbw);
                        return r && r->windowScale;
                    }())
                    return m_frameScale;
            }
            return {static_cast<float>(m_scale), static_cast<float>(m_scale)};
        }
        // [gta-recomp] MSAA (GSHwOptions::msaa): the picture's targets and their depth buffers are multisampled; reads
        // of such a target (render-target textures, copies, the display) see a resolved copy, made when it was drawn to
        // since the last read
        uint32_t samplesFor(uint32_t fbw) const { return fbw == 10u ? m_msaa : 1u; }

        rhi::Texture &readable(Rt &rt, uint32_t readEnd = 0)
        {
            traceRead(rt, readEnd);
            if (rt.samples <= 1u)
                return *rt.color;
            const rhi::TextureDesc &cd = rt.color->desc();
            if (!rt.resolved || rt.resolved->desc().width != cd.width || rt.resolved->desc().height != cd.height)
            {
                endPass();
                if (m_targetTrace)
                    ++m_targetTrace->color[rt.fbp].resolvesCreated;
                // [gta-recomp] The first reader needs the entire single-level image. Let a backend
                // allocate and encode that full resolve as one operation before publishing it.
                const rhi::TextureDesc desc{cd.width, cd.height, rhi::Format::RGBA8, rhi::UsageSampled | rhi::UsageRenderTarget,
                                            "gs target resolved"};
                if (auto resolved = m_dev.tryCreateResolvedTexture(desc, *rt.color))
                {
                    rt.resolved = std::move(resolved);
                    rt.dirty = false;
                    if (m_targetTrace)
                        ++m_targetTrace->color[rt.fbp].dirtyResolves;
                    return *rt.resolved;
                }
                auto resolved = m_dev.createTexture(desc);
                if (!resolved)
                    throw std::bad_alloc();
                rt.resolved = std::move(resolved);
                rt.dirty = true;
            }
            if (rt.dirty)
            {
                endPass();
                m_dev.resolveTexture(*rt.resolved, *rt.color);
                if (m_targetTrace)
                    ++m_targetTrace->color[rt.fbp].dirtyResolves;
                rt.dirty = false;
            }
            return *rt.resolved;
        }

        // a PS2 coordinate (an edge) in target pixels
        static uint32_t px(float v, float scale) { return static_cast<uint32_t>(std::max(0l, std::lround(v * scale))); }

        void dumpTexture(rhi::Texture &t, const std::string &name)
        {
            const uint32_t w = t.desc().width, h = t.desc().height;
            std::vector<uint8_t> px(size_t(w) * h * 4u);
            if (m_dev.readTexture(t, 0, 0, w, h, px.data()))
                writePpm("hw_" + name + ".ppm", px.data(), w, h);
        }

        void endPass()
        {
            if (m_inPass)
                m_dev.endPass();
            m_inPass = false;
            m_passColor = m_passDepth = nullptr;
        }

        // color null + depth: depth only
        void bindPass(rhi::Texture *color, rhi::Texture *depth)
        {
            if (m_inPass && color == m_passColor && depth == m_passDepth)
                return;
            endPass();
            rhi::PassDesc p;
            p.color = color;
            p.depth = depth;
            p.depthOnly = color == nullptr;
            m_dev.beginPass(p);
            m_inPass = true;
            m_passColor = color;
            m_passDepth = depth;
        }

        static void ndcRect(float x, float y, float w, float h, float targetW, float targetH, float out[4])
        {
            out[0] = x / targetW * 2.0f - 1.0f;
            out[1] = 1.0f - y / targetH * 2.0f;
            out[2] = (x + w) / targetW * 2.0f - 1.0f;
            out[3] = 1.0f - (y + h) / targetH * 2.0f;
        }

        // src (uv rect, 0..1) -> dst pixel rect, point or bilinear; opaque: alpha written as 1
        void blit(rhi::Texture &src, std::array<float, 4> uv, rhi::Texture &dst, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  bool linear, bool opaque)
        {
            bindPass(&dst, nullptr);
            QuadConstants q{};
            ndcRect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h),
                    static_cast<float>(dst.desc().width), static_cast<float>(dst.desc().height), q.rect);
            std::memcpy(q.uvRect, uv.data(), sizeof(q.uvRect));
            q.params[1] = opaque ? 1.0f : 0.0f;
            m_dev.setScissor(0, 0, static_cast<int>(dst.desc().width), static_cast<int>(dst.desc().height));
            m_dev.setPipeline(*m_blit);
            m_dev.updateBuffer(*m_quadCb, &q, sizeof(q));
            m_dev.setConstants(0, *m_quadCb);
            m_dev.setTexture(0, &src, linear ? m_linear.get() : m_point.get());
            m_dev.draw(4);
            m_dev.setTexture(0, nullptr, nullptr);
        }

        // solid colour into `color`, or a depth value into `depth` (depth-only), inside a pixel rect
        void fill(rhi::Texture *color, rhi::Texture *depth, uint32_t x, uint32_t y, uint32_t w, uint32_t h, std::array<float, 4> rgba,
                  float depthValue)
        {
            rhi::Texture *target = color ? color : depth;
            bindPass(color, color ? nullptr : depth);
            const int tw = static_cast<int>(target->desc().width), th = static_cast<int>(target->desc().height);
            const int x0 = std::min<int>(static_cast<int>(x), tw), y0 = std::min<int>(static_cast<int>(y), th);
            m_dev.setScissor(x0, y0, std::min<int>(static_cast<int>(w), tw - x0), std::min<int>(static_cast<int>(h), th - y0));
            QuadConstants q{};
            q.rect[0] = -1.0f; q.rect[1] = 1.0f; q.rect[2] = 1.0f; q.rect[3] = -1.0f;
            std::memcpy(q.color, rgba.data(), sizeof(q.color));
            q.params[0] = depthValue;
            m_dev.setPipeline(color ? *m_fillColor : *m_fillDepth);
            m_dev.updateBuffer(*m_quadCb, &q, sizeof(q));
            m_dev.setConstants(0, *m_quadCb);
            m_dev.draw(4);
        }

        std::unique_ptr<rhi::Texture> makeTarget(uint32_t w, uint32_t h, bool depth, Scale s, uint32_t samples = 1)
        {
            rhi::TextureDesc d;
            d.samples = samples;
            d.width = std::max(1u, px(static_cast<float>(w), s.x));
            d.height = std::max(1u, px(static_cast<float>(h), s.y));
            d.format = depth ? rhi::Format::D32F : rhi::Format::RGBA8;
            d.usage = depth ? rhi::UsageDepth : (rhi::UsageRenderTarget | rhi::UsageSampled);
            // [gta-recomp] Both new and recycled targets get the full attachment clear below.
            d.usage |= rhi::UsageClearOnFirstPass;
            d.name = depth ? "gs depth" : "gs target";
            // [gta-recomp] a colour target of this size given back by a drop or a growth (spareTarget), cleared below like
            // a new one: VCS drops its effect buffers every frame (a CLUT uploaded into them), and each re-creation was a
            // new texture of up to 1536x1536 at 3x
            std::unique_ptr<rhi::Texture> t;
            if (!depth && reuseTargets())
                for (auto it = m_spareTargets.begin(); it != m_spareTargets.end(); ++it)
                {
                    const rhi::TextureDesc &sd = (*it)->desc();
                    if (sd.width == d.width && sd.height == d.height && sd.samples == d.samples)
                    {
                        t = std::move(*it);
                        m_spareTargets.erase(it);
                        if (m_targetTrace)
                            ++m_targetTrace->spareReuses;
                        break;
                    }
                }
            if (!t)
            {
                t = m_dev.createTexture(d);
                if (m_targetTrace && !depth && t)
                    ++m_targetTrace->colorAllocations;
            }
            endPass();
            rhi::PassDesc p;
            p.name = "gs target clear";
            if (depth)
            {
                p.depth = t.get();
                p.depthOnly = true;
                p.clearDepth = true;
                p.clearDepthValue = 0.0f;
            }
            else
            {
                p.color = t.get();
                p.clearColor = true;
                p.clearRgba[3] = 0.0f;
            }
            m_dev.beginPass(p);
            m_dev.endPass();
            return t;
        }

        // grows the target to at least w x h (PS2 pixels) at scale s, keeping its contents (rescaled when s changed:
        // the native frame follows the window)
        void growRt(Rt &rt, uint32_t w, uint32_t h, Scale s, uint32_t samples, GrowthSource source)
        {
            if (rt.color && rt.w >= w && rt.h >= h && rt.scale == s && rt.samples == samples)
                return;
            Rt grown;
            grown.w = std::max(rt.w, w);
            grown.h = std::max(rt.h, h);
            grown.scale = s;
            grown.samples = samples;
            grown.fbp = rt.fbp;
            grown.tracedWriteEnd = rt.tracedWriteEnd;
            if (m_targetTrace)
            {
                auto &stats = m_targetTrace->color[rt.fbp];
                ++stats.grows[static_cast<size_t>(source)];
                if (!stats.grew)
                {
                    stats.firstW = rt.w;
                    stats.firstH = rt.h;
                    stats.firstNewW = grown.w;
                    stats.firstNewH = grown.h;
                    stats.firstSource = source;
                }
                stats.lastOldW = rt.w;
                stats.lastOldH = rt.h;
                stats.lastW = grown.w;
                stats.lastH = grown.h;
                stats.lastSource = source;
                stats.lastRequestW = w;
                stats.lastRequestH = h;
                stats.touched = stats.grew = true;
            }
            grown.color = makeTarget(grown.w, grown.h, false, s, samples);
            grown.dirty = true;
            if (rt.color && rt.scale == s && rt.samples == 1u && samples == 1u)
            {
                traceRead(rt, rt.h);
                m_dev.copyTexture(*grown.color, 0, 0, *rt.color, 0, 0, rt.color->desc().width, rt.color->desc().height);
            }
            else if (rt.color)
            {
                const uint32_t ow = rt.color->desc().width, oh = rt.color->desc().height;
                rhi::Texture &old = readable(rt, rt.h);
                const bool same = rt.scale == s;
                blit(old, {0.0f, 0.0f, 1.0f, 1.0f}, *grown.color, 0, 0, same ? ow : px(static_cast<float>(rt.w), s.x),
                     same ? oh : px(static_cast<float>(rt.h), s.y), !same, false);
            }
            spareTarget(std::move(rt.color)); // [gta-recomp] its texture for the next target of its size
            rt = std::move(grown);
        }

        Rt &rtFor(uint32_t fbp, uint32_t fbw, uint32_t minH, GrowthSource source)
        {
            Rt &rt = m_rts[fbp];
            uint32_t w = std::max<uint32_t>(fbw, 1u) * 64u, h = std::max<uint32_t>(minH, 512u);
            const Scale s = scaleFor(fbp, fbw);
            // [gta-recomp] re-made after a drop: at the size it had (the frame grows it there anyway, a copy at each step)
            if (!rt.color)
            {
                rt.fbp = fbp;
                if (reuseTargets())
                    if (auto it = m_droppedSize.find(fbp); it != m_droppedSize.end() && it->second.scale == s)
                    {
                        if (m_targetTrace && (it->second.w > w || it->second.h > h))
                            ++m_targetTrace->color[fbp].remembered;
                        w = std::max(w, it->second.w);
                        h = std::max(h, it->second.h);
                    }
            }
            growRt(rt, w, h, s, samplesFor(fbw), source);
            return rt;
        }

        // [gta-recomp] a colour target no longer used (dropped, outgrown) kept for makeTarget; a few, the oldest let go
        void spareTarget(std::unique_ptr<rhi::Texture> t)
        {
            if (!t || !reuseTargets() || t->desc().format != rhi::Format::RGBA8)
                return;
            m_spareTargets.push_back(std::move(t));
            if (m_spareTargets.size() > 8u)
            {
                m_spareTargets.erase(m_spareTargets.begin());
                if (m_targetTrace)
                    ++m_targetTrace->spareEvictions;
            }
        }

        // [gta-recomp] a dropped target: its texture kept for reuse, its size remembered for its re-creation
        void dropRt(uint32_t fbp)
        {
            auto it = m_rts.find(fbp);
            if (it == m_rts.end())
                return;
            if (m_targetTrace)
            {
                auto &stats = m_targetTrace->color[fbp];
                stats.touched = true;
                ++stats.drops;
            }
            if (it->second.color)
                m_droppedSize[fbp] = {it->second.w, it->second.h, it->second.scale};
            spareTarget(std::move(it->second.color));
            m_rts.erase(it);
        }

        // grows (recreated, cleared to 0) to at least w x h at scale s; one depth buffer per scale (the picture's
        // targets and the effect buffers may share a Z address at different scales)
        Depth &depthFor(uint32_t zbp, uint32_t w, uint32_t h, Scale s, uint32_t samples)
        {
            const bool frame = m_frameScale.x > 0.0f && s == m_frameScale;
            const uint32_t key = zbp | (frame ? 0x80000000u : 0u) | (samples > 1u ? 0x40000000u : 0u);
            Depth &d = m_depth[key];
            if (d.tex && d.w >= w && d.h >= h && d.scale == s)
                return d;
            d.w = std::max(d.w, w);
            d.h = std::max(d.h, h);
            d.scale = s;
            d.tex = makeTarget(d.w, d.h, true, s, samples);
            if (m_targetTrace)
                ++m_targetTrace->depthGrowth[key];
            return d;
        }

        void rtUpload(const RtUpload &u)
        {
            Rt &rt = rtFor(u.fbp, u.fbw, u.y + u.h, GrowthSource::Upload);
            rt.dirty = true;
            // uploaded at 1x, then drawn into the target at its scale
            auto tmp = m_dev.createTexture({u.w, u.h, rhi::Format::RGBA8, rhi::UsageSampled, "gs rt upload"}, u.pixels.data(), u.w * 4u);
            const Scale s = rt.scale;
            const uint32_t x0 = px(static_cast<float>(u.x), s.x), y0 = px(static_cast<float>(u.y), s.y);
            if (tmp)
            {
                traceWrite(rt, u.y + u.h);
                blit(*tmp, {0.0f, 0.0f, 1.0f, 1.0f}, *rt.color, x0, y0, px(static_cast<float>(u.x + u.w), s.x) - x0,
                     px(static_cast<float>(u.y + u.h), s.y) - y0, false, false);
            }
        }

        void clear(const ClearCmd &cl)
        {
            Rt &rt = rtFor(cl.s.fbp, cl.s.fbw, cl.s.scy1 + 1u, GrowthSource::ClearScissor);
            rt.dirty = true;
            traceWrite(rt, cl.s.scy1 + 1u);
            const std::array<float, 4> rgba = {(cl.rgba & 0xFF) / 255.0f, ((cl.rgba >> 8) & 0xFF) / 255.0f, ((cl.rgba >> 16) & 0xFF) / 255.0f,
                                               ((cl.rgba >> 24) & 0xFF) / 255.0f};
            const Scale s = rt.scale;
            const uint32_t x0 = px(cl.s.scx0, s.x), y0 = px(cl.s.scy0, s.y);
            fill(rt.color.get(), nullptr, x0, y0, px(cl.s.scx1 + 1.0f, s.x) - x0, px(cl.s.scy1 + 1.0f, s.y) - y0, rgba, 0.0f);
        }

        void depthFill(const DepthFillCmd &f, bool log)
        {
            for (auto &[key, d] : m_depth) // created (cleared) on first use
            {
                if ((key & 0x3FFFFFFFu) != f.zbp || !d.tex)
                    continue;
                const uint32_t y0 = px(static_cast<float>(f.y0), d.scale.y);
                fill(nullptr, d.tex.get(), 0, y0, px(static_cast<float>(f.width), d.scale.x), px(static_cast<float>(f.y1), d.scale.y) - y0,
                     {0, 0, 0, 0}, f.value);
            }
            if (log)
                std::fprintf(stderr, "[draw] depth fill zbp=%u rows %u..%u width %u value %.6f\n", f.zbp, f.y0, f.y1, f.width, f.value);
        }

        // [gta-recomp] The pixel shader variant for a draw's texture read (gs_draw.hlsl SAMPLE_MODE), from the constants the
        // full shader branches on - the same path, so the same pixels; only the path's code, so fewer registers.
        // PS2X_HW_SPECIALISE=0: the full shader for every draw but the Gather ones (as before 2026-10-30)
        static uint8_t drawSampleMode(const DrawConstants &c)
        {
            static const bool specialise = [] {
                const char *e = std::getenv("PS2X_HW_SPECIALISE");
                return !(e && e[0] == '0');
            }();
            const int linear = c.linearIipFgeAte[0];
            if (linear == 3)
                return 5;                   // Gather
            if (linear == 5)
                return 0;                   // [gta-recomp] Sharp HUD (sampleUpscaled): the full shader has it
            if (!specialise || linear == 4) // PS2X_HW_GATHER=verify needs the full shader
                return 0;
            if (c.tmeTfxTccFst[0] != 1)
                return 1;                   // no texture
            if (c.atstArefAfailRt[3] == 2)
                return 6;                   // a render target 1:1 at full resolution
            if (c.atstArefAfailRt[3] == 3)
                return 0;                   // [gta-recomp] a filtered copy (sampleRtFiltered): the full shader has it
            if (linear == 2)
                return 4;                   // the hardware sampler
            return linear == 0 ? 2 : 3;     // nearest / the GS's bilinear by four loads
        }

        // [gta-recomp] Does the GS pixel shader write the depth (SV_Depth)? A shader depth turns early depth rejection off:
        // every hidden pixel of the city's overdraw shaded and textured (on the laptop's HD 520 ~1.8 of ~10.7 ms of the
        // frame, PERFORMANCE.md 26). D3D / Vulkan take the 0..1 depth as given, so the rasterised value is the shader's
        // (the explicit write was GL's: its NDC lost the precision). PS2X_HW_SHADER_DEPTH=1 forces it; unset: off with
        // every backend. [gta-recomp] D3D11 too since 2026-11-04 (issue 4): on AMD (RX 6600, a Radeon iGPU) fire and
        // explosions - recorded sprites, depth tested against the native world - were hidden by everything but the
        // sky, as if their exported depth lost to any written one; NVIDIA and WARP drew them. The rasterised depth is
        // the plain path every driver takes, and better defined where the hardware clips a native triangle (its
        // noperspective depth attribute at the new vertices is the driver's choice)
        bool shaderDepth() const
        {
            static const int forced = [] {
                const char *e = std::getenv("PS2X_HW_SHADER_DEPTH");
                return e && *e ? (*e == '0' ? 0 : 1) : -1;
            }();
            return forced == 1;
        }

        rhi::Pipeline &drawPipeline(const GsBlend &b, uint8_t mask, bool depthTest, uint32_t ztst, bool zwrite, uint8_t mode,
                                    uint8_t sample = 0)
        {
            const bool dual = b.enable && (b.src == rhi::BlendFactor::Src1Alpha || b.src == rhi::BlendFactor::InvSrc1Alpha ||
                                           b.dst == rhi::BlendFactor::Src1Alpha || b.dst == rhi::BlendFactor::InvSrc1Alpha);
            const uint32_t key = (b.enable ? 1u : 0u) | (static_cast<uint32_t>(b.src) << 1) | (static_cast<uint32_t>(b.dst) << 5) |
                                 (static_cast<uint32_t>(b.op) << 9) | (uint32_t(mask & 0xF) << 12) | ((depthTest ? 1u : 0u) << 16) |
                                 ((ztst & 3u) << 17) | ((zwrite ? 1u : 0u) << 19) | (uint32_t(mode & 7u) << 20) | ((dual ? 1u : 0u) << 23) |
                                 (uint32_t(sample & 7u) << 24);
            std::unique_ptr<rhi::Pipeline> &p = m_drawPipelines[key];
            if (!p)
            {
                const render::GsShaders &sh = render::gsShaders(m_dev.backend()); // [gta-recomp] the device's backend (DXBC / SPIR-V)
                rhi::PipelineDesc d;
                // [gta-recomp] the pixel shader built for the draw's texture read (drawSampleMode)
                // [gta-recomp] ... and without the depth output where the rasterised depth does (shaderDepth)
                d.pixel = (shaderDepth() ? sh.drawPS : sh.drawPSNoDepth)[sample < render::GsShaders::kSampleModes ? sample : 0][dual ? 1 : 0];
                if (mode == 4)
                {
                    // [gta-recomp] native VCS lit model (GSNativeDraw::VcsLit): skinned on the CPU, lit / transformed here
                    d.vertex = sh.litVS;
                    d.attributes = {
                        {"POSITION", 0, rhi::VertexFormat::Float3, 0},
                        {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12},
                        {"NORMAL", 0, rhi::VertexFormat::Float3, 24},
                    };
                    d.stride = 48;
                    d.topology = rhi::Topology::TriangleStrip;
                    d.depthClip = false;
                }
                else if (mode == 3)
                {
                    // [gta-recomp] native VCS world draw (GSNativeDraw::VcsWorld): 32-byte vertices, transformed on the GPU
                    d.vertex = sh.worldVS;
                    d.attributes = {
                        {"POSITION", 0, rhi::VertexFormat::Float3, 0},
                        {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12},
                        {"COLOR", 0, rhi::VertexFormat::UInt1, 24},
                    };
                    d.stride = 32;
                    d.topology = rhi::Topology::TriangleStrip;
                    d.depthClip = false; // the PS2 clip planes come as clip distances
                }
                else
                {
                    d.vertex = sh.drawVS;
                    d.attributes = {
                        {"POSITION", 0, rhi::VertexFormat::Float3, static_cast<uint32_t>(offsetof(HwVertex, x))},
                        {"TEXCOORD", 0, rhi::VertexFormat::Float3, static_cast<uint32_t>(offsetof(HwVertex, s))},
                        {"COLOR", 0, rhi::VertexFormat::UByte4Norm, static_cast<uint32_t>(offsetof(HwVertex, r))},
                        {"TEXCOORD", 1, rhi::VertexFormat::Float1, static_cast<uint32_t>(offsetof(HwVertex, fog))},
                    };
                    d.stride = sizeof(HwVertex);
                    d.topology = mode == 1 ? rhi::Topology::Lines : mode == 2 ? rhi::Topology::Points : rhi::Topology::Triangles;
                }
                d.blend.enable = b.enable;
                d.blend.srcColor = b.src;
                d.blend.dstColor = b.dst;
                d.blend.colorOp = b.op;
                d.blend.srcAlpha = rhi::BlendFactor::One;
                d.blend.dstAlpha = rhi::BlendFactor::Zero;
                d.blend.writeMask = mask;
                d.depth.test = depthTest;
                d.depth.write = depthTest && zwrite;
                d.depth.func = ztst == 1 ? rhi::Compare::Always : ztst == 2 ? rhi::Compare::GreaterEqual : rhi::Compare::Greater;
                d.name = "gs draw";
                const auto made = ps2x::hostNow();
                p = m_dev.createPipeline(d);
                // [gta-recomp] PS2X_HW_LOG_PIPELINES=1: each draw pipeline as it is made, with the time it took (a first
                // use mid-game is a main-thread stall)
                static const bool logPipelines = std::getenv("PS2X_HW_LOG_PIPELINES") != nullptr;
                if (logPipelines)
                    std::fprintf(stderr, "[gs-hw] pipeline %08x (sample %u, mode %u) made in %.2f ms, %zu so far\n", key, sample, mode,
                                 std::chrono::duration<double, std::milli>(ps2x::hostNow() - made).count(),
                                 m_drawPipelines.size());
            }
            return *p;
        }

        // [gta-recomp] Native HUD layer (gsHwSetHudLayer): per frame buffer, the HUD primitives of the latest frame drawn
        // into it, drawn over the displayed picture at its output size (composeDisplay). Any other drawing into the
        // buffer is the next frame's scene: the layer is stale, and the next HUD draw starts it afresh.
        struct HudLayer
        {
            std::vector<HwVertex> vertices;
            std::vector<DrawCmd> draws;
            bool stale = false;  // the buffer has new drawing: this HUD is gone
            bool closed = false; // copied out as a finished frame: still shown from the copy, the next HUD replaces it
        };
        struct LayerTarget // where draw() puts a HUD layer draw, or a native post-effect pass (see nativePost)
        {
            rhi::Texture *color = nullptr, *depth = nullptr; // null color: the draw's own render target
            float scaleX = 1.0f, scaleY = 1.0f; // target pixels per PS2 pixel
            int originX = 0, originY = 0;       // the PS2 pixel at the target's top-left (vertices come shifted by it)
            float scissorScaleX = 1.0f;         // the draw's scissor x in target units (a widened native buffer)
            float squeezePivot = 0.0f, squeeze = 1.0f; // a HUD layer draw's widescreen squeeze (DrawCmd::hudSqueeze)
            bool opaque = true;                 // alpha not written (the shown picture)
            rhi::Texture *texture = nullptr;    // read instead of the draw's texture, as a plain texture
            rhi::Texture *rtTexture = nullptr;  // read instead of render target s.rtFbp, as it (same scale): blurHistoryPick
            rhi::Buffer *vertices = nullptr;    // null: the HUD layer's
            bool hud = false;                   // [gta-recomp] a HUD layer draw (Sharp HUD: gsHwSetHudUpscale)
        };

        // A HUD draw into its layer. Textured quads (two triangles over one rectangle of a clamped texture) sample only
        // the texels inside their own rectangle (REGION_CLAMP): the HUD's fonts and icons are atlases with cells side by
        // side, and drawn larger than the PS2's 640x448 the pixels along a quad's edge sample within half a texel of
        // the cell border, where bilinear filtering pulls in the next cell's outline (lines under the clock's digits,
        // beside its colon). At 640x448 the PS2's samples stay further inside.
        void appendHudDraw(HudLayer &layer, const Frame &f, const DrawCmd &d)
        {
            const HwVertex *v = f.vertices.data() + d.first;
            const bool clampable = d.s.tme && !d.s.texIsRt && d.s.mode == 0 && d.s.wms == 1u && d.s.wmt == 1u && d.s.tw && d.s.th;
            auto add = [&](const HwState &s, const HwVertex *from, uint32_t count) {
                const size_t start = layer.vertices.size();
                layer.vertices.insert(layer.vertices.end(), from, from + count);
                const uint32_t kept = snapToPixels(layer.vertices, start, s.mode);
                layer.vertices.resize(start + kept);
                if (!kept)
                    return;
                const float squeeze = f.shown != 0 ? d.hudSqueeze : 1.0f; // [gta-recomp] a frame shown at 4:3: none
                if (squeeze != 1.0f)
                {
                    // widescreen: squeezed after the snap, so the pieces keep the 4:3 picture's pixel edges (the
                    // radar's mask and scissor meet), in the GS pixel-centre coordinates the scissor uses too (draw)
                    const float o = pixelCentreOffset();
                    for (size_t k = start; k < layer.vertices.size(); ++k)
                        layer.vertices[k].x = d.hudPivot + (layer.vertices[k].x + o - d.hudPivot) * squeeze - o;
                }
                const DrawCmd &last = layer.draws.empty() ? d : layer.draws.back();
                if (!layer.draws.empty() && std::memcmp(&last.s, &s, sizeof(HwState)) == 0 && last.hudPivot == d.hudPivot &&
                    last.hudSqueeze == squeeze && last.first + last.count == start)
                    layer.draws.back().count += kept;
                else
                    layer.draws.push_back({s, static_cast<uint32_t>(start), kept, d.source, d.hudPivot, squeeze});
            };
            if (!clampable)
            {
                add(d.s, v, d.count);
                return;
            }
            const float su = d.s.fst ? 1.0f : static_cast<float>(d.s.tw), sv = d.s.fst ? 1.0f : static_cast<float>(d.s.th);
            uint32_t i = 0;
            for (; i + 6u <= d.count; i += 6u)
            {
                // a quad: both triangles cover the same position and texel rectangle, no perspective
                float b[2][8];
                bool ok = true;
                for (int tri = 0; tri < 2 && ok; ++tri)
                {
                    float *r = b[tri];
                    r[0] = r[2] = r[4] = r[6] = 1e30f;
                    r[1] = r[3] = r[5] = r[7] = -1e30f;
                    for (int k = 0; k < 3; ++k)
                    {
                        const HwVertex &p = v[i + tri * 3 + k];
                        if (!d.s.fst && p.q != 1.0f)
                            ok = false;
                        const float vals[4] = {p.x, p.y, p.s * su, p.t * sv};
                        for (int c = 0; c < 4; ++c)
                        {
                            r[2 * c] = std::min(r[2 * c], vals[c]);
                            r[2 * c + 1] = std::max(r[2 * c + 1], vals[c]);
                        }
                    }
                }
                if (ok)
                    for (int c = 0; c < 8; ++c)
                        ok = ok && b[0][c] == b[1][c];
                if (!ok)
                {
                    add(d.s, v + i, 6u);
                    continue;
                }
                // texels whose centres lie inside the rectangle
                auto range = [](float lo, float hi, uint16_t size, uint16_t &mn, uint16_t &mx) {
                    int a = static_cast<int>(std::ceil(lo - 0.5f)), z = static_cast<int>(std::floor(hi - 0.5f));
                    if (a > z)
                        a = z = static_cast<int>(std::floor((lo + hi) * 0.5f));
                    mn = static_cast<uint16_t>(std::clamp(a, 0, size - 1));
                    mx = static_cast<uint16_t>(std::clamp(z, 0, size - 1));
                };
                HwState s = d.s;
                s.wms = s.wmt = 2u; // REGION_CLAMP
                range(b[0][4], b[0][5], s.tw, s.minu, s.maxu);
                range(b[0][6], b[0][7], s.th, s.minv, s.maxv);
                add(s, v + i, 6u);
            }
            if (i < d.count)
                add(d.s, v + i, d.count - i);
        }

        // The PS2 at 640x448 covers whole pixels: pixel X is drawn when its centre X + 0.5 is inside. Drawn larger, the
        // fraction of a pixel between an edge and the next pixel boundary gets pixels of its own, and the HUD's pieces
        // stop lining up: the radar map is scissored from pixel 27, the mask that hides its corners starts at x 27.4,
        // and at 1080p the map showed in a line of pixels between them. So the layer's vertices move to the pixel
        // boundaries the PS2's coverage gives (x' = ceil(x - 0.5)), each triangle's other values (STQ, colour, Z, fog)
        // re-evaluated there from the original triangle, so a covered pixel samples what it sampled before. Triangles
        // that cover nothing then are dropped. Returns the vertices kept from `start` on.
        static uint32_t snapToPixels(std::vector<HwVertex> &vs, size_t start, uint8_t mode)
        {
            // the first pixel an edge at x covers is ceil(x) on the GS (its pixels sample at integer positions); the
            // boundary of that pixel's area, in drawing coordinates, is half a pixel before it (pixelCentreOffset)
            const float o = pixelCentreOffset();
            auto snap = [o](float x) { return std::ceil(x - 0.5f + o) - o; };
            const uint32_t count = static_cast<uint32_t>(vs.size() - start);
            if (mode != 0 || count % 3u != 0u)
            {
                for (size_t i = start; i < vs.size(); ++i)
                {
                    vs[i].x = snap(vs[i].x);
                    vs[i].y = snap(vs[i].y);
                }
                return count;
            }
            size_t out = start;
            for (size_t i = start; i + 3 <= vs.size(); i += 3)
            {
                const HwVertex t[3] = {vs[i], vs[i + 1], vs[i + 2]};
                const double area = (double(t[1].x) - t[0].x) * (double(t[2].y) - t[0].y) - (double(t[2].x) - t[0].x) * (double(t[1].y) - t[0].y);
                float sx[3], sy[3];
                for (int k = 0; k < 3; ++k)
                {
                    sx[k] = snap(t[k].x);
                    sy[k] = snap(t[k].y);
                }
                const double snappedArea = (double(sx[1]) - sx[0]) * (double(sy[2]) - sy[0]) - (double(sx[2]) - sx[0]) * (double(sy[1]) - sy[0]);
                if (std::fabs(area) < 1e-6 || snappedArea == 0.0)
                    continue; // covers no pixel
                for (int k = 0; k < 3; ++k)
                {
                    // barycentric coordinates of the snapped position in the original triangle
                    const double px = sx[k] - t[0].x, py = sy[k] - t[0].y;
                    const double l1 = (px * (double(t[2].y) - t[0].y) - py * (double(t[2].x) - t[0].x)) / area;
                    const double l2 = (py * (double(t[1].x) - t[0].x) - px * (double(t[1].y) - t[0].y)) / area;
                    const double l0 = 1.0 - l1 - l2;
                    auto lerp3 = [&](float a, float b, float c) { return static_cast<float>(l0 * a + l1 * b + l2 * c); };
                    auto lerpByte = [&](uint8_t a, uint8_t b, uint8_t c) {
                        return static_cast<uint8_t>(std::clamp(std::lround(l0 * a + l1 * b + l2 * c), 0l, 255l));
                    };
                    HwVertex v = t[k];
                    v.x = sx[k];
                    v.y = sy[k];
                    v.z = std::clamp(lerp3(t[0].z, t[1].z, t[2].z), 0.0f, 1.0f);
                    v.s = lerp3(t[0].s, t[1].s, t[2].s);
                    v.t = lerp3(t[0].t, t[1].t, t[2].t);
                    v.q = lerp3(t[0].q, t[1].q, t[2].q);
                    v.r = lerpByte(t[0].r, t[1].r, t[2].r);
                    v.g = lerpByte(t[0].g, t[1].g, t[2].g);
                    v.b = lerpByte(t[0].b, t[1].b, t[2].b);
                    v.a = lerpByte(t[0].a, t[1].a, t[2].a);
                    v.fog = std::clamp(lerp3(t[0].fog, t[1].fog, t[2].fog), 0.0f, 1.0f);
                    vs[out + k] = v;
                }
                out += 3;
            }
            return static_cast<uint32_t>(out - start);
        }

        static float pixelCentreOffset() { return gsPixelCentreOffset(); }

        // ---- [gta-recomp] Native post effects (docs/NATIVE_RENDERER.md "Post effects") ----------------------------
        // VCS's bloom and trails are chains of draws through effect buffers inside VRAM (bloom: 256x256 at FBP 420 /
        // 452, trails: 512x512 at FBP 384; game-internals.md 6g). Recognised here, they run against buffers of our own
        // instead, with the same draws, shaders and blend states - so at 4:3 the result is the emulation's - and the
        // buffers widened by the display's widening w: positions in a buffer scale by w, texture coordinates into it
        // become u + (w - 1) * s * x (s: buffer texels per target unit at 4:3), so the bloom's +-1 texel taps and the
        // trails' warp offsets (in texels) cover the same distance on screen as at 4:3 instead of w times more.
        // PS2X_HW_POSTFX=0: the draws run as recorded; else the letters of those to run natively: b bloom, t trails,
        // c frame copies / motion blur (default all).
        static unsigned postNative() // bit 0 bloom, bit 1 trails, bit 2 frame copies
        {
            static const unsigned on = [] {
                const char *e = std::getenv("PS2X_HW_POSTFX");
                if (!e || !e[0])
                    return 7u;
                if (e[0] == '0')
                    return 0u;
                unsigned m = 0;
                for (const char *p = e; *p; ++p)
                    m |= *p == 'b' ? 1u : *p == 't' ? 2u : *p == 'c' ? 4u : 0u;
                return m;
            }();
            return on;
        }

        static bool blendIs(const HwState &s, unsigned a, unsigned b, unsigned c, unsigned d)
        {
            return s.abe && s.ba == a && s.bb == b && s.bc == c && s.bd == d;
        }

        const DrawCmd *drawAt(const Frame &f, size_t k) const
        {
            return k < f.cmds.size() && f.cmds[k].type == CmdType::Draw ? &f.draws[f.cmds[k].index] : nullptr;
        }

        struct PostItem
        {
            const DrawCmd *d;
            HwState s;              // the draw's state, texture size adjusted for a native buffer it reads
            uint32_t first;         // into m_postVerts
            rhi::Texture *target;   // a native buffer, or null: the draw's own render target
            rhi::Texture *texture;  // a native buffer read instead of the draw's texture, or null
        };

        // Adds a draw to the pass list: its vertices copied into m_postVerts, positions widened when it draws into a
        // native buffer, texture coordinates remapped when it reads one (texWBase: that buffer's width at 4:3).
        // texScale: the native buffer read is that many times its 4:3 PS2 size (its texels per PS2 texel; nativeTrails)
        void postAdd(std::vector<PostItem> &items, const Frame &f, const DrawCmd *d, rhi::Texture *target, rhi::Texture *texture,
                     float w, float texWBase, float texScale = 1.0f)
        {
            PostItem it{d, d->s, static_cast<uint32_t>(m_postVerts.size()), target, texture};
            const float targetUnits = static_cast<float>(d->s.fbw) * 64.0f; // target width at 4:3
            const float slope = texture ? texWBase / targetUnits : 0.0f;
            const float su = d->s.fst ? 1.0f : static_cast<float>(d->s.tw);
            if (texture)
            {
                it.s.tw = static_cast<uint16_t>(texture->desc().width);
                it.s.th = static_cast<uint16_t>(texture->desc().height);
            }
            for (uint32_t i = 0; i < d->count; ++i)
            {
                HwVertex v = f.vertices[d->first + i];
                if (texture)
                {
                    const float u = (v.s / v.q * su + (w - 1.0f) * slope * v.x) * texScale; // texels
                    v.s = d->s.fst ? u : u / static_cast<float>(it.s.tw) * v.q;
                    if (!d->s.fst)
                        v.t = v.t / v.q * static_cast<float>(d->s.th) * texScale / static_cast<float>(it.s.th) * v.q;
                    else
                        v.t *= texScale;
                }
                if (target)
                    v.x *= w;
                m_postVerts.push_back(v);
            }
            items.push_back(it);
        }

        rhi::Texture *postBuffer(std::unique_ptr<rhi::Texture> &t, uint32_t w, uint32_t h, const char *name)
        {
            if (!t || t->desc().width != w || t->desc().height != h)
            {
                endPass();
                t = m_dev.createTexture({w, h, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, name});
            }
            return t.get();
        }

        // targetScale: the native buffers drawn into are that many times their 4:3 PS2 size (nativeTrails)
        void postRun(const std::vector<PostItem> &items, float w, bool log, const char *what, float targetScale = 1.0f)
        {
            const size_t bytes = m_postVerts.size() * sizeof(HwVertex);
            if (!m_postVb || m_postVbCapacity < bytes)
            {
                m_postVbCapacity = std::max<size_t>(bytes + bytes / 2, 64u << 10);
                m_postVb = m_dev.createBuffer({m_postVbCapacity, rhi::BufferUsage::Vertex, true, "gs post vertices"});
            }
            if (!m_postVb)
                return;
            m_dev.updateBuffer(*m_postVb, m_postVerts.data(), bytes);
            m_dev.pushMarker(what);
            for (const PostItem &it : items)
            {
                hudSceneDraw(it.d->s.fbp);
                LayerTarget t;
                t.color = it.target;
                t.scissorScaleX = it.target ? w : 1.0f;
                if (it.target)
                    t.scaleX = t.scaleY = targetScale;
                t.opaque = false;
                t.texture = it.texture;
                t.vertices = m_postVb.get();
                draw(it.s, it.first, it.d->count, nullptr, &t);
            }
            m_dev.popMarker();
            if (log)
                std::fprintf(stderr, "[draw] native %s: %zu draws, widening %.3f\n", what, items.size(), w);
        }

        // what the recorded chain leaves in the effect buffers (VRAM) for later readers: the native buffer, squeezed
        void postWriteBack(rhi::Texture *native, uint32_t fbp, uint32_t fbw, uint32_t w, uint32_t h, uint64_t *writeBytes = nullptr)
        {
            Rt &rt = rtFor(fbp, fbw, h, GrowthSource::Post);
            rt.dirty = true;
            traceWrite(rt, h);
            const uint32_t width = px(static_cast<float>(w), rt.scale.x), height = px(static_cast<float>(h), rt.scale.y);
            if (writeBytes)
                *writeBytes += uint64_t(std::min(width, rt.color->desc().width)) *
                               std::min(height, rt.color->desc().height) * rt.color->actualSamples() * 4u;
            blit(*native, {0.0f, 0.0f, 1.0f, 1.0f}, *rt.color, 0, 0, width, height, false, false);
        }

        size_t nativePost(const Frame &f, size_t ci, bool log)
        {
            const unsigned on = postNative();
            if (on & 1u)
                if (const size_t n = nativeBloom(f, ci, log))
                    return n;
            if (on & 2u)
                if (const size_t n = nativeTrails(f, ci, log))
                    return n;
            return (on & 4u) ? nativeFrameCopy(f, ci, log) : 0u;
        }

        // [gta-recomp] The motion blur ("light trails", game-internals.md 6g) blends the previous shown picture into the
        // new one at FIX 16, once per frame: on the PS2 a ghost one frame - 33 ms - behind. Above 30 fps the same blend
        // per frame put the ghost a few ms behind, inside the object's own edge, and the trails were gone (144 fps: ~5x
        // shorter). The history keeps the finished pictures (each a copy of the frame target taken where the game copies
        // it into the shown buffer) with the time their frame was built; the blend reads the one nearest to a PS2 frame
        // before its own frame instead of the last one. Each kept picture holds its own blend, so the trail is the PS2's
        // at any frame rate: 12.5% at 33 ms, 1.6% at 66 ms. At 30 fps the nearest is the last picture: the shown buffer
        // is read as before. PS2X_HW_BLUR_HISTORY=0: the last picture at any frame rate (before 2026-11-13).
        static bool blurHistoryOn()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_BLUR_HISTORY");
                return !(e && e[0] == '0');
            }();
            return on && !g_reducedPostFx.load(std::memory_order_relaxed); // gsHwSetReducedPostFx: as before
        }
        static constexpr int64_t kPs2FrameNs = 33366667; // NTSC: two fields of 59.94 Hz
        // the motion blur's strength above 30 fps or 1x, over the game's (nativeFrameCopy)
        static float blurStrength()
        {
            static const float k = [] {
                const char *e = std::getenv("PS2X_HW_BLUR_STRENGTH");
                const float v = e && e[0] ? static_cast<float>(std::atof(e)) : 0.75f;
                return std::clamp(v, 0.0f, 2.0f);
            }();
            return k;
        }

        struct BlurPicture
        {
            std::unique_ptr<rhi::Texture> tex;
            int64_t ns = 0; // when the frame that finished this picture was built; 0: free
            Scale scale;
        };

        // the frame target's finished picture (frame `src`, built at m_blurLastNs) kept, at the copy into the shown buffer
        void blurHistoryKeep(const Frame &f, Rt &src, uint32_t srcFbp, uint32_t shownFbp)
        {
            if (!blurHistoryOn() || f.builtNs <= 0)
                return;
            const int64_t pictureNs = m_blurLastNs;
            if (srcFbp != m_blurSrcFbp || shownFbp != m_blurShownFbp)
                for (BlurPicture &p : m_blurHistory) // another pair of buffers: start over
                    p.ns = 0;
            m_blurSrcFbp = srcFbp, m_blurShownFbp = shownFbp, m_blurLastNs = f.builtNs, m_blurShownNs = pictureNs;
            if (pictureNs <= 0)
                return;
            // the slot to fill: a free one, else the oldest. A picture more than a PS2 frame and a quarter older than this
            // one is never the nearest again (the next blends want a PS2 frame before frames newer than this): free
            BlurPicture *slot = nullptr;
            for (BlurPicture &p : m_blurHistory)
            {
                if (p.ns && pictureNs - p.ns > kPs2FrameNs + kPs2FrameNs / 4)
                    p.ns = 0;
                if (!slot || (slot->ns && (!p.ns || p.ns < slot->ns)))
                    slot = &p;
            }
            if (!slot || (slot->ns && m_blurHistory.size() < 24u)) // grows with the frame rate (144 fps: 6-7 in use)
                slot = &m_blurHistory.emplace_back();
            rhi::Texture &from = readable(src, src.h);
            const rhi::TextureDesc &d = from.desc();
            if (!slot->tex || slot->tex->desc().width != d.width || slot->tex->desc().height != d.height)
            {
                endPass();
                slot->tex = m_dev.createTexture({d.width, d.height, rhi::Format::RGBA8, rhi::UsageSampled, "gs blur history"});
                if (!slot->tex)
                {
                    slot->ns = 0;
                    return;
                }
            }
            endPass();
            m_dev.copyTexture(*slot->tex, 0, 0, from, 0, 0, d.width, d.height);
            if (m_targetTrace) // [gta-recomp] count the copy that was requested, including rows beyond the picture
            {
                auto &trace = *m_targetTrace;
                ++trace.historyCopies;
                trace.historyCopyBytes += uint64_t(d.width) * d.height * 4u;
                if (uint64_t(d.width) * d.height > uint64_t(trace.historyLargestW) * trace.historyLargestH)
                {
                    trace.historyLargestW = d.width;
                    trace.historyLargestH = d.height;
                }
            }
            slot->ns = pictureNs;
            slot->scale = src.scale;
        }

        // the kept picture for the blend of frame f reading the shown buffer: the one finished nearest to a PS2 frame
        // before f; null when that is the newest (the shown buffer holds it) or none fits
        rhi::Texture *blurHistoryPick(const Frame &f, const HwState &s, const Rt &shown)
        {
            if (!blurHistoryOn() || f.builtNs <= 0 || s.rtFbp != m_blurShownFbp || s.fbp != m_blurSrcFbp)
                return nullptr;
            const int64_t want = f.builtNs - kPs2FrameNs;
            const BlurPicture *best = nullptr;
            for (const BlurPicture &p : m_blurHistory)
                if (p.ns && p.tex && p.scale == shown.scale && p.ns < m_blurShownNs &&
                    (!best || std::llabs(p.ns - want) < std::llabs(best->ns - want)))
                    best = &p;
            // the shown buffer holds the picture finished at m_blurShownNs: read it (as before) unless an older one is nearer
            // At 30 fps and a little above (the shown picture 3/4 of a PS2 frame old or more) it is read as before; at a
            // 30 fps cap only a frame that comes early after a hitch (~1%) reads an older picture
            m_blurAgeNs = m_blurShownNs > 0 ? f.builtNs - m_blurShownNs : 0;
            if (!best || m_blurShownNs <= 0 || m_blurAgeNs >= kPs2FrameNs * 3 / 4 ||
                std::llabs(m_blurShownNs - want) <= std::llabs(best->ns - want))
                return nullptr;
            m_blurAgeNs = f.builtNs - best->ns;
            return best->tex.get();
        }

        // every 10 s: the blends, how many read the history, the ghost's mean age (the PS2: 33 ms)
        void blurHistoryStats(bool fromHistory)
        {
            ++m_blurBlends;
            m_blurFromHistory += fromHistory ? 1u : 0u;
            m_blurAgeSumMs += m_blurAgeNs / 1e6;
            const int64_t now = steadyNs();
            if (!m_blurStatsNs)
                m_blurStatsNs = now;
            if (now - m_blurStatsNs < 10'000'000'000ll)
                return;
            std::fprintf(stderr, "[gs-hw] motion blur: %llu blends, %llu from the history (%zu pictures kept), ghost %.1f ms behind\n",
                         (unsigned long long)m_blurBlends, (unsigned long long)m_blurFromHistory, m_blurHistory.size(),
                         m_blurAgeSumMs / static_cast<double>(m_blurBlends));
            m_blurBlends = m_blurFromHistory = 0;
            m_blurAgeSumMs = 0.0;
            m_blurStatsNs = now;
        }

        // Frame copy / motion blur: a full-screen 1:1 read of another 640-wide target, u = x + 0.5 (on the GS an exact
        // copy), which the game draws as 40 strips. A plain copy (the shown buffer) becomes a texture copy; a blended
        // one (motion blur: the previous picture at FIX 16, colour 127/128) one full-screen quad with the draw's state.
        size_t nativeFrameCopy(const Frame &f, size_t ci, bool log)
        {
            const DrawCmd *d = drawAt(f, ci);
            if (!d || d->count < 3u)
                return 0;
            const HwState &s = d->s;
            if (!s.tme || !s.texIsRt || s.rtFull != 1u || !s.fst || s.fbw != 10u || s.rtFbp == s.fbp || s.rtOx || s.rtOy || s.fbmsk ||
                s.mode != 0u || s.scx0 != 0u || s.scy0 != 0u || s.scx1 < 639u || s.scy1 < 447u)
                return 0;
            auto src = m_rts.find(s.rtFbp);
            if (src == m_rts.end() || !src->second.color)
                return 0;
            // the whole screen, texel = position + 0.5
            const HwVertex *v = f.vertices.data() + d->first;
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            bool mapped = true;
            for (uint32_t i = 0; i < d->count && mapped; ++i)
            {
                x0 = std::min(x0, v[i].x), x1 = std::max(x1, v[i].x), y0 = std::min(y0, v[i].y), y1 = std::max(y1, v[i].y);
                mapped = std::fabs(v[i].s - v[i].x - 0.5f) < 0.01f && std::fabs(v[i].t - v[i].y - 0.5f) < 0.01f &&
                         std::memcmp(&v[i].r, &v[0].r, 4) == 0;
            }
            if (!mapped || x0 > 0.0f || y0 > 0.0f || x1 < 640.0f || y1 < 448.0f)
                return 0;
            const bool decal = s.tfx == 1u && s.tcc;
            const bool plain = !s.abe && !s.ate && !s.fge && decal && (!s.zte || (s.ztst == 1u && s.zmsk));
            Rt &dst = rtFor(s.fbp, s.fbw, s.scy1 + 1u, GrowthSource::Copy);
            hudOnDraw(s);
            if (plain)
                blurHistoryKeep(f, src->second, s.rtFbp, s.fbp); // [gta-recomp] the finished picture, for the motion blur
            if (plain && dst.scale == src->second.scale && dst.samples == 1u) // a multisampled copy is drawn (below)
            {
                if (m_targetTrace)
                    ++m_targetTrace->color[s.rtFbp].aliases;
                rhi::Texture &from = readable(src->second, 448u);
                endPass();
                const uint32_t w = std::min(px(640.0f, dst.scale.x), std::min(dst.color->desc().width, from.desc().width));
                const uint32_t h = std::min(px(448.0f, dst.scale.y), std::min(dst.color->desc().height, from.desc().height));
                m_dev.copyTexture(*dst.color, 0, 0, from, 0, 0, w, h);
                if (m_targetTrace) // [gta-recomp] adjacent single-sample display copy of the visible rectangle
                    m_targetTrace->frameCopyBytes += uint64_t(w) * h * 4u;
                dst.dirty = true;
                traceWrite(dst, 448u);
                if (log)
                    std::fprintf(stderr, "[draw] native frame copy %u -> %u\n", s.rtFbp, s.fbp);
                return 1;
            }
            // one quad over the screen with the draw's own state and colour
            m_postVerts.clear();
            const float xs[6] = {0, 640, 0, 640, 640, 0}, ys[6] = {0, 0, 448, 0, 448, 448};
            for (int i = 0; i < 6; ++i)
            {
                HwVertex q = v[0];
                q.x = xs[i], q.y = ys[i], q.s = xs[i] + 0.5f, q.t = ys[i] + 0.5f, q.q = 1.0f;
                m_postVerts.push_back(q);
            }
            const size_t bytes = m_postVerts.size() * sizeof(HwVertex);
            if (!m_postVb || m_postVbCapacity < bytes)
            {
                m_postVbCapacity = std::max<size_t>(bytes + bytes / 2, 64u << 10);
                m_postVb = m_dev.createBuffer({m_postVbCapacity, rhi::BufferUsage::Vertex, true, "gs post vertices"});
            }
            if (!m_postVb)
                return 0;
            m_dev.updateBuffer(*m_postVb, m_postVerts.data(), bytes);
            LayerTarget t;
            t.opaque = false;
            t.vertices = m_postVb.get();
            HwState bs = s;
            if (s.abe)
            {
                t.rtTexture = blurHistoryPick(f, s, src->second); // [gta-recomp] a PS2 frame back, not one frame
                // [gta-recomp] Above the PS2's 30 fps (the history in use) or its resolution, the ghost is a sharp copy
                // over a smooth, sharp picture - at speed it stood out more than the PS2's, whose 640x448 picture and
                // 30 fps judder softened it. There its strength (FIX 16, 12.5%) is scaled by PS2X_HW_BLUR_STRENGTH
                // (default 0.75: FIX 12, ~9.4%; 1 = the PS2's everywhere). At 30 fps and 1x it is the game's own.
                const Scale &sc = src->second.scale;
                if (s.bc == 2u && (t.rtTexture || sc.x > 1.01f || sc.y > 1.01f) && !g_reducedPostFx.load(std::memory_order_relaxed))
                    bs.fix = static_cast<decltype(bs.fix)>(std::lround(static_cast<float>(s.fix) * blurStrength()));
            }
            draw(bs, 0u, 6u, nullptr, &t);
            if (log)
                std::fprintf(stderr, "[draw] native frame %s %u -> %u fix %u%s\n", s.abe ? "blend" : "copy (quad)", s.rtFbp, s.fbp,
                             bs.fix, t.rtTexture ? " (from the blur history)" : "");
            if (s.abe)
                blurHistoryStats(t.rtTexture != nullptr);
            return 1;
        }

        // Bloom: downsample the frame into a 256x256 buffer, subtract a threshold, n passes of a 4-tap cross blur
        // (ping-pong: clear, add the taps), added back into the frame.
        size_t nativeBloom(const Frame &f, size_t ci, bool log)
        {
            const DrawCmd *down = drawAt(f, ci);
            if (!down || !down->s.tme || !down->s.texIsRt || down->s.abe || down->s.fbw != 4u || down->s.rtFbp == down->s.fbp)
                return 0;
            const uint32_t frame = down->s.rtFbp, first = down->s.fbp;
            const DrawCmd *thr = drawAt(f, ci + 1);
            if (!thr || thr->s.fbp != first || thr->s.tme || !blendIs(thr->s, 2u, 0u, 2u, 1u))
                return 0;
            std::vector<std::pair<const DrawCmd *, const DrawCmd *>> passes; // (clear, taps)
            size_t k = ci + 2;
            uint32_t last = first;
            for (;;)
            {
                const DrawCmd *clr = drawAt(f, k), *taps = drawAt(f, k + 1);
                if (!clr || !taps || clr->s.tme || clr->s.fbw != 4u || !blendIs(clr->s, 0u, 2u, 2u, 2u))
                    break;
                if (taps->s.fbp != clr->s.fbp || !taps->s.tme || !taps->s.texIsRt || taps->s.rtFbp != last || !blendIs(taps->s, 0u, 2u, 2u, 1u))
                    break;
                passes.push_back({clr, taps});
                last = clr->s.fbp;
                k += 2;
            }
            const DrawCmd *add = drawAt(f, k);
            if (passes.empty() || !add || add->s.fbp != frame || !add->s.tme || !add->s.texIsRt || add->s.rtFbp != last ||
                !blendIs(add->s, 0u, 2u, 2u, 1u))
                return 0;
            const float w = std::max(1.0f, g_aspectWidening.load(std::memory_order_relaxed));
            const uint32_t bw = static_cast<uint32_t>(std::lround(256.0f * w)), bh = 256u;
            rhi::Texture *bufs[2] = {postBuffer(m_postBloom[0], bw, bh, "gs post bloom 0"), postBuffer(m_postBloom[1], bw, bh, "gs post bloom 1")};
            if (!bufs[0] || !bufs[1])
                return 0;
            const uint32_t other = passes[0].first->s.fbp == first ? passes[0].second->s.rtFbp : passes[0].first->s.fbp;
            auto buf = [&](uint32_t fbp) { return fbp == first ? bufs[0] : bufs[1]; };
            m_postVerts.clear();
            std::vector<PostItem> items;
            postAdd(items, f, down, buf(first), nullptr, w, 0.0f);
            postAdd(items, f, thr, buf(first), nullptr, w, 0.0f);
            for (const auto &[clr, taps] : passes)
            {
                postAdd(items, f, clr, buf(clr->s.fbp), nullptr, w, 0.0f);
                postAdd(items, f, taps, buf(taps->s.fbp), buf(taps->s.rtFbp), w, 256.0f);
            }
            postAdd(items, f, add, nullptr, buf(last), w, 256.0f);
            postRun(items, w, log, "bloom");
            postWriteBack(buf(first), first, 4u, 256u, 256u);
            if (other != first)
                postWriteBack(buf(other), other, 4u, 256u, 256u);
            return k + 1 - ci;
        }

        // Trails: downsample the frame into a 512x512 buffer, blend it back through warped strips (FIX ~8) and add it
        // with a tint.
        size_t nativeTrails(const Frame &f, size_t ci, bool log)
        {
            const DrawCmd *down = drawAt(f, ci);
            if (!down || !down->s.tme || !down->s.texIsRt || down->s.abe || down->s.fbw != 8u || down->s.rtFbp == down->s.fbp)
                return 0;
            const uint32_t frame = down->s.rtFbp, buffer = down->s.fbp;
            auto back = [&](const DrawCmd *d) { return d && d->s.fbp == frame && d->s.tme && d->s.texIsRt && d->s.rtFbp == buffer; };
            const DrawCmd *blend = drawAt(f, ci + 1);
            if (!back(blend) || !blendIs(blend->s, 0u, 1u, 2u, 1u))
                return 0;
            const DrawCmd *tint = drawAt(f, ci + 2);
            if (!back(tint) || !blendIs(tint->s, 0u, 2u, 2u, 1u))
                tint = nullptr;
            { // [gta-recomp] PS2X_HW_SKIP_TRAILS=1 (diagnosis): the effect's draws taken and not drawn
                static const bool skip = [] {
                    const char *e = std::getenv("PS2X_HW_SKIP_TRAILS");
                    return e && e[0] == '1';
                }();
                if (skip)
                    return tint ? 3u : 2u;
            }
            const float w = std::max(1.0f, g_aspectWidening.load(std::memory_order_relaxed));
            const uint32_t th = std::max<uint32_t>(down->s.scy1, 1u);
            // [gta-recomp] The effect buffer at the frame's own resolution (PS2X_HW_TRAILS_SCALE=0: 512 wide, as
            // before). Liberty City Stories blends it back over the whole picture strongly: at 512 wide it put a
            // 640x448-sharp veil over a 1440p frame - the picture looked equally soft at any internal resolution, where
            // an emulator, upscaling every target, stays sharp (the user's report, 2026-11-15). Positions stay in PS2
            // units, so the strips' warp covers the same distance on screen; only the buffer's detail grows.
            static const bool scaled = [] {
                const char *e = std::getenv("PS2X_HW_TRAILS_SCALE");
                return !(e && e[0] == '0');
            }();
            float S = 1.0f;
            if (scaled)
                if (auto src = m_rts.find(down->s.rtFbp); src != m_rts.end())
                    S = std::clamp(src->second.scale.y, 1.0f, 8.0f);
            const uint32_t bw = std::min<uint32_t>(8192u, static_cast<uint32_t>(std::lround(512.0f * w * S)));
            const uint32_t bh = std::min<uint32_t>(8192u, static_cast<uint32_t>(std::lround(static_cast<float>(th) * S)));
            rhi::Texture *t = postBuffer(m_postTrails, bw, bh, "gs post trails");
            if (!t)
                return 0;
            m_postVerts.clear();
            std::vector<PostItem> items;
            postAdd(items, f, down, t, nullptr, w, 0.0f);
            // [gta-recomp] gsHwSetTrailsBlur(false): the warped blend-back left out, the tint kept - Liberty City Stories'
            // softening of the whole picture (its "trails" blend a warped copy of the frame back at a high FIX)
            if (g_trailsBlur.load(std::memory_order_relaxed))
                postAdd(items, f, blend, nullptr, t, w, 512.0f, S);
            if (tint)
                postAdd(items, f, tint, nullptr, t, w, 512.0f, S);
            postRun(items, w, log, "trails", S);
            postWriteBack(t, buffer, 8u, 512u, th, m_targetTrace ? &m_targetTrace->trailsWriteBackBytes : nullptr); // [gta-recomp]
            return tint ? 3u : 2u;
        }

        // the HUD layers' bookkeeping for a draw into the frame's buffers: a new scene makes the target's layer stale; a
        // plain copy of another buffer takes its HUD along (VCS draws into one buffer and copies the finished frame into
        // the displayed one at the start of the next)
        void hudOnDraw(const HwState &ds)
        {
            hudSceneDraw(ds.fbp);
            if (ds.tme && ds.texIsRt && !ds.abe && ds.rtFbp != ds.fbp) // [gta-recomp] a copy takes its picture's shape along
                if (auto it = m_shapeOf.find(ds.rtFbp); it != m_shapeOf.end())
                    m_shapeOf[ds.fbp] = it->second;
            if (ds.tme && ds.texIsRt && !ds.abe && ds.rtFbp != ds.fbp && !m_hud.empty())
                if (auto it = m_hud.find(ds.rtFbp); it != m_hud.end() && !it->second.stale)
                {
                    it->second.closed = true; // the copied frame is finished: the next HUD draw starts afresh
                    HudLayer copy = it->second;
                    copy.closed = false;
                    m_hud[ds.fbp] = std::move(copy);
                }
        }

        void hudSceneDraw(uint32_t fbp)
        {
            m_shapeOf[fbp] = m_execWide; // [gta-recomp] drawn for the executing frame's shape
            if (!m_hud.empty())
                if (auto it = m_hud.find(fbp); it != m_hud.end())
                    it->second.stale = true;
        }

        // the layer over m_display, which shows the buffer from PS2 pixel (displayX, displayY)
        // [gta-recomp] PS2X_HUD_DUMP=<dir>: each game texture the HUD layer draws from, once, as <key>_<w>x<h>.rgba (raw
        // RGBA8, rows top-down) - to match replacement textures to (tools/hud_textures.py). Always true (an && link).
        bool hudDump(uint64_t key, rhi::Texture &src)
        {
            static const char *dir = std::getenv("PS2X_HUD_DUMP");
            if (!dir || !m_hudDumped.insert(key).second)
                return true;
            const uint32_t w = src.desc().width, h = src.desc().height;
            if (!w || !h || w > 1024u || h > 1024u || src.desc().format != rhi::Format::RGBA8)
                return true;
            std::vector<uint32_t> pixels(size_t(w) * h);
            endPass();
            if (!m_dev.readTexture(src, 0, 0, w, h, pixels.data(), w * 4u))
                return true;
            char path[1024];
            std::snprintf(path, sizeof(path), "%s/%016llx_%ux%u.rgba", dir, static_cast<unsigned long long>(key), w, h);
            if (FILE *f = std::fopen(path, "wb"))
            {
                std::fwrite(pixels.data(), 4, pixels.size(), f);
                std::fclose(f);
            }
            return true;
        }

        // [gta-recomp] Sharp HUD / HUD texture pack: the larger copy of a game texture the HUD draws from. The first time:
        // read back from the GPU (a small texture), then on a helper thread the pack's matching image (hudpack::match),
        // else with Sharp HUD hudxbr::apply - the radar's map tiles come as he moves, ~5 ms each and 25 ms for a 256x256
        // at 4x, a hitch each when made on this thread (measured 2026-11-17); until it is done the HUD draws from the
        // original. Null when off, not ready, or nothing for it.
        bool hudUpWait(uint64_t key)
        {
            auto job = m_hudUpJobs.find(key);
            return job != m_hudUpJobs.end() &&
                   job->second.result.wait_for(std::chrono::milliseconds(1000)) == std::future_status::ready;
        }

        rhi::Texture *hudUpscaled(uint64_t key, rhi::Texture &src, bool hud)
        {
            const uint32_t k = static_cast<uint32_t>(g_hudUpscale.load(std::memory_order_relaxed));
            const uint32_t kHere = hud ? k : 1u; // (xBR only for the HUD layer)
            const bool pack = g_hudPackOn.load(std::memory_order_relaxed) && !g_hudPackDir.empty();
            if (k != m_hudUpK || pack != m_hudUpPack)
            {
                m_hudUp.clear();
                m_hudUpJobs.clear(); // (waits for running jobs: a setting change, rare)
                m_hudUpK = k;
                m_hudUpPack = pack;
            }
            if (k <= 1u && !pack)
                return nullptr;
            auto it = m_hudUp.find(key);
            if (it != m_hudUp.end())
                return it->second.get();
            static const bool log = std::getenv("PS2X_HUD_UPSCALE_LOG") != nullptr;
            auto job = m_hudUpJobs.find(key);
            if (job != m_hudUpJobs.end())
            {
                if (job->second.result.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                    return nullptr;
                HudUpJob j = std::move(job->second);
                m_hudUpJobs.erase(job);
                const HudUpResult r = j.result.get();
                std::unique_ptr<rhi::Texture> &made = m_hudUp[key];
                if (r.pixels.empty() || r.pixels.size() != size_t(r.w) * r.h)
                {
                    if (log)
                        std::fprintf(stderr, "[gs-hw] HUD texture %llx %ux%u: kept (%s)\n", static_cast<unsigned long long>(key), j.srcW,
                                     j.srcH, r.what.c_str());
                    return nullptr;
                }
                rhi::TextureDesc d;
                d.width = r.w;
                d.height = r.h;
                d.usage = rhi::UsageSampled;
                d.mipLevels = 1;
                d.name = "gs hud upscaled";
                made = m_dev.createTexture(d, r.pixels.data(), r.w * 4u);
                if (log)
                    std::fprintf(stderr, "[gs-hw] HUD texture %llx %ux%u -> %ux%u %s, ready after %.2f ms\n",
                                 static_cast<unsigned long long>(key), j.srcW, j.srcH, r.w, r.h, r.what.c_str(),
                                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - j.start).count());
                return made.get();
            }
            const uint32_t w = src.desc().width, h = src.desc().height;
            if (!w || !h || w > 1024u || h > 1024u || src.desc().format != rhi::Format::RGBA8 || (kHere <= 1u && !pack))
            {
                m_hudUp[key] = nullptr; // never: drawn from the original
                return nullptr;
            }
            if (rhi::metalThermal::level.load(std::memory_order_relaxed) >= rhi::metalThermal::Level::Fair)
                return nullptr;
            std::vector<uint32_t> pixels(size_t(w) * h);
            endPass();
            if (!m_dev.readTexture(src, 0, 0, w, h, pixels.data(), w * 4u))
            {
                m_hudUp[key] = nullptr;
                return nullptr;
            }
            HudUpJob &j = m_hudUpJobs[key];
            j.srcW = w;
            j.srcH = h;
            j.start = std::chrono::steady_clock::now();
            const std::string dir = pack ? g_hudPackDir : std::string();
            j.result = std::async(std::launch::async, [pixels = std::move(pixels), w, h, k = kHere, dir]() mutable {
                HudUpResult r;
                if (!dir.empty())
                {
                    float err = 0.0f;
                    r.pixels = hudpack::match(dir, pixels, w, h, r.w, r.h, r.what, err);
                    char note[96];
                    std::snprintf(note, sizeof(note), " (pack, score %.2f: a map tile's correlation, else the difference)", err);
                    if (!r.pixels.empty())
                    {
                        r.what = "\"" + r.what + "\"" + note;
                        return r;
                    }
                    r.what = std::string("no pack image") + note;
                }
                if (k > 1u)
                {
                    uint32_t ow = w, oh = h;
                    hudxbr::apply(pixels, ow, oh, k);
                    r.pixels = std::move(pixels);
                    r.w = ow;
                    r.h = oh;
                    r.what = "xBR";
                }
                return r;
            });
            return nullptr;
        }

        void drawHudLayer(const HudLayer &layer, uint32_t displayX, uint32_t displayY)
        {
            const size_t bytes = layer.vertices.size() * sizeof(HwVertex);
            if (!bytes || !m_display)
                return;
            const std::vector<HwVertex> *vertices = &layer.vertices;
            if (displayX || displayY)
            {
                m_hudShifted = layer.vertices;
                for (HwVertex &v : m_hudShifted)
                {
                    v.x -= static_cast<float>(displayX);
                    v.y -= static_cast<float>(displayY);
                }
                vertices = &m_hudShifted;
            }
            if (!m_hudVb || m_hudVbCapacity < bytes)
            {
                m_hudVbCapacity = std::max<size_t>(bytes + bytes / 2, 256u << 10);
                m_hudVb = m_dev.createBuffer({m_hudVbCapacity, rhi::BufferUsage::Vertex, true, "gs hud vertices"});
            }
            if (!m_hudVb)
                return;
            m_dev.updateBuffer(*m_hudVb, vertices->data(), bytes);
            const uint32_t w = m_display->desc().width, h = m_display->desc().height;
            if (!m_hudDepth || m_hudDepth->desc().width != w || m_hudDepth->desc().height != h)
            {
                endPass();
                m_hudDepth = m_dev.createTexture({w, h, rhi::Format::D32F, rhi::UsageDepth, "gs hud depth"});
            }
            if (!m_hudDepth)
                return;
            // the game clears Z to 0 just before its HUD (a full-screen Z-only draw); the HUD's depth tests start there
            fill(nullptr, m_hudDepth.get(), 0, 0, w, h, {0, 0, 0, 0}, 0.0f);
            LayerTarget t;
            t.color = m_display.get();
            t.depth = m_hudDepth.get();
            t.hud = true;
            t.scaleX = static_cast<float>(w) / static_cast<float>(std::max(m_displayW, 1u));
            t.scaleY = static_cast<float>(h) / static_cast<float>(std::max(m_displayH, 1u));
            t.originX = static_cast<int>(displayX);
            t.originY = static_cast<int>(displayY);
            m_dev.pushMarker("gs hud layer");
            for (const DrawCmd &d : layer.draws)
            {
                t.squeezePivot = d.hudPivot;
                t.squeeze = d.hudSqueeze;
                draw(d.s, d.first, d.count, nullptr, &t);
            }
            m_dev.popMarker();
            endPass();
        }

        // [gta-recomp] A constant buffer written only when its contents change: consecutive draws often share them (a
        // model's meshes its world constants, a run of draws its draw state). Each write was a new slice and descriptor
        // push per draw on Vulkan and a Map(DISCARD) on D3D11, and on the GPU a constant reload (PERFORMANCE.md 26).
        // `last` holds what the buffer has now. PS2X_HW_CB_DEDUPE=0: every draw writes, as before; PS2X_HW_CB_LOG=1:
        // writes and skips every 5 s.
        void updateConstants(rhi::Buffer &buffer, const void *data, size_t size, std::vector<uint8_t> &last, int which)
        {
            static const bool dedupe = [] {
                const char *e = std::getenv("PS2X_HW_CB_DEDUPE");
                return !(e && *e == '0');
            }();
            static const bool log = std::getenv("PS2X_HW_CB_LOG") != nullptr;
            const bool same = dedupe && last.size() == size && std::memcmp(last.data(), data, size) == 0;
            if (log)
            {
                static uint64_t n[2][2] = {};
                static auto since = ps2x::hostNow();
                ++n[which][same ? 1 : 0];
                if (ps2x::hostNow() - since > std::chrono::seconds(5))
                {
                    since = ps2x::hostNow();
                    std::fprintf(stderr, "[gs-hw] constants: draw %llu written, %llu skipped; world %llu written, %llu skipped\n",
                                 (unsigned long long)n[0][0], (unsigned long long)n[0][1], (unsigned long long)n[1][0],
                                 (unsigned long long)n[1][1]);
                    std::memset(n, 0, sizeof(n));
                }
            }
            if (same)
                return;
            m_dev.updateBuffer(buffer, data, size);
            last.assign(static_cast<const uint8_t *>(data), static_cast<const uint8_t *>(data) + size);
        }

        void draw(const HwState &s, uint32_t first, uint32_t count, const NativeDrawCmd *native, const LayerTarget *layer = nullptr)
        {
            rhi::Buffer *vertices = layer ? (layer->vertices ? layer->vertices : m_hudVb.get()) : m_vb.get();
            uint32_t vertexOffset = 0;
            if (native && native->transient)
            {
                vertices = m_nativeVb.get();
                vertexOffset = native->transientOffset;
                if (vertices)
                    updateConstants(*m_worldCb, native->constants, sizeof(native->constants), m_worldCbLast, 1);
            }
            else if (native)
            {
                auto mesh = m_meshes.find(native->meshKey);
                vertices = mesh != m_meshes.end() ? mesh->second.get() : nullptr;
                if (vertices)
                    updateConstants(*m_worldCb, native->constants, sizeof(native->constants), m_worldCbLast, 1);
            }
            if (!count || !vertices)
                return;
            // [gta-recomp] ZTST ALWAYS without Z writes needs no depth buffer (the effect buffers carry the frame's ZBP)
            const bool depthOn = s.zte != 0u && !(s.ztst == 1u && s.zmsk);
            rhi::Texture *colorTarget = nullptr, *depthTarget = nullptr;
            Rt *gsTarget = nullptr;
            float targetW = 0.0f, targetH = 0.0f; // PS2 pixels
            Scale targetScale;
            const LayerTarget *target = layer && layer->color ? layer : nullptr; // a target other than the draw's own
            if (target)
            {
                colorTarget = target->color;
                depthTarget = depthOn ? target->depth : nullptr;
                targetW = static_cast<float>(target->color->desc().width) / target->scaleX;
                targetH = static_cast<float>(target->color->desc().height) / target->scaleY;
            }
            else
            {
                Rt &rt = rtFor(s.fbp, s.fbw, s.scy1 + 1u, GrowthSource::DrawScissor);
                gsTarget = &rt;
                Depth *depth = nullptr;
                if (depthOn)
                {
                    // D3D binds a depth buffer only with a colour target of the same size: grow whichever is smaller
                    depth = &depthFor(s.zbp, rt.w, rt.h, rt.scale, rt.samples);
                    growRt(rt, depth->w, depth->h, rt.scale, rt.samples, GrowthSource::Depth);
                }
                rt.dirty = true;
                colorTarget = rt.color.get();
                depthTarget = depth ? depth->tex.get() : nullptr;
                targetW = static_cast<float>(rt.w);
                targetH = static_cast<float>(rt.h);
                targetScale = rt.scale;
            }

            // texture: decoded VRAM, another render target, or this target itself (sampled from a copy)
            rhi::Texture *tex = nullptr;
            Scale rtScale; // the render target read: its pixels per PS2 pixel
            const bool plainTexture = layer && layer->texture; // a native buffer, read like decoded VRAM
            if (s.tme && plainTexture)
                tex = layer->texture;
            else if (s.tme)
            {
                if (s.texIsRt)
                {
                    auto it = m_rts.find(s.rtFbp);
                    if (it != m_rts.end())
                    {
                        rtScale = it->second.scale;
                        if (layer && layer->rtTexture)
                            tex = layer->rtTexture; // [gta-recomp] an older copy of that target (blurHistoryPick)
                        else
                        {
                            if (m_targetTrace)
                            {
                                auto &stats = m_targetTrace->color[s.rtFbp];
                                ++stats.aliases;
                                stats.feedback += s.rtFbp == s.fbp;
                            }
                            tex = &readable(it->second); // multisampled: a resolved copy, not the bound target
                            if (s.rtFbp == s.fbp && it->second.samples <= 1u)
                                tex = feedbackCopy(*tex);
                        }
                    }
                }
                else
                {
                    auto it = m_textures.find(s.texKey);
                    tex = it != m_textures.end() ? it->second.get() : nullptr;
                }
            }
            // [gta-recomp] Sharp HUD: a HUD layer draw from a game texture reads its larger copy (gs_draw.hlsl
            // sampleUpscaled: bilinear at the copy's own texels, the wrap / clamp scaled to it)
            uint32_t hudK = 1;
            // and with the HUD texture pack, any other 2D draw (not the native world's, no depth test: menus, the pause
            // map, loading screens), the pack only
            const bool hudDraw = layer && layer->hud;
            static const bool anyFlat = std::getenv("PS2X_HUD_PACK_ANY") != nullptr; // (diagnosis: no depth condition)
            // [gta-recomp] in a frame without 3D (a menu, a loading screen) the depth test does not matter: the pause
            // menu draws its text and frames depth-tested at the far plane (a PS2 frontend pack's images, 2026-11-17)
            const bool flat2d = !hudDraw && !native && !layer && (anyFlat || m_exec2d || !s.zte || s.ztst == 1u) &&
                                g_hudPackOn.load(std::memory_order_relaxed);
            if ((hudDraw || flat2d) && s.tme && !s.texIsRt && !plainTexture && tex && s.tw && s.th && s.texKey != kGlyphAtlasKey &&
                hudDump(s.texKey, *tex)) // (the glyph atlas is drawn as it is: its own glyphs)
            {
                rhi::Texture *up = hudUpscaled(s.texKey, *tex, hudDraw);
                // [gta-recomp] a frame without 3D waits for its match (up to a second; tens of ms once the pack is
                // read): a loading screen draws its picture and then loads with the frame standing still, so a match
                // that came later never showed (2026-11-17); a menu's textures no longer change under the player's eyes
                if (!up && m_exec2d && hudUpWait(s.texKey))
                    up = hudUpscaled(s.texKey, *tex, hudDraw);
                if (up)
                {
                    hudK = up->desc().width / tex->desc().width;
                    tex = up;
                }
            }

            bindPass(colorTarget, depthTarget);
            {
                // [gta-recomp] the scissor passes GS pixels scx0..scx1, sampled at their integer positions: moved by the
                // pixel-centre offset like the geometry, a target pixel passes when its centre does. Above 640x448 a GS
                // pixel X stands for the target pixels whose centres are nearest to X - [X - 0.5, X + 0.5) once the
                // geometry is offset - so the edges are scx0 - o and scx1 + 1 - o: at 1x the same pixels as before;
                // scx0 + 0 / scx1 + 1 (until 2026-11-06) cut half a GS pixel off the left / top and passed half of one
                // more on the right / bottom: the first glyph of a menu label scissored to its own text ("stats")
                // lost its left edge
                const float o = pixelCentreOffset();
                const float sx = target ? target->scaleX : targetScale.x, sy = target ? target->scaleY : targetScale.y;
                const float ox = target ? static_cast<float>(target->originX) : 0.0f, oy = target ? static_cast<float>(target->originY) : 0.0f;
                const float scw = target ? target->scissorScaleX : 1.0f;
                const int tw = static_cast<int>(colorTarget->desc().width), th = static_cast<int>(colorTarget->desc().height);
                auto edge = [&](float e, float scale, float origin, int size) {
                    return std::clamp(static_cast<int>(std::ceil((e + o - origin) * scale - 0.5f)), 0, size);
                };
                // a squeezed HUD layer draw: its scissor edges go where its vertices went (appendHudDraw), unrounded
                const float pv = target ? target->squeezePivot : 0.0f, sq = target ? target->squeeze : 1.0f;
                auto edgeX = [&](float e) { return sq == 1.0f ? e : pv + (e + o - pv) * sq - o; };
                const int x0 = edge(edgeX(s.scx0 * scw - o), sx, ox, tw), x1 = std::max(x0, edge(edgeX((s.scx1 + 1.0f) * scw - o), sx, ox, tw));
                const int y0 = edge(s.scy0 - o, sy, oy, th), y1 = std::max(y0, edge(s.scy1 + 1.0f - o, sy, oy, th));
                if (gsTarget && x1 > x0 && y1 > y0)
                    traceWrite(*gsTarget, s.scy1 + 1u);
                m_dev.setScissor(x0, y0, x1 - x0, y1 - y0);
            }

            DrawConstants c{};
            c.targetRtFix[0] = targetW;
            c.targetRtFix[1] = targetH;
            c.targetRtFix[2] = rtScale.x;
            c.targetRtFix[3] = s.fix;
            c.tmeTfxTccFst[0] = s.tme;
            c.tmeTfxTccFst[1] = s.tfx;
            c.tmeTfxTccFst[2] = s.tcc;
            c.tmeTfxTccFst[3] = s.fst;
            c.linearIipFgeAte[0] = s.linear;
            // [gta-recomp] anisotropic filtering (GSHwOptions::anisotropy): a bilinear-filtered game texture with plain
            // repeat / clamp wrapping is sampled by the hardware - trilinear over a mip chain, anisotropic - instead of
            // the GS's own bilinear; region wraps, render targets and nearest filtering keep the exact GS path
            rhi::Sampler *hwSampler = nullptr;
            if (hudK > 1u)
            {
                c.linearIipFgeAte[0] = 5;
                c.filterDest[2] = static_cast<float>(hudK);
            }
            else if (m_anisotropy && s.tme && s.linear && !s.texIsRt && !plainTexture && tex && s.wms <= 1u && s.wmt <= 1u &&
                tex->desc().mipLevels != 1u)
            {
                hwSampler = m_anisoSampler[s.wms == 0u ? 1 : 0][s.wmt == 0u ? 1 : 0].get();
                if (hwSampler)
                    c.linearIipFgeAte[0] = 2;
            }
            // [gta-recomp] the same bilinear-filtered textures (power-of-two, no mip chain) on the exact path: the 2x2 texels by
            // Gather through a nearest sampler with their wrapping instead of four loads with the wrap worked out per tap -
            // the same values, a fraction of the shader (gs_draw.hlsl mode 3). PS2X_HW_GATHER=0: the four loads; =verify: both,
            // a pixel whose texels differ drawn magenta (mode 4)
            static const int gather = [] {
                const char *e = std::getenv("PS2X_HW_GATHER");
                return (e && e[0] == '0') ? 0 : (e && e[0] == 'v') ? 4 : 3;
            }();
            if (gather && hudK == 1u && !hwSampler && s.tme && s.linear && !s.texIsRt && !plainTexture && tex && s.wms <= 1u && s.wmt <= 1u &&
                tex->desc().mipLevels == 1u && tex->desc().width == s.tw && tex->desc().height == s.th && s.tw &&
                !(s.tw & (s.tw - 1u)) && s.th && !(s.th & (s.th - 1u)))
            {
                hwSampler = m_gatherSampler[s.wms == 0u ? 1 : 0][s.wmt == 0u ? 1 : 0].get();
                if (hwSampler)
                    c.linearIipFgeAte[0] = gather;
            }
            static const bool afLog = std::getenv("PS2X_HW_ANISO_LOG") != nullptr; // which textured draws take it
            if (afLog && s.tme && !s.texIsRt)
            {
                static uint64_t n[5] = {}, total = 0;
                ++n[c.linearIipFgeAte[0] == 2 ? 0 : c.linearIipFgeAte[0] >= 3 ? 4 : !s.linear ? 1 : (s.wms > 1u || s.wmt > 1u) ? 2 : 3];
                if (++total % 20000u == 0u)
                    std::fprintf(stderr, "[gs-hw] aniso: hw %llu, gather %llu, nearest %llu, region wrap %llu, other %llu\n",
                                 (unsigned long long)n[0], (unsigned long long)n[4], (unsigned long long)n[1], (unsigned long long)n[2],
                                 (unsigned long long)n[3]);
            }
            c.linearIipFgeAte[1] = s.iip;
            c.linearIipFgeAte[2] = s.fge;
            c.linearIipFgeAte[3] = s.ate;
            c.atstArefAfailRt[0] = s.atst;
            c.atstArefAfailRt[1] = s.aref;
            c.atstArefAfailRt[2] = 0;
            c.atstArefAfailRt[3] = (s.texIsRt && !plainTexture) ? (s.rtFull == 1u ? 2 : 1) : 0; // [gta-recomp] 2: read 1:1 at full resolution
            // [gta-recomp] 3: a filtered copy (markFiltered, gsHwSetTargetFilter) - when the target's mode asks for it now:
            // always, or with the source above 1x - by its height: 1x at 16:9 is 853x448, x 1.33 for the wider view at the
            // PS2's own pixel density. Off, the GS's read as before
            if (s.texIsRt && !plainTexture && s.rtFull == 2u && tex)
            {
                const int mode = targetFilter(s.fbp, s.fbw);
                if (mode == 1 || (mode == 2 && rtScale.y > 1.001f))
                {
                    c.atstArefAfailRt[3] = 3;
                    c.filterSize[0] = s.filterX4 * 0.25f;
                    c.filterSize[1] = s.filterY4 * 0.25f;
                    c.filterSize[2] = s.filterU;
                    c.filterSize[3] = s.filterV;
                    c.filterDest[0] = targetScale.x;
                    c.filterDest[1] = targetScale.y;
                    if (!m_filterReported)
                    {
                        m_filterReported = true;
                        std::fprintf(stderr, "[gs-hw] filtered copy into fbp %u (fbw %u) from fbp %u at %.2fx%.2f, footprint %.2fx%.2f\n",
                                     s.fbp, s.fbw, s.rtFbp, rtScale.x, rtScale.y, c.filterSize[0], c.filterSize[1]);
                    }
                }
            }
            c.texSizeWrap[0] = s.tw;
            c.texSizeWrap[1] = s.th;
            c.texSizeWrap[2] = s.wms;
            c.texSizeWrap[3] = s.wmt;
            c.region[0] = s.minu;
            c.region[1] = s.maxu;
            c.region[2] = s.minv;
            c.region[3] = s.maxv;
            c.rtOrigin[0] = s.rtOx;
            c.rtOrigin[1] = s.rtOy;
            c.rtOrigin[2] = pixelCentreOffset();
            c.rtOrigin[3] = rtScale.y;
            c.fogColor[0] = s.fogR;
            c.fogColor[1] = s.fogG;
            c.fogColor[2] = s.fogB;

            GsBlend b;
            if (!gsBlend(s, b))
            {
                b.enable = false;
                if (m_reportedBlend.insert(s.ba | (s.bb << 2) | (s.bd << 6)).second)
                    std::fprintf(stderr, "[gs-hw] unsupported blend A=%u B=%u C=%u D=%u (drawn opaque)\n", s.ba, s.bb, s.bc, s.bd);
            }
            c.blendCPremul[0] = s.bc;
            c.blendCPremul[1] = b.premul;

            // frame write mask (whole channels only)
            const uint8_t mr = (s.fbmsk & 0xFFu) != 0xFFu, mg = (s.fbmsk & 0xFF00u) != 0xFF00u, mb = (s.fbmsk & 0xFF0000u) != 0xFF0000u,
                          ma = (s.fbmsk & 0xFF000000u) != 0xFF000000u;
            uint8_t mask = static_cast<uint8_t>(mr | (mg << 1) | (mb << 2) | (ma << 3));
            if (layer && layer->opaque)
                mask &= 7u; // the shown picture stays opaque (the GS writes the source alpha, the window would show it)
            bool zwrite = depthOn && !s.zmsk;

            // pass 1: pixels passing the alpha test (or all of them)
            auto submit = [&](rhi::Pipeline &pipeline)
            {
                m_dev.setPipeline(pipeline);
                m_dev.setVertexBuffer(*vertices, vertexOffset);
                updateConstants(*m_drawCb, &c, sizeof(c), m_drawCbLast, 0);
                m_dev.setConstants(0, *m_drawCb);
                if (native)
                    m_dev.setConstants(1, *m_worldCb);
                m_dev.setTexture(0, tex, hwSampler);
                m_dev.draw(count, first);
            };
            if (s.ate && s.atst != 1u && s.afail != 0u)
            {
                // AFAIL other than KEEP: draw the passing pixels normally, the failing ones with the AFAIL mask
                submit(drawPipeline(b, mask, depthOn, s.ztst, zwrite, s.mode, drawSampleMode(c)));
                c.atstArefAfailRt[2] = 1;
                if (s.afail == 1u) zwrite = false;                      // FB_ONLY
                else if (s.afail == 2u) mask = 0;                       // ZB_ONLY
                else { mask = static_cast<uint8_t>(mask & 7u); zwrite = false; } // RGB_ONLY
            }
            else if (!(s.ate && s.atst != 1u))
            {
                c.linearIipFgeAte[3] = 0; // no alpha test (ATST ALWAYS)
            }
            submit(drawPipeline(b, mask, depthOn, s.ztst, zwrite, s.mode, drawSampleMode(c)));
        }

        // a draw that samples its own target reads a copy (D3D cannot sample a bound render target)
        rhi::Texture *feedbackCopy(rhi::Texture &target)
        {
            const rhi::TextureDesc &td = target.desc();
            if (!m_feedback || m_feedback->desc().width != td.width || m_feedback->desc().height != td.height)
                m_feedback = m_dev.createTexture({td.width, td.height, rhi::Format::RGBA8, rhi::UsageSampled, "gs feedback copy"});
            m_dev.copyTexture(*m_feedback, 0, 0, target, 0, 0, td.width, td.height);
            if (m_feedbackReported++ == 0)
                std::fprintf(stderr, "[gs-hw] a draw samples its own render target: reading a copy\n");
            return m_feedback.get();
        }

        rhi::Device &m_dev;
        uint32_t m_scale;
        bool m_ready = false;
        std::unique_ptr<rhi::Buffer> m_vb, m_drawCb, m_quadCb, m_worldCb;
        std::vector<uint8_t> m_drawCbLast, m_worldCbLast; // [gta-recomp] updateConstants: what the two buffers hold
        std::unordered_map<uint64_t, std::unique_ptr<rhi::Buffer>> m_meshes; // native draws' vertex data
        std::unique_ptr<rhi::Buffer> m_nativeVb; // transient native vertices of the frame
        size_t m_nativeVbCapacity = 0;
        NativeBatchStats m_nativeBatchStats; // [gta-recomp] execute-side potential draws saved
        bool m_logTextureJobs = std::getenv("PS2X_HW_UPSTATS") != nullptr;
        std::chrono::steady_clock::time_point m_lastTextureJobs = ps2x::hostNow();
        uint64_t m_textureInline = 0, m_textureWaits = 0, m_textureWaitUs = 0, m_textureRetries = 0;
        uint64_t m_textureEvictions = 0, m_textureRecreates = 0;
        // [gta-recomp] Bounded diagnostic. Collisions undercount recreated textures.
        std::vector<std::optional<uint64_t>> m_recentTextureKeys = std::vector<std::optional<uint64_t>>(m_logTextureJobs ? 4096 : 0);
        size_t m_vbCapacity = 0;
        std::unique_ptr<rhi::Sampler> m_point, m_linear;
        uint32_t m_msaa = 1, m_anisotropy = 0;           // [gta-recomp] GSHwOptions
        std::unique_ptr<rhi::Sampler> m_anisoSampler[2][2]; // [gta-recomp] [U repeat][V repeat]
        std::unique_ptr<rhi::Sampler> m_gatherSampler[2][2]; // [gta-recomp] nearest, [U repeat][V repeat]: gs_draw.hlsl mode 3
        std::unique_ptr<rhi::Pipeline> m_blit, m_fillColor, m_fillDepth;
        std::unordered_map<uint32_t, std::unique_ptr<rhi::Pipeline>> m_drawPipelines;
        std::unordered_map<uint32_t, Rt> m_rts;
        std::unique_ptr<TargetTrace> m_targetTrace; // [gta-recomp] PS2X_HW_TARGET_TRACE
        std::vector<std::unique_ptr<rhi::Texture>> m_spareTargets; // [gta-recomp] spareTarget / makeTarget
        struct DroppedSize
        {
            uint32_t w = 0, h = 0;
            Scale scale;
        };
        std::unordered_map<uint32_t, DroppedSize> m_droppedSize; // [gta-recomp] dropRt / rtFor
        std::unordered_map<uint32_t, Depth> m_depth;
        std::unordered_map<uint64_t, std::unique_ptr<rhi::Texture>> m_textures;
        // [gta-recomp] Sharp HUD (gsHwSetHudUpscale): the larger copies of the textures the HUD layer drew from, by the
        // texture's key (null: could not be made); made at m_hudUpK times, all dropped when the setting changes
        std::unordered_map<uint64_t, std::unique_ptr<rhi::Texture>> m_hudUp;
        struct HudUpResult // a HUD texture's larger copy: the pack's image or xBR's; empty: none
        {
            std::vector<uint32_t> pixels;
            uint32_t w = 0, h = 0;
            std::string what;
        };
        struct HudUpJob // a copy being made on a helper thread
        {
            std::future<HudUpResult> result;
            uint32_t srcW = 0, srcH = 0;
            std::chrono::steady_clock::time_point start;
        };
        std::unordered_map<uint64_t, HudUpJob> m_hudUpJobs;
        std::unordered_set<uint64_t> m_hudDumped; // PS2X_HUD_DUMP: written already
        uint32_t m_hudUpK = 1;
        bool m_hudUpPack = false;
        std::unique_ptr<rhi::Texture> m_display, m_feedback;
        std::unordered_map<uint32_t, HudLayer> m_hud; // [gta-recomp] native HUD layer per frame buffer
        // [gta-recomp] Per frame buffer, the shape (wide or 4:3) of the frame that last drew into it; a plain copy carries
        // it along like the HUD layer. VCS shows the previous frame (its finished picture is copied into the displayed
        // buffer at the start of the next), so the picture on screen at a switch is the other shape's.
        std::unordered_map<uint32_t, bool> m_shapeOf;
        bool m_execWide = true;

    public:
        bool shapeOf(uint32_t fbp, bool fallback) const
        {
            auto it = m_shapeOf.find(fbp);
            return it != m_shapeOf.end() ? it->second : fallback;
        }

    private:
        std::unique_ptr<rhi::Buffer> m_hudVb;
        std::vector<HwVertex> m_hudShifted;
        Scale m_frameScale{0.0f, 0.0f}; // [gta-recomp] the native frame's scale (x 0: off; setFrameSize)
        std::unique_ptr<rhi::Texture> m_postBloom[2], m_postTrails; // [gta-recomp] native post-effect buffers
        // [gta-recomp] the motion blur's frame history (blurHistoryKeep / blurHistoryPick)
        std::vector<BlurPicture> m_blurHistory;
        uint32_t m_blurSrcFbp = ~0u, m_blurShownFbp = ~0u;
        int64_t m_blurLastNs = 0, m_blurShownNs = 0, m_blurAgeNs = 0, m_blurStatsNs = 0;
        uint64_t m_blurBlends = 0, m_blurFromHistory = 0;
        double m_blurAgeSumMs = 0.0;
        std::unique_ptr<rhi::Buffer> m_postVb;
        size_t m_postVbCapacity = 0;
        std::vector<HwVertex> m_postVerts;
        size_t m_hudVbCapacity = 0;
        std::unique_ptr<rhi::Texture> m_hudDepth;
        uint32_t m_displayW = 640, m_displayH = 448;
        std::unordered_set<uint32_t> m_reportedBlend;
        uint64_t m_feedbackReported = 0;
        bool m_filterReported = false; // [gta-recomp] the first filtered copy (gsHwSetTargetFilter) logged
        bool m_inPass = false;
        rhi::Texture *m_passColor = nullptr, *m_passDepth = nullptr;
    };

    // ------------------------------------------------------------------------------------------------------
    class HwBackend final : public GSHwBackendHandle, public GSHwPresenter
    {
    public:
        explicit HwBackend(const GSHwOptions &o)
            : m_scale(o.scale), m_nativeFrame(o.nativeFrame), m_msaa(o.msaa), m_anisotropy(o.anisotropy)
        {
            m_frame = std::make_unique<Frame>();
        }
        ~HwBackend() override { stopTextureMakers(); } // [gta-recomp]

        // ---- GSRasterBackend (game thread) ----------------------------------------------------------------
        void Initialize(uint8_t *vram, uint32_t vramSize) override { m_cpu.Initialize(vram, vramSize); }
        void Reset() override { m_cpu.Reset(); }

        void Submit(const GSPrimitiveBatch &batch) override
        {
            if (batch.vertexCount == 0u)
                return;
            HwState s{};
            if (!buildState(batch, s))
                return;
            const uint8_t type = batch.state.prim.type;
            const auto &ctx = batch.state.context;
            const float ofx = ctx.xyoffset.ofx / 16.0f, ofy = ctx.xyoffset.ofy / 16.0f;
            const float zs = (ctx.zbuf.psm == GS_PSM_Z32) ? (1.0f / 4294967296.0f)
                           : (ctx.zbuf.psm == GS_PSM_Z16 || ctx.zbuf.psm == GS_PSM_Z16S) ? (1.0f / 65536.0f)
                                                                                         : (1.0f / 16777216.0f);
            auto mk = [&](const GSVertex &v) { return hwVertex(batch.state, v, ofx, ofy, zs); };
            HwVertex out[6];
            uint32_t n = 0;
            if (type == GS_PRIM_SPRITE && batch.vertexCount >= 2)
            {
                // Sprite: corners from v0/v1, everything else from v1.
                HwVertex a = mk(batch.vertices[0]), b = mk(batch.vertices[1]);
                HwVertex c = b, d = b;
                c.x = a.x; c.s = a.s; d.y = a.y; d.t = a.t;
                a.r = b.r; a.g = b.g; a.b = b.b; a.a = b.a; a.z = b.z; a.fog = b.fog; a.q = b.q;
                c.q = b.q; d.q = b.q;
                out[0] = a; out[1] = d; out[2] = c; out[3] = d; out[4] = b; out[5] = c;
                n = 6;
                s.mode = 0;
            }
            else if ((type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP) && batch.vertexCount >= 2)
            {
                out[0] = mk(batch.vertices[0]);
                out[1] = mk(batch.vertices[1]);
                n = 2;
                s.mode = 1;
            }
            else if (type == GS_PRIM_POINT)
            {
                out[0] = mk(batch.vertices[0]);
                n = 1;
                s.mode = 2;
            }
            else if (batch.vertexCount >= 3)
            {
                out[0] = mk(batch.vertices[0]);
                out[1] = mk(batch.vertices[1]);
                out[2] = mk(batch.vertices[2]);
                n = 3;
                s.mode = 0;
            }
            if (!n)
                return;
            recordPrimitive(s, out, n, &batch, ofx, ofy, gsCurrentDrawSource(), true);
        }

        static float depthScale(const GSContext &ctx)
        {
            return (ctx.zbuf.psm == GS_PSM_Z32) ? (1.0f / 4294967296.0f)
                 : (ctx.zbuf.psm == GS_PSM_Z16 || ctx.zbuf.psm == GS_PSM_Z16S) ? (1.0f / 65536.0f)
                                                                               : (1.0f / 16777216.0f);
        }

        static HwVertex hwVertex(const GSDrawState &state, const GSVertex &v, float ofx, float ofy, float zs)
        {
            HwVertex h{};
            h.x = v.x - ofx;
            h.y = v.y - ofy;
            h.z = std::min(static_cast<float>(v.z * zs), 1.0f);
            if (state.prim.fst)
            {
                h.s = v.u / 16.0f;
                h.t = v.v / 16.0f;
                h.q = 1.0f;
            }
            else
            {
                h.s = v.s;
                h.t = v.t;
                h.q = v.q;
            }
            h.r = v.r; h.g = v.g; h.b = v.b; h.a = v.a;
            h.fog = v.fog / 255.0f;
            return h;
        }

        // [gta-recomp] A strip / fan / triangle list at once (GS::submitPackedKick, the C++ reproductions' packets): the
        // primitives Submit would get one vertex kick at a time, recorded by the same code (recordPrimitive) - same
        // vertices, state and merging. Not asked: the HUD classifier (3D packets are never HUD), and the depth buffer /
        // target bookkeeping runs once for the packet. Draws that could be depth fills go the per-vertex way.
        bool SubmitPacked(const GSDrawState &state, const GSVertex *vertices, const uint8_t *kick, uint32_t count) override
        {
            static const bool verify = std::getenv("PS2X_HW_PACKED_VERIFY") != nullptr;
            const bool handled = recordPacked(state, vertices, kick, count);
            if (verify && handled) // after the real recording: texture uploads stay in the real frame
                verifyPacked(state, vertices, kick, count);
            return handled;
        }

        // PS2X_HW_PACKED_VERIFY=1: the packet recorded both ways into scratch frames - packed, and one Submit per
        // primitive as the GS front end would - and every vertex with its draw state compared (the source tag aside)
        struct PackedCheck
        {
            uint64_t packets = 0, exact = 0, bad = 0, split = 0;
        } m_packedCheck;

        void verifyPacked(const GSDrawState &state, const GSVertex *vertices, const uint8_t *kick, uint32_t count)
        {
            std::unique_ptr<Frame> real = std::move(m_frame);
            m_frame = std::make_unique<Frame>();
            const bool handled = recordPacked(state, vertices, kick, count);
            std::unique_ptr<Frame> packed = std::move(m_frame);
            m_frame = std::make_unique<Frame>();
            const uint8_t type = state.prim.type;
            for (uint32_t i = 1; handled && (type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP) && i < count; ++i)
            {
                if ((type == GS_PRIM_LINE && i % 2u != 1u) || !kick[i])
                    continue;
                GSPrimitiveBatch batch{};
                batch.state = state;
                batch.vertexCount = 2;
                batch.vertices[0] = vertices[i - 1u];
                batch.vertices[1] = vertices[i];
                Submit(batch);
            }
            for (uint32_t i = 2; handled && type != GS_PRIM_LINE && type != GS_PRIM_LINESTRIP && i < count; ++i)
            {
                if ((type == GS_PRIM_TRIANGLE && i % 3u != 2u) || !kick[i])
                    continue;
                GSPrimitiveBatch batch{};
                batch.state = state;
                batch.vertexCount = 3;
                batch.vertices[0] = vertices[type == GS_PRIM_TRIFAN ? 0u : i - 2u];
                batch.vertices[1] = vertices[i - 1u];
                batch.vertices[2] = vertices[i];
                Submit(batch);
            }
            const std::unique_ptr<Frame> perVertex = std::move(m_frame);
            m_frame = std::move(real);
            if (!handled)
                return;
            const Frame &a = *packed, &b = *perVertex;
            // [gta-recomp] each vertex with its state and whether it went to the HUD layer (PATH2 packets are classified)
            const auto expand = [](const Frame &f) {
                std::vector<std::tuple<HwState, HwVertex, bool>> out;
                for (const Cmd &c : f.cmds)
                    if (c.type == CmdType::Draw || c.type == CmdType::HudDraw)
                    {
                        const DrawCmd &d = f.draws[c.index];
                        for (uint32_t k = 0; k < d.count; ++k)
                            out.push_back({d.s, f.vertices[d.first + k], c.type == CmdType::HudDraw});
                    }
                return out;
            };
            const auto drawCmds = [](const Frame &f) {
                return std::count_if(f.cmds.begin(), f.cmds.end(), [](const Cmd &c) { return c.type == CmdType::Draw || c.type == CmdType::HudDraw; });
            };
            const auto ea = expand(a), eb = expand(b);
            bool same = ea.size() == eb.size();
            for (size_t k = 0; same && k < ea.size(); ++k)
                same = std::memcmp(&std::get<0>(ea[k]), &std::get<0>(eb[k]), sizeof(HwState)) == 0 &&
                       std::memcmp(&std::get<1>(ea[k]), &std::get<1>(eb[k]), sizeof(HwVertex)) == 0 &&
                       std::get<2>(ea[k]) == std::get<2>(eb[k]);
            ++m_packedCheck.packets;
            (same ? m_packedCheck.exact : m_packedCheck.bad) += 1;
            if (same && drawCmds(a) != drawCmds(b)) // the same vertices and states, split into more draw calls
                ++m_packedCheck.split;
            if (!same && m_packedCheck.bad <= 8)
            {
                std::fprintf(stderr, "[gs-hw] packed draw differs: %zu / %zu vertices, %zu / %zu draw commands (prim %u, %u vertices, path %u)",
                             ea.size(), eb.size(), static_cast<size_t>(drawCmds(a)), static_cast<size_t>(drawCmds(b)), type, count, gsDrawSourcePath(gsCurrentDrawSource()));
                for (size_t k = 0; k < std::min(ea.size(), eb.size()); ++k)
                {
                    const bool st = std::memcmp(&std::get<0>(ea[k]), &std::get<0>(eb[k]), sizeof(HwState)) != 0;
                    const bool vx = std::memcmp(&std::get<1>(ea[k]), &std::get<1>(eb[k]), sizeof(HwVertex)) != 0;
                    const bool hud = std::get<2>(ea[k]) != std::get<2>(eb[k]);
                    if (!st && !vx && !hud)
                        continue;
                    std::fprintf(stderr, ": vertex %zu differs in%s%s%s, packed (%.3f, %.3f) hud %d, per vertex (%.3f, %.3f) hud %d", k,
                                 st ? " state" : "", vx ? " vertex" : "", hud ? " HUD layer" : "", std::get<1>(ea[k]).x,
                                 std::get<1>(ea[k]).y, int(std::get<2>(ea[k])), std::get<1>(eb[k]).x, std::get<1>(eb[k]).y,
                                 int(std::get<2>(eb[k])));
                    break;
                }
                std::fprintf(stderr, "\n");
            }
            if (m_packedCheck.packets % 20000u == 0u)
                std::fprintf(stderr, "[gs-hw] packed draws checked: %llu packets, %llu exact (%llu split differently), %llu differ\n",
                             (unsigned long long)m_packedCheck.packets, (unsigned long long)m_packedCheck.exact,
                             (unsigned long long)m_packedCheck.split, (unsigned long long)m_packedCheck.bad);
        }

        bool recordPacked(const GSDrawState &state, const GSVertex *vertices, const uint8_t *kick, uint32_t count)
        {
            const uint8_t type = state.prim.type;
            const bool lines = type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP; // [gta-recomp] Im2D's lines (FULLY_NATIVE.md 5e)
            if (type != GS_PRIM_TRIANGLE && type != GS_PRIM_TRISTRIP && type != GS_PRIM_TRIFAN && !lines)
                return false;
            GSPrimitiveBatch batch{};
            batch.state = state;
            HwState s{};
            if (!buildState(batch, s))
                return true; // ZTST NEVER: Submit draws nothing either
            if (lines) // as Submit draws a line: its two vertices, mode 1, one primitive at a time
            {
                const auto &lctx = state.context;
                const float lofx = lctx.xyoffset.ofx / 16.0f, lofy = lctx.xyoffset.ofy / 16.0f, lzs = depthScale(lctx);
                const uint32_t lsource = gsCurrentDrawSource() | kGsDrawSourcePacked;
                const bool lclassify = gsDrawSourcePath(lsource) == 2u;
                s.mode = 1;
                GSPrimitiveBatch prim{};
                prim.state = state;
                prim.vertexCount = 2;
                thread_local std::vector<HwVertex> lhv;
                lhv.resize(count);
                bool any = false;
                for (uint32_t i = 0; i < count; ++i)
                    lhv[i] = hwVertex(state, vertices[i], lofx, lofy, lzs);
                for (uint32_t i = 1; i < count; ++i)
                {
                    if ((type == GS_PRIM_LINE && i % 2u != 1u) || !kick[i])
                        continue;
                    HwVertex out[2] = {lhv[i - 1u], lhv[i]};
                    any = true;
                    if (lclassify)
                    {
                        prim.vertices[0] = vertices[i - 1u];
                        prim.vertices[1] = vertices[i];
                    }
                    recordPrimitive(s, out, 2u, lclassify ? &prim : nullptr, lofx, lofy, lsource, false);
                }
                if (any)
                {
                    if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
                        noteDepthBuffer(s);
                    noteTarget(s.fbp, s.fbw, s.fpsm, lhv.data(), count, s.scy1);
                }
                return true;
            }
            if (!s.tme && !s.abe && s.fbmsk == 0u && depthBufferAt(s.fbp))
                return false;
            s.mode = 0;
            const auto &ctx = state.context;
            const float ofx = ctx.xyoffset.ofx / 16.0f, ofy = ctx.xyoffset.ofy / 16.0f, zs = depthScale(ctx);
            thread_local std::vector<HwVertex> hv;
            hv.resize(count);
            for (uint32_t i = 0; i < count; ++i)
                hv[i] = hwVertex(state, vertices[i], ofx, ofy, zs);
            const uint32_t source = gsCurrentDrawSource() | kGsDrawSourcePacked;
            // [gta-recomp] PATH2 (the game's Im2D: HUD, text, menus, sprites) is asked about by the HUD classifier, with each
            // primitive's GS vertices as the front end's Submit gives them; the VU1 reproductions' 3D packets are never HUD
            const bool classify = gsDrawSourcePath(source) == 2u;
            // [gta-recomp] The 3D packets (not PATH2, no render-target texture, no widescreen HUD squeeze to decide per
            // primitive): what recordPrimitive does per triangle - flat colour, the 3D flag - inline, then one state
            // check for the whole packet and its triangles appended at once (was a state copy + memcmp per triangle,
            // ~10% of the render worker in the city). The same draws and vertices as the per-primitive path.
            const bool wide = g_hudSqueeze.load(std::memory_order_relaxed) < 0.9999f && frameWide();
            if (!classify && !s.texIsRt && !(wide && s.fbw == 10u))
            {
                Frame &f = *m_frame;
                const size_t firstVertex = f.vertices.size();
                const bool depthTested = s.zte && s.ztst >= 2u;
                bool had3d = false;
                for (uint32_t i = 2; i < count; ++i)
                {
                    if ((type == GS_PRIM_TRIANGLE && i % 3u != 2u) || !kick[i])
                        continue;
                    const uint32_t a = type == GS_PRIM_TRIFAN ? 0u : i - 2u;
                    HwVertex out[3] = {hv[a], hv[i - 1u], hv[i]};
                    if (!s.iip)
                        for (int k = 0; k < 2; ++k)
                        {
                            out[k].r = out[2].r;
                            out[k].g = out[2].g;
                            out[k].b = out[2].b;
                            out[k].a = out[2].a;
                        }
                    if (depthTested && !(out[0].z >= 0.99999f && out[1].z >= 0.99999f && out[2].z >= 0.99999f))
                        had3d = true;
                    f.vertices.insert(f.vertices.end(), out, out + 3);
                }
                const uint32_t added = static_cast<uint32_t>(f.vertices.size() - firstVertex);
                if (added == 0u)
                    return true;
                if (had3d)
                    f.had3d = true;
                if (f.draws.empty() || f.cmds.empty() || f.cmds.back().type != CmdType::Draw || f.draws.back().source != source ||
                    std::memcmp(&f.draws.back().s, &s, sizeof(HwState)) != 0)
                {
                    f.cmds.push_back({CmdType::Draw, static_cast<uint32_t>(f.draws.size())});
                    f.draws.push_back({s, static_cast<uint32_t>(firstVertex), 0u, source});
                }
                f.draws.back().count += added;
                ps2hle::g_gsVerticesRecorded += added;
                if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
                    noteDepthBuffer(s);
                noteTarget(s.fbp, s.fbw, s.fpsm, hv.data(), count, s.scy1);
                return true;
            }
            GSPrimitiveBatch prim{};
            prim.state = state;
            prim.vertexCount = 3;
            bool any = false;
            for (uint32_t i = 2; i < count; ++i)
            {
                if (type == GS_PRIM_TRIANGLE && i % 3u != 2u)
                    continue;
                if (!kick[i])
                    continue;
                const uint32_t a = type == GS_PRIM_TRIFAN ? 0u : i - 2u;
                HwVertex out[3] = {hv[a], hv[i - 1u], hv[i]};
                any = true;
                if (classify)
                {
                    prim.vertices[0] = vertices[a];
                    prim.vertices[1] = vertices[i - 1u];
                    prim.vertices[2] = vertices[i];
                }
                recordPrimitive(s, out, 3u, classify ? &prim : nullptr, ofx, ofy, source, false);
            }
            if (any)
            {
                if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
                    noteDepthBuffer(s);
                noteTarget(s.fbp, s.fbw, s.fpsm, hv.data(), count, s.scy1);
            }
            return true;
        }

        void noteDepthBuffer(const HwState &s) // a depth buffer in real use (tested against)
        {
            DepthInfo &di = m_depthBufs[s.zbp];
            di.zpsm = s.zpsm;
            di.fbw = s.fbw;
            di.height = std::max<uint32_t>(di.height, std::min<uint32_t>(s.scy1 + 1u, 1024u));
        }

        // One primitive's vertices (out, n) into the frame: flat colour, render-target sampling, the widescreen HUD
        // squeeze / native HUD layer (batch: the GS vertices for the HUD classifier; nullptr = not asked), then merged
        // into the current draw. bookkeeping: depth buffer and target size here (SubmitPacked does them per packet).
        // [gta-recomp] A glyph primitive (recordPrimitive): its texture is the glyph atlas - handed to the executor first
        // when it is new (a TexCreate under its own key, never evicted) -, its texture coordinates the glyph's cell,
        // bilinear and clamped; the colour white (the texture's own) or, for the text's drop shadow, black. The game's
        // blending, depth, scissor, alpha (fades) and the HUD layer stay as they were.
        void glyphDraw(HwState &s, HwVertex *out, uint32_t n, const GSHwGlyphHit &hit)
        {
            if (m_glyphGeneration != g_glyphAtlas.generation)
            {
                m_glyphGeneration = g_glyphAtlas.generation;
                TexCreate tc;
                tc.key = kGlyphAtlasKey;
                tc.w = g_glyphAtlas.w;
                tc.h = g_glyphAtlas.h;
                tc.pixels = *g_glyphAtlas.pixels;
                if (m_anisotropy > 1u) // the executor makes these textures with a mip chain (TexCreate)
                    buildMipChain(tc.pixels, tc.w, tc.h, tc.mips);
                Frame &f = *m_frame;
                f.cmds.push_back({CmdType::TexCreate, static_cast<uint32_t>(f.textures.size())});
                f.textures.push_back(std::move(tc));
            }
            s.texKey = kGlyphAtlasKey;
            s.tw = static_cast<uint16_t>(g_glyphAtlas.w);
            s.th = static_cast<uint16_t>(g_glyphAtlas.h);
            s.fst = 0;
            s.tfx = 0; // modulate
            s.tcc = 1;
            s.linear = 1;
            s.wms = s.wmt = 1; // clamp
            s.minu = s.minv = 0;
            s.maxu = static_cast<uint16_t>(g_glyphAtlas.w - 1u);
            s.maxv = static_cast<uint16_t>(g_glyphAtlas.h - 1u);
            for (uint32_t i = 0; i < n; ++i)
            {
                out[i].s = hit.u[i];
                out[i].t = hit.v[i];
                out[i].q = 1.0f;
                out[i].x += hit.dx[i];
                out[i].y += hit.dy[i];
                const uint8_t c = hit.shadow ? 0u : 128u;
                out[i].r = out[i].g = out[i].b = c;
            }
            g_glyphDraws.fetch_add(1, std::memory_order_relaxed);
        }

        void recordPrimitive(HwState s, HwVertex *out, uint32_t n, const GSPrimitiveBatch *batch, float ofx, float ofy,
                             uint32_t source, bool bookkeeping)
        {
            if (!s.iip) // [gta-recomp] flat: the GS colours with the last vertex; give every vertex that colour
                for (uint32_t i = 0; i + 1 < n; ++i)
                {
                    out[i].r = out[n - 1].r;
                    out[i].g = out[n - 1].g;
                    out[i].b = out[n - 1].b;
                    out[i].a = out[n - 1].a;
                }
            // [gta-recomp] a button prompt glyph (gsHwSetGlyphClassifier): the same primitive, drawn from the glyph atlas
            if (batch && s.tme && !s.texIsRt && batch->vertexCount == n && n <= 8u && gsDrawSourcePath(source) == 2u)
                if (const GSHwGlyphFn glyph = g_glyphClassifier.load(std::memory_order_relaxed); glyph && g_glyphAtlas.pixels)
                {
                    float xy[2 * 8];
                    for (uint32_t i = 0; i < n; ++i)
                    {
                        xy[2 * i] = batch->vertices[i].x - ofx;
                        xy[2 * i + 1] = batch->vertices[i].y - ofy;
                    }
                    GSHwGlyphHit hit{};
                    if (glyph(xy, n, hit))
                        glyphDraw(s, out, n, hit);
                }
            // [gta-recomp] ... or known by its texture (gsHwSetTextureGlyphClassifier)
            if (s.tme && !s.texIsRt && s.texKey != kGlyphAtlasKey && n <= 8u && s.tw && s.th && gsDrawSourcePath(source) == 2u)
                if (const GSHwTexGlyphFn glyph = g_texGlyphClassifier.load(std::memory_order_relaxed); glyph && g_glyphAtlas.pixels)
                {
                    float xy[2 * 8], uv[2 * 8];
                    uint8_t bright[8];
                    for (uint32_t i = 0; i < n; ++i)
                    {
                        xy[2 * i] = out[i].x;
                        xy[2 * i + 1] = out[i].y;
                        if (s.fst)
                        {
                            uv[2 * i] = out[i].s / static_cast<float>(s.tw);
                            uv[2 * i + 1] = out[i].t / static_cast<float>(s.th);
                        }
                        else
                        {
                            const float q = out[i].q != 0.0f ? out[i].q : 1.0f;
                            uv[2 * i] = out[i].s / q;
                            uv[2 * i + 1] = out[i].t / q;
                        }
                        bright[i] = std::max({out[i].r, out[i].g, out[i].b});
                    }
                    GSHwGlyphHit hit{};
                    const auto tag = m_texTags.find(s.texKey);
                    if (glyph(tag == m_texTags.end() ? 0 : tag->second, s.texKey, s.tw, s.th, xy, uv, bright, n, hit))
                        glyphDraw(s, out, n, hit);
                }
            if (s.texIsRt && rtFullScale())
                s.rtFull = isOneToOne(s, out, n) ? 1u : 0u;
            if (s.texIsRt && s.rtFull == 0u && s.rtFbp != s.fbp && targetFilter(s.fbp, s.fbw) != 0)
                markFiltered(s, out, n);
            // [gta-recomp] VCS draws its HUD, text, radar and menus (RwIm2D) at the largest Z, whatever the depth test
            // (RenderWare keeps ZTE on: ZTE=0 is prohibited on the GS); projected sprites (clouds, coronas) take the
            // same path at their real depth.
            bool far = true;
            float x0 = out[0].x, x1 = out[0].x, y0 = out[0].y, y1 = out[0].y;
            for (uint32_t i = 0; i < n; ++i)
            {
                x0 = std::min(x0, out[i].x);
                x1 = std::max(x1, out[i].x);
                y0 = std::min(y0, out[i].y);
                y1 = std::max(y1, out[i].y);
                far = far && out[i].z >= 0.99999f; // the largest Z24 / Z32 value
            }
            // 3D (widescreen presentation): depth-tested, not at the far plane
            if (s.zte && s.ztst >= 2u && !far)
                m_frame->had3d = true;
            // widescreen: the HUD keeps its 4:3 shape in the middle (gsHwSetHudSqueeze) while the picture is shown
            // wide - draws at the far plane, except full-width ones (sky, fades) and the screen effects that sample the
            // frame (drawn in strips). The scissor goes with them (the radar and menu labels are clipped by it).
            // [gta-recomp] With a HUD classifier (gsHwSetHudClassifier) the game's own HUD primitives are squeezed towards their
            // element's anchor instead, whatever their depth.
            const float squeeze = g_hudSqueeze.load(std::memory_order_relaxed);
            const GSHwAnchorFn classify = g_hudClassifier.load(std::memory_order_relaxed);
            bool hud = false; // a HUD primitive for the native layer
            float hudPivot = 0.0f, hudSqueeze = 1.0f; // its squeeze, applied in the layer (DrawCmd::hudSqueeze)
            // the classifier also names menus in frames without 3D (the pause menu); the squeeze is for 3D frames only.
            // [gta-recomp] A HUD layer draw records its squeeze in any widescreen frame and the layer applies it when the
            // frame turns out wide (decideShape); a draw squeezed into the buffer goes by the recording-time guess
            const bool widescreen = squeeze < 0.9999f;
            const bool wide = widescreen && frameWide();
            // [gta-recomp] full width: covering the screen and not clipped to a part of it. A menu's draw scissored to its
            // 4:3 area stays in it however large: Liberty City Stories' pause map zoomed in is a picture wider than the
            // screen (x -750..449 and beyond) clipped to x 80..558, under a dark box over the locked islands; taken as
            // full width it was stretched (and enlarged with gsHwSetFill2d) while the box was squeezed - the two
            // apart (the user, 2026-11-17).
            // Zoomed further the map's scissor opens to x 0..637 but stays y 0..367 (above the menu's buttons): the
            // whole height counts too.
            const bool fullWidth = x0 <= 1.0f && x1 >= 639.0f && s.scx0 == 0u && s.scx1 >= 630u && s.scy0 == 0u &&
                                   s.scy1 >= 440u;
            // The dark box over the map's locked islands keeps the menu's scissor (x 80..558) while the map zoomed in
            // opens its own to the screen: the map shows unshaded left of x 80 (or right of 558) - the game's own
            // seam, plain once the picture is wide. With gsHwSetFill2d the box is clipped as the map is: an
            // untextured draw reaching far past the menu's scissor gets the screen's.
            if (g_fill2d.load(std::memory_order_relaxed) && s.fbw == 10u && !s.tme && far && s.scx0 == 80u &&
                s.scx1 == 558u && (x0 < -100.0f || x1 > 740.0f))
            {
                s.scx0 = 0u;
                s.scx1 = 637u;
            }
            // [gta-recomp] gsHwSetFill2d: a full-screen picture of the game's (textured, not the frame itself; a loading
            // screen's illustration, a menu backdrop) is drawn to the full width of a wide picture: enlarged as much in
            // height about the middle, it keeps its shape and is cropped top and bottom (the user's choice, 2026-11-17)
            // What the game draws over that picture without a scissor of its own goes with it: the loading screen's
            // progress bar, placed under the logo painted into the picture (Liberty City Stories: one 512x512 texture
            // drawn at y -77..523; squeezed to the middle, the bar was drawn over the enlarged logo). The menus over a
            // backdrop keep their 4:3 shape: their draws are scissored to x 80..558 (the pause menu) - but not while it
            // changes page (its text was enlarged with the backdrop for a few frames: "shown double", the user,
            // 2026-11-17). So only untextured draws follow (the bar), and only while nothing textured came after the
            // picture (the menu's text and icons end it).
            bool followCover = false;
            if (wide && s.fbw == 10u && g_fill2d.load(std::memory_order_relaxed) && !m_frame->had3d)
            {
                const bool picture = s.tme && !s.texIsRt && fullWidth && y0 <= 1.0f && y1 >= 447.0f;
                if (picture)
                    m_frame->cover = true;
                else if (s.tme && far)
                    m_frame->cover = false;
                followCover = !picture && m_frame->cover && !s.tme && far && s.scx0 == 0u && s.scx1 >= 639u && !fullWidth;
                // enlarged about three quarters down, not the middle: the progress bar (y 392..410) stays on screen
                // (at 434 of 448 at 16:9; about the middle it went below the picture), the crop mostly at the top
                constexpr float kCoverPivot = 336.0f;
                // [gta-recomp] Only as much as the screen is wider than the PSP's (480x272): Liberty City Stories' pictures
                // were drawn for the PSP's wide screen and squeezed into 4:3 on the PS2, so stretched to the width of a
                // 16:9 screen they have their own shape back, whole. Enlarged to keep the 4:3 shape (1 / squeeze) they
                // were cropped by a quarter and still tall (the user, 2026-11-18: "recorta demasiado").
                constexpr float kPspAspect = 480.0f / 272.0f;
                const float aspect = (4.0f / 3.0f) / squeeze;
                const float enlarge = std::max(1.0f, aspect / kPspAspect);
                if (picture || followCover)
                    for (uint32_t i = 0; i < n; ++i)
                        out[i].y = kCoverPivot + (out[i].y - kCoverPivot) * enlarge;
            }
            if ((wide || classify) && s.fbw == 10u)
            {
                uint8_t anchor = GSHwAnchorNone;
                // [gta-recomp] only PATH2 (the game's Im2D) is HUD: a 3D triangle whose corners happen to land on HUD vertex
                // positions was taken into the HUD layer and squeezed (seen at 16:9 with the per-vertex path)
                if (classify && batch && gsDrawSourcePath(source) == 2u)
                {
                    float xy[2 * 8];
                    const uint32_t count = std::min<uint32_t>(batch->vertexCount, 8u);
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        xy[2 * i] = batch->vertices[i].x - ofx;
                        xy[2 * i + 1] = batch->vertices[i].y - ofy;
                    }
                    anchor = classify(xy, count);
                    if (anchor & GSHwAnchorMenu) // [gta-recomp] the game's menu: the frame may switch to 4:3 at once
                    {
                        m_frame->menu = true;
                        anchor &= static_cast<uint8_t>(~GSHwAnchorMenu);
                    }
                    hud = anchor != GSHwAnchorNone && g_hudLayer.load(std::memory_order_relaxed);
                }
                if (anchor == GSHwAnchorNone && far && !s.texIsRt && !fullWidth && wide && !followCover)
                    anchor = GSHwAnchorCentre;
                if (anchor != GSHwAnchorNone && anchor != GSHwAnchorStretch && (hud ? widescreen : wide))
                {
                    // x' = pivot + (x - pivot) * squeeze: the pivot stays where it is (an edge or the middle)
                    const float pivot = anchor == GSHwAnchorLeft ? 0.0f : anchor == GSHwAnchorRight ? 640.0f : 320.0f;
                    // [gta-recomp] the native layer squeezes after snapping to the PS2's pixels: squeezed first, a PS2 pixel
                    // spans several screen pixels (6 at 32:9) and the radar's scissor and corner mask rounded to different
                    // ones - a column of map beside the circle
                    if (hud)
                    {
                        hudPivot = pivot;
                        hudSqueeze = squeeze;
                    }
                    for (uint32_t i = 0; i < n && !hud; ++i)
                        out[i].x = pivot + (out[i].x - pivot) * squeeze;
                    if (!hud && (s.scx0 > 0u || s.scx1 < 639u))
                    {
                        // the squeezed scissor passes the pixels whose sample position falls in the squeezed span of
                        // the original pixels (GS: pixel X samples at X); outward rounding let the radar map show in
                        // a pixel column beside its corner mask
                        const float a = pivot + (s.scx0 - pivot) * squeeze, b = pivot + (s.scx1 + 1.0f - pivot) * squeeze;
                        const bool gs = gsPixelCentreOffset() > 0.0f;
                        s.scx0 = static_cast<uint16_t>(std::max(0.0f, gs ? std::ceil(a) : std::floor(a)));
                        s.scx1 = static_cast<uint16_t>(std::min(639.0f, std::ceil(b) - 1.0f));
                    }
                }
            }
            if (bookkeeping)
            {
                if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
                    noteDepthBuffer(s);
                if (batch && depthFill(*batch, s, out, n))
                    return;
                noteTarget(s.fbp, s.fbw, s.fpsm, out, n, s.scy1);
            }
            Frame &f = *m_frame;
            const CmdType cmdType = hud ? CmdType::HudDraw : CmdType::Draw;
            if (f.draws.empty() || f.cmds.empty() || f.cmds.back().type != cmdType || f.draws.back().source != source ||
                f.draws.back().hudPivot != hudPivot || f.draws.back().hudSqueeze != hudSqueeze ||
                std::memcmp(&f.draws.back().s, &s, sizeof(HwState)) != 0)
            {
                f.cmds.push_back({cmdType, static_cast<uint32_t>(f.draws.size())});
                f.draws.push_back({s, static_cast<uint32_t>(f.vertices.size()), 0u, source, hudPivot, hudSqueeze});
            }
            f.vertices.insert(f.vertices.end(), out, out + n);
            f.draws.back().count += n;
            ps2hle::g_gsVerticesRecorded += n; // [gta-recomp] PS2X_HLE_SURVEY
        }

        // [gta-recomp] A render target read 1:1: one texel per pixel, no rotation (VCS's copies of its picture: the shown
        // buffer, the self-copy over the sky, motion blur). The shader then reads the target at its own resolution
        // (sampleRtFull) - otherwise every copy brought the picture back to 640x448 and a higher internal resolution
        // was lost. Resampling reads (the bloom and trails downsamples, their blends back) keep PS2-texel sampling, so
        // those effects look as at 640x448. PS2X_HW_RT_FULL=0 = PS2-texel sampling everywhere.
        static bool rtFullScale()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_RT_FULL");
                return !(e && e[0] == '0');
            }();
            return on;
        }

        static bool isOneToOne(const HwState &s, const HwVertex *v, uint32_t n)
        {
            if (n < 3u || s.mode != 0u)
                return false;
            const float su = s.fst ? 1.0f : static_cast<float>(s.tw), sv = s.fst ? 1.0f : static_cast<float>(s.th);
            auto u = [&](const HwVertex &p) { return p.s / p.q * su; };
            auto w = [&](const HwVertex &p) { return p.t / p.q * sv; };
            const double x1 = v[1].x - v[0].x, y1 = v[1].y - v[0].y, x2 = v[2].x - v[0].x, y2 = v[2].y - v[0].y;
            const double det = x1 * y2 - x2 * y1;
            if (std::fabs(det) < 1e-6)
                return false;
            const double u1 = u(v[1]) - u(v[0]), u2 = u(v[2]) - u(v[0]), v1 = w(v[1]) - w(v[0]), v2 = w(v[2]) - w(v[0]);
            const double dudx = (u1 * y2 - u2 * y1) / det, dudy = (u2 * x1 - u1 * x2) / det;
            const double dvdx = (v1 * y2 - v2 * y1) / det, dvdy = (v2 * x1 - v1 * x2) / det;
            constexpr double tol = 0.01; // the self-copy maps 448 rows to 450 texels (1.004)
            return std::fabs(dudx - 1.0) < tol && std::fabs(dvdy - 1.0) < tol && std::fabs(dudy) < tol && std::fabs(dvdx) < tol;
        }

        // [gta-recomp] A minifying, axis-aligned copy of another render target into a target named for filtering
        // (gsHwSetTargetFilter: VCS's reflection map, 640x448 onto 128x128): rtFull 2 with one target pixel's footprint
        // in source texels and the extent it reads. The executor's draw reads it filtered when the target's mode says so
        // (atstArefAfailRt.w 3); otherwise it is drawn as before.
        static void markFiltered(HwState &s, const HwVertex *v, uint32_t n)
        {
            if (n < 3u || s.mode != 0u)
                return;
            const float su = s.fst ? 1.0f : static_cast<float>(s.tw), sv = s.fst ? 1.0f : static_cast<float>(s.th);
            auto u = [&](const HwVertex &p) { return p.s / p.q * su; };
            auto w = [&](const HwVertex &p) { return p.t / p.q * sv; };
            const double x1 = v[1].x - v[0].x, y1 = v[1].y - v[0].y, x2 = v[2].x - v[0].x, y2 = v[2].y - v[0].y;
            const double det = x1 * y2 - x2 * y1;
            if (std::fabs(det) < 1e-6)
                return;
            const double u1 = u(v[1]) - u(v[0]), u2 = u(v[2]) - u(v[0]), v1 = w(v[1]) - w(v[0]), v2 = w(v[2]) - w(v[0]);
            const double dudx = (u1 * y2 - u2 * y1) / det, dudy = (u2 * x1 - u1 * x2) / det;
            const double dvdx = (v1 * y2 - v2 * y1) / det, dvdy = (v2 * x1 - v1 * x2) / det;
            if (std::fabs(dudy) > 0.01 || std::fabs(dvdx) > 0.01 || (std::fabs(dudx) < 1.5 && std::fabs(dvdy) < 1.5))
                return; // rotated, or not a reduction
            float umax = 0.0f, vmax = 0.0f;
            for (uint32_t i = 0; i < n; ++i)
            {
                umax = std::max(umax, u(v[i]));
                vmax = std::max(vmax, w(v[i]));
            }
            s.rtFull = 2u;
            s.filterX4 = static_cast<uint8_t>(std::clamp(std::lround(std::fabs(dudx) * 4.0), 1l, 255l));
            s.filterY4 = static_cast<uint8_t>(std::clamp(std::lround(std::fabs(dvdy) * 4.0), 1l, 255l));
            s.filterU = static_cast<uint16_t>(std::clamp(std::lround(umax), 1l, 2048l));
            s.filterV = static_cast<uint16_t>(std::clamp(std::lround(vmax), 1l, 2048l));
        }

        struct DepthInfo // [gta-recomp] depth buffers seen in use (see depthFill)
        {
            uint32_t zpsm = 0, fbw = 1, height = 1; // height: lowest scissor row + 1 of the draws using it
        };

        // [gta-recomp] Games clear Z by drawing a flat colour sprite into the depth buffer's memory. VCS (Z24 640x448
        // at zbp 280) draws one 640x224 CT32 sprite with FBP = 280 and ZBP = 350, Z test ALWAYS, Z write on: the colour
        // write clears the first half of the Z buffer's pages, its own depth write (Z 0 at page 350 onwards) the second
        // half. Our depth buffers are GPU textures, not VRAM, so both writes become depth clears of the rows of the real
        // depth buffer whose pages they cover. Without this the bottom half of the Z buffer kept stale depth: the world
        // vanished wherever the camera had moved (ground and sky gone when driving, after camera cuts).
        bool depthFill(const GSPrimitiveBatch &batch, const HwState &s, const HwVertex *v, uint32_t n)
        {
            if (!depthBufferAt(s.fbp) || s.tme || s.abe || s.fbmsk != 0u)
                return false;
            if (s.fpsm != GS_PSM_CT32 && s.fpsm != GS_PSM_CT24 && s.fpsm != GS_PSM_CT16 && s.fpsm != GS_PSM_CT16S)
                return false;
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            for (uint32_t i = 0; i < n; ++i)
            {
                x0 = std::min(x0, v[i].x);
                x1 = std::max(x1, v[i].x);
                y0 = std::min(y0, v[i].y);
                y1 = std::max(y1, v[i].y);
            }
            // VCS draws the clear as 40 narrow column strips; each clears whole rows here (the strips together
            // cover them anyway), so the x extent is not checked
            (void)x0;
            (void)x1;
            y0 = std::max(y0, static_cast<float>(s.scy0));
            y1 = std::min(y1, static_cast<float>(s.scy1) + 1.0f);
            if (y1 <= y0)
                return true;
            const GSVertex &last = batch.vertices[batch.vertexCount - 1u];
            const uint32_t rgba = last.r | (uint32_t(last.g) << 8) | (uint32_t(last.b) << 16) | (uint32_t(last.a) << 24);
            // the colour write
            fillDepthPages(s.fbp, s.fbw, s.fpsm, y0, y1, [&](uint32_t zpsm) {
                return (zpsm == GS_PSM_Z32) ? static_cast<float>(rgba / 4294967296.0)
                     : (zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S) ? (rgba & 0xFFFFu) / 65536.0f
                                                                   : (rgba & 0xFFFFFFu) / 16777216.0f;
            });
            // the draw's own depth write, when it lands inside a depth buffer too
            if (s.zte && s.ztst == 1u && !s.zmsk)
            {
                const float z = v[n - 1u].z;
                fillDepthPages(s.zbp, s.fbw, s.zpsm, y0, y1, [&](uint32_t) { return z; });
            }
            return true;
        }

        // The depth buffer whose pages contain `page`, if any.
        const std::pair<const uint32_t, DepthInfo> *depthBufferAt(uint32_t page) const
        {
            for (const auto &entry : m_depthBufs)
            {
                uint32_t zpw, zph;
                pageSize(entry.second.zpsm, zpw, zph);
                const uint32_t perRow = std::max<uint32_t>(1u, (std::max<uint32_t>(entry.second.fbw, 1u) * 64u + zpw - 1u) / zpw);
                if (page >= entry.first && page < entry.first + perRow * ((entry.second.height + zph - 1u) / zph))
                    return &entry;
            }
            return nullptr;
        }

        // Rows y0..y1 of a buffer at `base` (width fbw, format psm) as a depth clear of the depth buffer holding them.
        template <typename ValueFn>
        void fillDepthPages(uint32_t base, uint32_t fbw, uint32_t psm, float y0, float y1, ValueFn value)
        {
            const auto *depth = depthBufferAt(base);
            if (!depth)
                return;
            const DepthInfo &di = depth->second;
            uint32_t pw, ph, zpw, zph;
            pageSize(psm, pw, ph);
            pageSize(di.zpsm, zpw, zph);
            const uint32_t perRow = std::max<uint32_t>(1u, (std::max<uint32_t>(fbw, 1u) * 64u + pw - 1u) / pw);
            const uint32_t depthPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(di.fbw, 1u) * 64u + zpw - 1u) / zpw);
            const uint32_t pageFirst = base - depth->first + static_cast<uint32_t>(y0) / ph * perRow;
            const uint32_t pageLast = base - depth->first + (static_cast<uint32_t>(y1) + ph - 1u) / ph * perRow; // exclusive
            DepthFillCmd fill;
            fill.zbp = depth->first;
            fill.width = di.fbw * 64u;
            fill.y0 = pageFirst / depthPerRow * zph;
            fill.y1 = (pageLast + depthPerRow - 1u) / depthPerRow * zph;
            fill.value = value(di.zpsm);
            static int logged = 0;
            static const bool hwDebug = std::getenv("PS2X_HW_DEBUG") != nullptr; // [gta-recomp] read once
            if (hwDebug && logged++ < 8)
                std::fprintf(stderr, "[gs-hw] depth fill: base=%u fbw=%u psm=%u y=%.0f..%.0f -> zbp=%u zpsm=%u rows %u..%u value %f\n", base,
                             fbw, psm, y0, y1, fill.zbp, di.zpsm, fill.y0, fill.y1, fill.value);
            Frame &f = *m_frame;
            f.cmds.push_back({CmdType::DepthFill, static_cast<uint32_t>(f.depthFills.size())});
            f.depthFills.push_back(fill);
            static int extra = 0; // a clear is two fills per frame; more would be a misread draw
            if (f.depthFills.size() > 2u && hwDebug && extra++ < 20)
                std::fprintf(stderr, "[gs-hw] unexpected depth fill #%zu this frame: base=%u fbw=%u psm=%u rows %u..%u\n", f.depthFills.size(),
                             base, fbw, psm, fill.y0, fill.y1);
        }

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && tex0.cld != 0u && m_loggedTransfers < 400u)
            {
                ++m_loggedTransfers;
                std::fprintf(stderr, "[gs-hw] clut cld=%u cbp=%u cpsm=%u csm=%u csa=%u psm=%u\n", tex0.cld, tex0.cbp, tex0.cpsm, tex0.csm,
                             tex0.csa, tex0.psm);
            }
            if (tex0.cld != 0u && loadClutFromQueuedUpload(tex0, texclut))
            {
                ++m_texStateVersion;
                return;
            }
            if (tex0.cld != 0u)
            {
                const bool eightBit = tex0.psm == GS_PSM_T8 || tex0.psm == GS_PSM_T8H;
                if (materializeRectKeepTransfer(tex0.cpsm, tex0.cbp, 1u, 0u, 0u, eightBit ? 16u : 8u, eightBit ? 16u : 2u))
                    ++m_lazyWhy[0];
            }
            m_cpu.LoadClut(tex0, texclut);
            ++m_texStateVersion;
        }

        // [gta-recomp] docs/FULLY_NATIVE.md step 3c: a texture decoded on a cache miss from the queued upload that wrote it,
        // not from CPU VRAM. Each texel is read at its own VRAM address (GSMem::PixelBits) out of the upload's pixels at
        // theirs - the GS's own relation between the two formats, so a T8 texture the game sent as CT32 decodes too -
        // then converted as DecodeTexture does (CLUT / TEXA). Used when one queued upload is the latest writer of every
        // block the texture reads and holds every texel; otherwise VRAM as before. PS2X_HW_DECODE_FROM_UPLOAD=0: always
        // VRAM. PS2X_HW_DECODE_VERIFY=1: the VRAM decode runs as well and every pixel is compared.
        bool decodeFromQueuedUpload(const GSDrawState &d, TexCreate &texture, bool mipChain)
        {
            auto &out = texture.pixels;
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_DECODE_FROM_UPLOAD");
                return !(e && e[0] == '0');
            }();
            static const bool verify = std::getenv("PS2X_HW_DECODE_VERIFY") != nullptr;
            if (!on || m_pendingUploads.empty())
                return false;
            const GSTex0Reg &t = d.context.tex0;
            const uint32_t w = d.textureWidth, h = d.textureHeight;
            m_scratchRead.clear();
            rectBlocks(t.psm, t.tbp0, t.tbw, 0u, 0u, w, h, m_scratchRead, nullptr);
            const PendingUpload *source = soleQueuedWriter(m_scratchRead);
            if (!source)
                return false;
            const GSTransferCommand &c = source->cmd;
            const uint32_t ubits = static_cast<uint32_t>(transferBitsPerPixel(c.bitbltbuf.dpsm));
            if (ubits != 32u && ubits != 16u && ubits != 8u && ubits != 4u)
                return false;
            const uint32_t uw = c.trxreg.rrw, uh = c.trxreg.rrh;
            // [gta-recomp] (2026-10-26) the upload wrote the texture in its own format, at its base, width and origin: the
            // texel at (x, y) is the upload's pixel at (x, y) - the swizzle maps both to the same VRAM bits - as long as no
            // row is wider than the buffer (where addresses alias). The texels straight from the pixels, without three
            // GSMem::PixelBits per texel (most of the GS stage's time in a texture-streaming burst). PS2X_HW_DECODE_FAST=0:
            // the general mapping always.
            static const bool fast = [] {
                const char *e = std::getenv("PS2X_HW_DECODE_FAST");
                return !(e && e[0] == '0');
            }();
            if (fast && c.bitbltbuf.dpsm == t.psm && c.bitbltbuf.dbp == t.tbp0 && c.bitbltbuf.dbw == t.tbw && c.trxpos.dsax == 0u &&
                c.trxpos.dsay == 0u && uw >= w && uh >= h && t.tbw != 0u && uw <= t.tbw * 64u &&
                static_cast<uint64_t>(uw) * uh * ubits <= static_cast<uint64_t>(source->data.size()) * 8u)
            {
                uint32_t width = 0, bit = 0;
                if (!GSMem::PixelBits(t.psm, t.tbp0, t.tbw, 0u, 0u, bit, width) || width != ubits)
                    goto general; // (a format whose texels are not the upload's whole pixels: P8H / P4HL / P4HH)
                thread_local std::vector<uint32_t> direct;
                direct.resize(static_cast<size_t>(w) * h);
                const uint8_t *px = source->data.data();
                for (uint32_t y = 0; y < h; ++y)
                {
                    const size_t row = static_cast<size_t>(y) * uw;
                    uint32_t *o = direct.data() + static_cast<size_t>(y) * w;
                    if (ubits == 32u)
                        std::memcpy(o, px + row * 4u, static_cast<size_t>(w) * 4u);
                    else if (ubits == 16u)
                        for (uint32_t x = 0; x < w; ++x)
                        {
                            uint16_t v;
                            std::memcpy(&v, px + (row + x) * 2u, 2);
                            o[x] = v;
                        }
                    else if (ubits == 8u)
                        for (uint32_t x = 0; x < w; ++x)
                            o[x] = px[row + x];
                    else // 4 bits, low nibble first
                        for (uint32_t x = 0; x < w; ++x)
                            o[x] = (px[(row + x) >> 1] >> (((row + x) & 1u) * 4u)) & 0xFu;
                }
                m_cpu.DecodeTextureFromTexels(d, direct, out);
                ++m_decodeFromUpload;
                ++m_decodeFast;
                if (verify)
                {
                    std::vector<uint32_t> fromVram;
                    materializeRectKeepTransfer(t.psm, t.tbp0, t.tbw, 0u, 0u, w, h);
                    m_cpu.DecodeTexture(d, fromVram);
                    ++(fromVram == out ? m_decodeVerifySame : m_decodeVerifyDiffer);
                    if ((m_decodeVerifySame + m_decodeVerifyDiffer) % 500u == 0u)
                        std::fprintf(stderr, "[gs-hw] textures from upload checked: %llu the same as from VRAM, %llu differ\n",
                                     (unsigned long long)m_decodeVerifySame, (unsigned long long)m_decodeVerifyDiffer);
                }
                return true;
            }
        general:
            thread_local std::vector<uint32_t> texels;
            static const bool cacheLayouts = [] {
                const char *e = std::getenv("PS2X_HW_UPLOAD_LAYOUT_CACHE");
                return e && *e == '1';
            }();
            std::shared_ptr<const gsUploadLayout::Map> map;
            if (cacheLayouts && c.direction == 0 && c.trxpos.dir == 0 && c.bitbltbuf.dpsm != t.psm)
            {
                const gsUploadLayout::Key key{{c.bitbltbuf.dpsm, c.bitbltbuf.dbp, c.bitbltbuf.dbw, c.trxpos.dsax, c.trxpos.dsay, uw, uh},
                                              {t.psm, t.tbp0, t.tbw, 0u, 0u, w, h}};
                const auto start = ps2x::hostNow();
                const auto builds = m_uploadLayouts.builds;
                map = m_uploadLayouts.get(key, source->data.size(), [&](auto upload, auto texture) {
                    // soleQueuedWriter above already validated the texture's blocks this time.
                    return !overlapsLayoutTarget(upload.first, upload.end) && !overlapsLayoutTarget(texture.first, texture.end);
                });
                if (m_uploadLayouts.builds != builds)
                    m_layoutBuildUs += std::chrono::duration_cast<std::chrono::microseconds>(ps2x::hostNow() - start).count();
                if (map && !verify && makeTextureEarly(texture, mipChain, &d, source->data, map))
                {
                    m_layoutUs += std::chrono::duration_cast<std::chrono::microseconds>(ps2x::hostNow() - start).count();
                    ++m_decodeFromUpload;
                    ++m_decodeCrossFormat;
                    ++m_layoutJobs;
                    return true;
                }
                if (map)
                    map->unpack(source->data, texels);
                m_layoutUs += std::chrono::duration_cast<std::chrono::microseconds>(ps2x::hostNow() - start).count();
            }
            if (!map)
            {
                // the upload's pixels by VRAM address (in units of its own pixels)
                uint32_t lo = ~0u, hi = 0u;
                for (uint32_t pass = 0; pass < 2u; ++pass)
                {
                    for (uint32_t v = 0; v < uh; ++v)
                        for (uint32_t u = 0; u < uw; ++u)
                        {
                            uint32_t bit = 0, width = 0;
                            if (!GSMem::PixelBits(c.bitbltbuf.dpsm, c.bitbltbuf.dbp, c.bitbltbuf.dbw, c.trxpos.dsax + u, c.trxpos.dsay + v, bit, width))
                                return false;
                            const uint32_t key = bit / ubits;
                            if (pass == 0u)
                            {
                                lo = std::min(lo, key);
                                hi = std::max(hi, key);
                            }
                            else
                                m_scratchPixelAt[key - lo] = static_cast<int32_t>(v * uw + u);
                        }
                    if (pass == 0u)
                    {
                        if (lo > hi || hi - lo > (64u << 20) / 4u)
                            return false;
                        m_scratchPixelAt.assign(hi - lo + 1u, -1);
                    }
                }
                // each texel's bits out of the upload's pixel holding them
                texels.resize(static_cast<size_t>(w) * h);
                const uint8_t *bytes = source->data.data();
                const size_t dataBits = source->data.size() * 8u;
                for (uint32_t y = 0; y < h; ++y)
                    for (uint32_t x = 0; x < w; ++x)
                    {
                        uint32_t bit = 0, width = 0;
                        if (!GSMem::PixelBits(t.psm, t.tbp0, t.tbw, x, y, bit, width) || width > 32u)
                            return false;
                        const uint32_t key = bit / ubits, within = bit % ubits;
                        if (key < lo || key > hi || within + width > ubits || m_scratchPixelAt[key - lo] < 0)
                            return false; // a texel the upload does not hold
                        const size_t at = static_cast<size_t>(m_scratchPixelAt[key - lo]) * ubits + within;
                        if (at + width > dataBits)
                            return false;
                        uint64_t word = 0;
                        std::memcpy(&word, bytes + at / 8u, std::min<size_t>(8u, source->data.size() - at / 8u));
                        texels[static_cast<size_t>(y) * w + x] = static_cast<uint32_t>((word >> (at % 8u)) & ((width >= 32u) ? 0xFFFFFFFFull : ((1ull << width) - 1ull)));
                    }
            }
            m_cpu.DecodeTextureFromTexels(d, texels, out);
            ++m_decodeFromUpload;
            if (c.bitbltbuf.dpsm != t.psm)
                ++m_decodeCrossFormat;
            if (verify)
            {
                std::vector<uint32_t> fromVram;
                materializeRectKeepTransfer(t.psm, t.tbp0, t.tbw, 0u, 0u, w, h);
                m_cpu.DecodeTexture(d, fromVram);
                const bool same = fromVram == out;
                ++(same ? m_decodeVerifySame : m_decodeVerifyDiffer);
                if (map)
                    ++(same ? m_layoutVerifySame : m_layoutVerifyDiffer);
                if (!same && m_decodeVerifyDiffer <= 8u)
                {
                    size_t k = 0;
                    while (k < out.size() && k < fromVram.size() && out[k] == fromVram[k])
                        ++k;
                    std::fprintf(stderr, "[gs-hw] texture from upload differs: tbp %u tbw %u psm %u %ux%u from upload dpsm %u %ux%u at (%u, %u); "
                                         "first at texel %zu: %08x vs VRAM %08x\n", t.tbp0, t.tbw, t.psm, w, h, c.bitbltbuf.dpsm, uw, uh,
                                 c.trxpos.dsax, c.trxpos.dsay, k, k < out.size() ? out[k] : 0u, k < fromVram.size() ? fromVram[k] : 0u);
                }
                if ((m_decodeVerifySame + m_decodeVerifyDiffer) % 500u == 0u)
                    std::fprintf(stderr, "[gs-hw] textures from upload checked: %llu the same as from VRAM, %llu differ\n",
                                 (unsigned long long)m_decodeVerifySame, (unsigned long long)m_decodeVerifyDiffer);
            }
            return true;
        }

        // [gta-recomp] docs/FULLY_NATIVE.md step 3: a CLUT load reads its palette from the queued upload that wrote it - the
        // linear rectangle the game sent - instead of writing that upload (and every queued upload overlapping it) into
        // CPU VRAM to read it back. VCS uploads each texture's CLUT with the texture on every bind, so this was ~80% of
        // the swizzled VRAM writes while driving. Used when one queued whole upload at the CLUT's base, in its format,
        // is the latest writer of every block the load reads and covers the pixels it reads; otherwise VRAM as before.
        // PS2X_HW_CLUT_FROM_UPLOAD=0: always VRAM. PS2X_HW_CLUT_VERIFY=1: the VRAM load runs as well and the 512 CLUT
        // entries are compared.
        bool loadClutFromQueuedUpload(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_CLUT_FROM_UPLOAD");
                return !(e && e[0] == '0');
            }();
            static const bool verify = std::getenv("PS2X_HW_CLUT_VERIFY") != nullptr;
            if (!on || m_pendingUploads.empty())
                return false;
            const bool eightBit = tex0.psm == GS_PSM_T8 || tex0.psm == GS_PSM_T8H;
            const bool csm2 = tex0.csm != 0u;
            const uint32_t bw = csm2 ? std::max<uint32_t>(texclut.cbw, 1u) : 1u;
            const uint32_t x0 = csm2 ? texclut.cou * 16u : 0u, y0 = csm2 ? texclut.cov : 0u;
            const uint32_t w = csm2 ? (eightBit ? 256u : 16u) : (eightBit ? 16u : 8u), h = csm2 ? 1u : (eightBit ? 16u : 2u);
            m_scratchRead.clear();
            rectBlocks(tex0.cpsm, tex0.cbp, bw, x0, y0, w, h, m_scratchRead, nullptr);
            const PendingUpload *source = soleQueuedWriter(m_scratchRead);
            if (!source)
                return false;
            const GSTransferCommand &c = source->cmd;
            if (c.bitbltbuf.dbp != tex0.cbp || c.bitbltbuf.dpsm != tex0.cpsm || c.trxpos.dsax != 0u || c.trxpos.dsay != 0u ||
                (c.bitbltbuf.dpsm != GS_PSM_CT32 && c.bitbltbuf.dpsm != GS_PSM_CT16))
                return false;
            const int loaded = m_cpu.LoadClutFromRect(tex0, texclut, source->data.data(), c.trxreg.rrw, c.trxreg.rrh);
            if (loaded < 0)
                return false;
            ++m_clutFromUpload;
            if (verify && loaded > 0)
            {
                const std::array<uint16_t, 512> fromUpload = m_cpu.ClutEntries();
                materializeRectKeepTransfer(tex0.cpsm, tex0.cbp, bw, x0, y0, w, h);
                m_cpu.ReloadClutFromVram(tex0, texclut);
                const bool same = fromUpload == m_cpu.ClutEntries();
                ++(same ? m_clutVerifySame : m_clutVerifyDiffer);
                if (!same && m_clutVerifyDiffer <= 8u)
                    std::fprintf(stderr, "[gs-hw] clut from upload differs: cbp %u cpsm %u csm %u csa %u psm %u upload %ux%u\n", tex0.cbp,
                                 tex0.cpsm, tex0.csm, tex0.csa, tex0.psm, c.trxreg.rrw, c.trxreg.rrh);
                if ((m_clutVerifySame + m_clutVerifyDiffer) % 100000u == 0u)
                    std::fprintf(stderr, "[gs-hw] clut from upload checked: %llu the same as from VRAM, %llu differ\n",
                                 (unsigned long long)m_clutVerifySame, (unsigned long long)m_clutVerifyDiffer);
            }
            return true;
        }

        void BeginTransfer(const GSTransferCommand &command) override
        {
            if (command.direction != 0u) // local -> host / local -> local read VRAM right away
                materializeAll();
            m_transfer = command;
            m_cpu.BeginTransfer(command);
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && m_loggedTransfers < 400u)
            {
                ++m_loggedTransfers;
                std::fprintf(stderr, "[gs-hw] transfer dir=%u sbp=%u sbw=%u spsm=%u ss=%u,%u -> dbp=%u dbw=%u dpsm=%u ds=%u,%u size=%ux%u\n",
                             command.direction, command.bitbltbuf.sbp, command.bitbltbuf.sbw, command.bitbltbuf.spsm,
                             command.trxpos.ssax, command.trxpos.ssay, command.bitbltbuf.dbp, command.bitbltbuf.dbw,
                             command.bitbltbuf.dpsm, command.trxpos.dsax, command.trxpos.dsay, command.trxreg.rrw, command.trxreg.rrh);
            }
            if (command.direction == 2u) // local -> local: destination pages change
                touchTransferDest();
        }

        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && m_transfer.bitbltbuf.dbp >= 13584u && m_transfer.bitbltbuf.dbp < 13600u && m_loggedTransfers < 400u)
            {
                std::fprintf(stderr, "[gs-hw]   data %u bytes: %02x%02x%02x%02x %02x%02x%02x%02x\n", sizeBytes, data[0], data[1], data[2],
                             data[3], data[4], data[5], data[6], data[7]);
                static int dumpedCluts = 0;
                if (sizeBytes == 1024u && dumpedCluts < 8)
                {
                    char name[32];
                    std::snprintf(name, sizeof(name), "hw_clut%d.bin", dumpedCluts++);
                    if (FILE *f = std::fopen(name, "wb"))
                    {
                        std::fwrite(data, 1, sizeBytes, f);
                        std::fclose(f);
                    }
                }
            }
            if (debug && sizeBytes >= 65536u)
            {
                uint64_t h = 1469598103934665603ull;
                for (uint32_t i = 0; i < sizeBytes; ++i)
                    h = (h ^ data[i]) * 1099511628211ull;
                std::fprintf(stderr, "[gs-hw] upload %u bytes dpsm=%u fnv=%016llx first=%02x%02x%02x%02x%02x%02x%02x%02x\n", sizeBytes,
                             m_transfer.bitbltbuf.dpsm, static_cast<unsigned long long>(h), data[0], data[1], data[2], data[3], data[4],
                             data[5], data[6], data[7]);
                static int dumped = 0;
                if (dumped < 8 && sizeBytes == 262144u)
                {
                    char name[32];
                    std::snprintf(name, sizeof(name), "hw_upload%d.bin", dumped++);
                    if (FILE *f = std::fopen(name, "wb"))
                    {
                        std::fwrite(data, 1, sizeBytes, f);
                        std::fclose(f);
                    }
                }
            }
            // [gta-recomp] No data: VCS's upload header packet ends with the IMAGE tag and the pixels follow in the next DIRECT
            // (PS2Memory::submitVif1DirectData), so the front end hands over 0 bytes first. Nothing is written - and nothing
            // queued may be forced out or have its page generations bumped for it (it was ~240k forced writes / 5 s driving).
            if (sizeBytes == 0u)
                return;
            // [gta-recomp] the raster this upload sends (gsHwSetUploadSource), when its size says it is that one
            const uint32_t raster = t_uploadSourceBytes == sizeBytes ? t_uploadSourceAddress : 0u;
            t_uploadSourceBytes = 0u;
            // [gta-recomp] Games re-send the same textures every frame. A whole-transfer upload identical to the last
            // one to the same place, with nothing else written to those pages since, changes nothing: skip the
            // swizzled write and keep the page generations (so cached GPU textures stay valid).
            const GSTransferCommand &t = m_transfer;
            uint32_t first = 0, last = 0;
            pageRange(t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.bitbltbuf.dpsm, t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw, t.trxreg.rrh,
                      first, last);
            const uint64_t bitsPerPixel = transferBitsPerPixel(t.bitbltbuf.dpsm);
            const bool wholeTransfer = bitsPerPixel != 0u && last <= kPages &&
                                       static_cast<uint64_t>(t.trxreg.rrw) * t.trxreg.rrh * bitsPerPixel / 8u == sizeBytes;
            uint64_t uploadKey = 0, dataHash = 0;
            { // PS2X_HW_UPSTATS=1: upload kinds every 5 s
                static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
                static uint64_t whole = 0, partial = 0, bytesWhole = 0, bytesPartial = 0;
                static auto last = ps2x::hostNow();
                if (stats)
                {
                    (wholeTransfer ? whole : partial) += 1;
                    (wholeTransfer ? bytesWhole : bytesPartial) += sizeBytes;
                    if (!wholeTransfer && partial < 20)
                        std::fprintf(stderr, "[upload] partial: %u bytes, rect %ux%u psm %u (expects %llu)\n", sizeBytes, t.trxreg.rrw,
                                     t.trxreg.rrh, t.bitbltbuf.dpsm,
                                     static_cast<unsigned long long>(uint64_t(t.trxreg.rrw) * t.trxreg.rrh * bitsPerPixel / 8u));
                    const auto now = ps2x::hostNow();
                    if (now - last > std::chrono::seconds(5))
                    {
                        last = now;
                        std::fprintf(stderr, "[upload] whole %llu (%llu KB) partial %llu (%llu KB) skipped %llu\n",
                                     (unsigned long long)whole, (unsigned long long)(bytesWhole >> 10), (unsigned long long)partial,
                                     (unsigned long long)(bytesPartial >> 10), (unsigned long long)m_skippedUploads);
                        whole = partial = bytesWhole = bytesPartial = 0;
                        m_skippedUploads = 0;
                    }
                }
            }
            // [gta-recomp] Compare a still-live upload at the same destination before hashing.
            // An ID is only a hint. The rectangle determines the block list, and a later partial
            // writer can invalidate a block even when the live count hasn't changed.
            static const int pendingSkip = [] {
                const char *e = std::getenv("PS2X_HW_PENDING_SKIP");
                return !e ? 1 : *e == '0' ? 0 : *e == 'v' ? 2 : 1;
            }();
            bool wouldSkip = false;
            if (m_pendingCompare && pendingSkip == 1 && wholeTransfer && !m_pendingUploads.empty())
            {
                const auto at = m_uploadAt.find(t.bitbltbuf.dbp);
                const PendingUpload *u = at == m_uploadAt.end() ? nullptr : pendingById(at->second.pendingId);
                if (u && u->data.size() == sizeBytes && u->live == u->blocks.size() &&
                    sameUploadRect(u->cmd, t) && !overlapsRenderTarget(first, last))
                {
                    ++m_compareProbes;
                    m_compareBytesProbed += sizeBytes; // [gta-recomp] memcmp input length, including misses
                    wouldSkip = std::memcmp(u->data.data(), data, sizeBytes) == 0 && soleQueuedWriter(u->blocks) == u;
                    if (wouldSkip)
                    {
                        ++m_compareHits;
                        m_compareBytes += sizeBytes;
                        if (m_pendingCompare == 1)
                        {
                            ++m_skippedUploads;
                            return;
                        }
                    }
                }
            }
            if (wholeTransfer)
            {
                uploadKey = mix64(mix64(0x51ull, t.bitbltbuf.dbp | (uint64_t(t.bitbltbuf.dbw) << 16) | (uint64_t(t.bitbltbuf.dpsm) << 24) |
                                                     (uint64_t(t.trxpos.dsax) << 32) | (uint64_t(t.trxpos.dsay) << 48)),
                                  t.trxreg.rrw | (uint64_t(t.trxreg.rrh) << 16) | (uint64_t(sizeBytes) << 32));
                dataHash = hashBytes(data, sizeBytes);
                auto it = m_uploads.find(uploadKey);
                if (it != m_uploads.end() && it->second.hash == dataHash && it->second.first == first && it->second.gens.size() == last - first)
                {
                    bool untouched = true;
                    for (uint32_t p = first; p < last && untouched; ++p)
                        untouched = m_pageGen[p] == it->second.gens[p - first];
                    if (untouched)
                    {
                        ++m_skippedUploads;
                        return;
                    }
                }
            }
            const uint32_t dpsm = t.bitbltbuf.dpsm;
            // [gta-recomp] A re-send identical to the upload still queued as the latest writer of every block it
            // touches (none of them written since) changes nothing: skipped. The page check above fails for LCS, which
            // sends a texture and then its CLUT into another block of the same page before every draw (~16,000 uploads
            // a frame in dense views, most of them the texture or CLUT just sent; docs/LCS.md "Dense views").
            // PS2X_HW_PENDING_SKIP=0: off; =verify: compared byte for byte instead of skipped ([pending-skip] lines).
            if (pendingSkip && wholeTransfer && lazyUploadsEnabled() && !m_pendingUploads.empty() &&
                (dpsm == GS_PSM_T4 || dpsm == GS_PSM_T8 || dpsm == GS_PSM_CT32 || dpsm == GS_PSM_CT16))
            {
                auto at = m_uploadAt.find(t.bitbltbuf.dbp);
                if (at != m_uploadAt.end() && at->second.hash == dataHash && at->second.dbw == t.bitbltbuf.dbw &&
                    at->second.dpsm == dpsm && at->second.x == t.trxpos.dsax && at->second.y == t.trxpos.dsay &&
                    at->second.w == t.trxreg.rrw && at->second.h == t.trxreg.rrh && !overlapsRenderTarget(first, last))
                {
                    // [gta-recomp] Reuse geometry only. A partial write may have changed the latest writer.
                    const auto &blocks = pendingRectBlocks(t, at->second.pendingId, pendingSkip == 2 || m_pendingCompare == 2);
                    const PendingUpload *u = soleQueuedWriter(blocks);
                    if (u && u->hash == dataHash && u->data.size() == sizeBytes && u->live == u->blocks.size() &&
                        (&u->blocks == &blocks || u->blocks == blocks) && sameUploadRect(u->cmd, t))
                    {
                        if (pendingSkip == 1)
                        {
                            ++m_skippedUploads;
                            return;
                        }
                        static uint64_t same = 0, differ = 0;
                        (std::memcmp(u->data.data(), data, sizeBytes) == 0 ? same : differ) += 1;
                        static auto reportAt = ps2x::hostNow();
                        if (ps2x::hostNow() - reportAt > std::chrono::seconds(5))
                        {
                            reportAt = ps2x::hostNow();
                            std::fprintf(stderr, "[pending-skip] would skip %llu identical, %llu differ%c", (unsigned long long)same,
                                         (unsigned long long)differ, 10);
                        }
                    }
                }
            }
            // Verification runs the unmodified page and queued-writer checks above. Every proposed
            // skip must have returned through one of them. A missed opportunity is harmless.
            if (wouldSkip && ++m_compareMismatches == 1)
                std::fprintf(stderr, "[upload] pending compare disagrees with reference at dbp %u\n", t.bitbltbuf.dbp);
            uint64_t pendingId = kNoPending;
            if (wholeTransfer && sizeBytes != 0u && lazyUploadsEnabled() &&
                (dpsm == GS_PSM_T4 || dpsm == GS_PSM_T8 || dpsm == GS_PSM_CT32 || dpsm == GS_PSM_CT16) && !overlapsRenderTarget(first, last))
            {
                pendingId = deferUpload(data, sizeBytes, raster, dataHash);
            }
            else
            {
                { // PS2X_HW_UPSTATS=1: why an upload is written straight away
                    static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
                    if (stats)
                    {
                        static std::map<std::string, uint64_t> why;
                        static auto lastWhy = ps2x::hostNow();
                        char key[96];
                        std::snprintf(key, sizeof(key), "%s psm %u %ux%u %u bytes%s", !wholeTransfer ? "partial" : "whole", dpsm, t.trxreg.rrw, t.trxreg.rrh, sizeBytes,
                                      wholeTransfer && overlapsRenderTarget(first, last) ? " over a render target" : "");
                        ++why[key];
                        if (ps2x::hostNow() - lastWhy > std::chrono::seconds(5))
                        {
                            lastWhy = ps2x::hostNow();
                            std::vector<std::pair<uint64_t, std::string>> top;
                            for (const auto &[k, n] : why)
                                top.push_back({n, k});
                            std::sort(top.rbegin(), top.rend());
                            for (size_t i = 0; i < top.size() && i < 8u; ++i)
                                std::fprintf(stderr, "[upload] direct %llu: %s\n", (unsigned long long)top[i].first, top[i].second.c_str());
                            why.clear();
                        }
                    }
                }
                if (prepareDirectUpload() && ++m_lazyWhy[2])
                    m_cpu.BeginTransfer(m_transfer); // replaying queued uploads replaced the CPU backend's transfer state
                m_cpu.UploadImage(data, sizeBytes);
            }
            touchTransferDest();
            if (wholeTransfer)
            {
                UploadInfo &info = m_uploadAt[t.bitbltbuf.dbp];
                info.pendingId = pendingId;
                info.hash = dataHash;
                info.raster = raster;
                info.dbw = t.bitbltbuf.dbw;
                info.dpsm = t.bitbltbuf.dpsm;
                info.x = t.trxpos.dsax;
                info.y = t.trxpos.dsay;
                info.w = t.trxreg.rrw;
                info.h = t.trxreg.rrh;
                info.first = first;
                info.gens.assign(m_pageGen + first, m_pageGen + last);
                if (m_uploads.size() > 4096u)
                    m_uploads.clear();
                UploadRecord &rec = m_uploads[uploadKey];
                rec.hash = dataHash;
                rec.first = first;
                rec.gens.assign(m_pageGen + first, m_pageGen + last);
            }
        }

        static bool sameUploadRect(const GSTransferCommand &a, const GSTransferCommand &b)
        {
            return a.bitbltbuf.dbp == b.bitbltbuf.dbp && a.bitbltbuf.dbw == b.bitbltbuf.dbw &&
                   a.bitbltbuf.dpsm == b.bitbltbuf.dpsm && a.trxpos.dsax == b.trxpos.dsax &&
                   a.trxpos.dsay == b.trxpos.dsay && a.trxreg.rrw == b.trxreg.rrw && a.trxreg.rrh == b.trxreg.rrh;
        }

        static uint64_t transferBitsPerPixel(uint32_t psm)
        {
            switch (psm)
            {
            case GS_PSM_CT32: case GS_PSM_Z32: return 32u;
            case GS_PSM_CT24: case GS_PSM_Z24: return 24u;
            case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: return 16u;
            case GS_PSM_T8: case GS_PSM_T8H: return 8u;
            case GS_PSM_T4: case GS_PSM_T4HL: case GS_PSM_T4HH: return 4u;
            default: return 0u;
            }
        }

        static uint64_t hashBytes(const uint8_t *data, uint32_t size)
        {
            // [gta-recomp] four independent lanes (one multiply chain was the cost of hashing every streamed upload)
            uint64_t h[4] = {0x9E3779B97F4A7C15ull ^ size, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
            uint32_t i = 0;
            for (; i + 32u <= size; i += 32u)
                for (int l = 0; l < 4; ++l)
                {
                    uint64_t v;
                    std::memcpy(&v, data + i + l * 8u, 8);
                    h[l] = (h[l] ^ (v * 0xBF58476D1CE4E5B9ull)) * 0x94D049BB133111EBull;
                    h[l] ^= h[l] >> 29;
                }
            for (; i + 8u <= size; i += 8u)
            {
                uint64_t v;
                std::memcpy(&v, data + i, 8);
                h[0] = (h[0] ^ (v * 0xBF58476D1CE4E5B9ull)) * 0x94D049BB133111EBull;
                h[0] ^= h[0] >> 29;
            }
            for (; i < size; ++i)
                h[0] = (h[0] ^ data[i]) * 0x100000001B3ull;
            return mix64(mix64(mix64(h[0], h[1]), h[2]), h[3]);
        }

        // [gta-recomp] queued uploads' data buffers, kept with their capacity (an allocation and a free per streamed
        // texture before)
        std::vector<std::vector<uint8_t>> m_uploadBufferPool;
        void recycleUploadData(std::vector<uint8_t> &data)
        {
            if (m_uploadBufferPool.size() < 256u && data.capacity() <= (1u << 20))
            {
                data.clear();
                m_uploadBufferPool.push_back(std::move(data));
            }
            std::vector<uint8_t>().swap(data);
        }

        void Flush() override { m_cpu.Flush(); }
        void TextureFlush() override { m_cpu.TextureFlush(); }
        void Sync(GSSyncReason reason) override { m_cpu.Sync(reason); }
        PresentationFrame Present(const GSPresentationRequest &request) override { return m_cpu.Present(request); }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            materializeAllKeepTransfer();
            HwState s{};
            s.fbp = context.frame.fbp;
            s.fbw = context.frame.fbw;
            s.fpsm = context.frame.psm;
            s.scx0 = context.scissor.x0;
            s.scy0 = context.scissor.y0;
            s.scx1 = context.scissor.x1;
            s.scy1 = context.scissor.y1;
            Frame &f = *m_frame;
            f.cmds.push_back({CmdType::Clear, static_cast<uint32_t>(f.clears.size())});
            f.clears.push_back({s, rgba});
            m_cpu.ClearFramebuffer(context, rgba);
            return true;
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            materializeAllKeepTransfer();
            return m_cpu.ConsumeLocalToHostBytes(dst, maxBytes);
        }
        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            const_cast<HwBackend *>(this)->materializeAllKeepTransfer();
            return m_cpu.ReadVram(psm, base, bw, x, y);
        }
        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            materializeAllKeepTransfer();
            m_cpu.WriteVram(psm, base, bw, x, y, value);
        }
        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            const_cast<HwBackend *>(this)->materializeAllKeepTransfer();
            m_cpu.SnapshotVram(out);
        }
        GSTransferSnapshot GetTransferSnapshot() const override
        {
            const_cast<HwBackend *>(this)->materializeAllKeepTransfer();
            return m_cpu.GetTransferSnapshot();
        }

        // ---- [gta-recomp] lazy texture uploads ---------------------------------------------------------------------
        // VCS re-sends its T4/T8 model textures into shared VRAM every frame (~20 MB/s). The GPU side finds them in
        // its content-keyed texture cache, so the swizzled copy in CPU VRAM is only needed when something reads those
        // bytes: a texture decode on a cache miss, a CLUT load, a readback, a local transfer, a clear. Whole T4/T8
        // uploads (not over a render target) are therefore queued and written into CPU VRAM - in order, together with
        // every earlier queued upload overlapping them - only when such a read touches their 256-byte blocks. Blocks,
        // not pages: VCS keeps each texture's CLUT in the same page. A queued upload whose blocks have all been
        // completely overwritten by later uploads is dropped (the steady state: the same slots refilled each frame).
        // PS2X_HW_LAZY_UPLOADS=0 writes every upload immediately (as before).
        static constexpr uint32_t kBlocks = 16384u; // 4 MiB / 256 B

        struct PendingUpload
        {
            GSTransferCommand cmd;
            std::vector<uint8_t> data;
            std::vector<uint16_t> blocks; // touched
            uint32_t live = 0;            // blocks not yet completely overwritten by a later upload
            bool done = false;            // written or dropped
            uint32_t takeStamp = 0;       // == m_wantGeneration: chosen by the current materializeBlocks
            uint32_t raster = 0;          // [gta-recomp] the game's raster it sends (step 3d), 0 unknown
            uint64_t hash = 0;            // [gta-recomp] its data's hashBytes, 0 not taken (content keys)
        };
        static constexpr uint64_t kNoPending = ~uint64_t{0};

        static bool lazyUploadsEnabled()
        {
            static const bool on = [] {
                const char *v = std::getenv("PS2X_HW_LAZY_UPLOADS");
                return !(v && v[0] == '0');
            }();
            return on;
        }

        bool overlapsRenderTarget(uint32_t first, uint32_t last) const
        {
            for (const auto &[fbp, rt] : m_rts)
                if (first < fbp + rt.pageRows * rt.fbw && last > fbp)
                    return true;
            return false;
        }

        // [gta-recomp] Conservative VRAM coverage for the optional cross-format map, including wrapped targets.
        bool overlapsLayoutTarget(uint32_t first, uint32_t end) const
        {
            const auto overlaps = [&](uint32_t base, uint32_t pages) {
                return (first < base + pages && end > base) ||
                       (base + pages > kPages && first < base + pages - kPages);
            };
            for (const auto &[base, rt] : m_rts)
                if (overlaps(base, rt.pageRows * rt.fbw))
                    return true;
            for (const auto &[base, depth] : m_depthBufs)
            {
                uint32_t pw, ph;
                pageSize(depth.zpsm, pw, ph);
                const uint32_t stride = std::max(1u, (depth.fbw * 64u + pw - 1u) / pw);
                if (overlaps(base, stride * ((depth.height + ph - 1u) / ph)))
                    return true;
            }
            return false;
        }

        // Blocks of a rectangle; formats RectBlocks does not know count as their whole pages.
        void rectBlocks(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, std::vector<uint16_t> &touched,
                        std::vector<uint16_t> *full)
        {
            if (GSMem::RectBlocks(psm, bp, bw, x, y, w, h, touched, full))
                return;
            uint32_t first, last;
            pageRange(bp, bw, psm, x, y, w, h, first, last);
            for (uint32_t pg = first; pg < last; ++pg)
                for (uint32_t b = 0; b < 32u; ++b)
                    touched.push_back(static_cast<uint16_t>(((pg * 32u) + b) % kBlocks));
        }

        PendingUpload *pendingById(uint64_t id)
        {
            if (id < m_pendingFrontId || id - m_pendingFrontId >= m_pendingUploads.size())
                return nullptr;
            PendingUpload &u = m_pendingUploads[static_cast<size_t>(id - m_pendingFrontId)];
            return u.done ? nullptr : &u;
        }

        // [gta-recomp] deferUpload already sorted and deduplicated this exact rectangle.
        // sameUploadRect checks all seven rectBlocks inputs. The list is immutable until
        // finishUpload, and the caller finishes reading it before mutating the queue.
        const std::vector<uint16_t> &pendingRectBlocks(const GSTransferCommand &t, uint64_t id, bool verify)
        {
            static const bool reuse = [] {
                const char *v = std::getenv("PS2X_HW_PENDING_BLOCKS");
                return !(v && *v == '0');
            }();
            const PendingUpload *hint = reuse ? pendingById(id) : nullptr;
            const bool match = hint && sameUploadRect(hint->cmd, t);
            if (match && !verify)
            {
                ++m_rectsReused;
                return hint->blocks;
            }
            m_scratchTouched.clear();
            rectBlocks(t.bitbltbuf.dpsm, t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.trxpos.dsax, t.trxpos.dsay,
                       t.trxreg.rrw, t.trxreg.rrh, m_scratchTouched, nullptr);
            std::sort(m_scratchTouched.begin(), m_scratchTouched.end());
            m_scratchTouched.erase(std::unique(m_scratchTouched.begin(), m_scratchTouched.end()), m_scratchTouched.end());
            if (match)
            {
                ++m_rectsChecked;
                if (hint->blocks != m_scratchTouched && ++m_rectMismatches == 1)
                    std::fprintf(stderr, "[upload] pending block list mismatch at dbp %u\n", t.bitbltbuf.dbp);
            }
            return m_scratchTouched;
        }

        // [gta-recomp] The queued upload that is the latest writer of every one of these blocks, if one is (none: a block
        // was written before the queue, or its latest writers differ)
        const PendingUpload *soleQueuedWriter(const std::vector<uint16_t> &blocks)
        {
            const PendingUpload *source = nullptr;
            for (uint16_t b : blocks)
            {
                // [gta-recomp] ids are appended in increasing order (deferUpload; the pruning keeps the order): the latest
                // pending writer is the last pending id - from the back, stop at the first (it was every id each time,
                // up to 64 per block: most of bindTexture's time in LCS, whose ~2,800 lookups a frame take this path)
                const PendingUpload *latest = nullptr;
                const std::vector<uint64_t> &ids = m_blockUploads[b];
                for (auto it = ids.rbegin(); it != ids.rend(); ++it)
                    if (const PendingUpload *u = pendingById(*it))
                    {
                        latest = u;
                        break;
                    }
                if (!latest || (source && latest != source))
                    return nullptr;
                source = latest;
            }
            return source;
        }

        // [gta-recomp] Reuse the small block lists as well as the bytes. Only finished
        // entries release storage. The pool retains at most 256 KiB of block payload.
        std::vector<std::vector<uint16_t>> m_uploadBlockPool;
        uint64_t m_reusedBlockLists = 0;
        void finishUpload(PendingUpload &u)
        {
            u.done = true;
            for (uint16_t b : u.blocks)
                --m_blockPending[b];
            m_pendingBytes -= u.data.size();
            recycleUploadData(u.data);
            if (m_uploadBlockPool.size() < 256u && u.blocks.capacity() <= 512u)
            {
                u.blocks.clear();
                m_uploadBlockPool.push_back(std::move(u.blocks));
            }
        }

        void retire(PendingUpload &u)
        {
            finishUpload(u);
            while (!m_pendingUploads.empty() && m_pendingUploads.front().done)
            {
                m_pendingUploads.pop_front();
                ++m_pendingFrontId;
            }
        }

        uint64_t deferUpload(const uint8_t *data, uint32_t sizeBytes, uint32_t raster, uint64_t hash)
        {
            const GSTransferCommand &t = m_transfer;
            PendingUpload pu;
            if (!m_uploadBlockPool.empty())
            {
                pu.blocks = std::move(m_uploadBlockPool.back());
                m_uploadBlockPool.pop_back();
                ++m_reusedBlockLists;
            }
            m_scratchFull.clear();
            rectBlocks(t.bitbltbuf.dpsm, t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw, t.trxreg.rrh,
                       pu.blocks, &m_scratchFull);
            // blocks this upload overwrites completely: earlier queued writers of them lose those blocks
            for (uint16_t b : m_scratchFull)
            {
                for (uint64_t id : m_blockWriters[b])
                    if (PendingUpload *old = pendingById(id))
                        if (old->live && --old->live == 0u)
                        {
                            retire(*old);
                            ++m_lazyDropped;
                        }
                m_blockWriters[b].clear();
            }
            pu.cmd = t;
            pu.raster = raster;
            pu.hash = hash;
            if (!m_uploadBufferPool.empty())
            {
                pu.data = std::move(m_uploadBufferPool.back());
                m_uploadBufferPool.pop_back();
            }
            pu.data.assign(data, data + sizeBytes);
            std::sort(pu.blocks.begin(), pu.blocks.end());
            pu.blocks.erase(std::unique(pu.blocks.begin(), pu.blocks.end()), pu.blocks.end());
            pu.live = static_cast<uint32_t>(pu.blocks.size());
            const uint64_t id = m_pendingFrontId + m_pendingUploads.size();
            for (uint16_t b : pu.blocks)
            {
                ++m_blockPending[b];
                m_blockWriters[b].push_back(id);
                std::vector<uint64_t> &uploads = m_blockUploads[b];
                if (uploads.size() >= 64u) // ids of written / dropped uploads leave when met; blocks nobody reads, here
                    uploads.erase(std::remove_if(uploads.begin(), uploads.end(), [this](uint64_t old) { return !pendingById(old); }),
                                  uploads.end());
                uploads.push_back(id);
            }
            m_pendingBytes += sizeBytes;
            m_pendingUploads.push_back(std::move(pu));
            ++m_lazyDeferred;
            if (m_pendingUploads.size() > 16384u || m_pendingBytes > (64u << 20))
                materializeAll(); // bounded memory; deferring carries on afterwards
            reportLazyStats();
            return id; // pendingById rejects this too if materializeAll just emptied the queue
        }

        // Writes the queued uploads touching `blocks` - and, to keep the order, every earlier queued upload overlapping
        // those - into CPU VRAM. True if anything was written.
        bool materializeBlocks(const std::vector<uint16_t> &blocks, bool all = false)
        {
            if (m_pendingBytes == 0u && m_pendingUploads.empty())
                return false;
            bool any = all;
            for (size_t i = 0; i < blocks.size() && !any; ++i)
                any = m_blockPending[blocks[i]] != 0u;
            if (!any)
                return false;
            // wanted blocks: m_wantStamp[b] == stamp (no 16 KB clear per call)
            if (++m_wantGeneration == 0u)
            {
                std::fill(m_wantStamp.begin(), m_wantStamp.end(), 0u);
                for (PendingUpload &u : m_pendingUploads)
                    u.takeStamp = 0u;
                m_wantGeneration = 1u;
            }
            const uint32_t stamp = m_wantGeneration;
            // The queued uploads to write: those touching a wanted block, where the blocks of every upload taken are
            // wanted too (closure), written in queue order. PS2X_HW_LAZY_INDEX=0: found by rescanning the whole queue
            // until nothing changes (the original; quadratic in the queue, 8% of the game thread when driving)
            static const bool indexed = [] {
                const char *v = std::getenv("PS2X_HW_LAZY_INDEX");
                return !(v && *v == '0');
            }();
            std::vector<size_t> &takeList = m_scratchTakeList;
            takeList.clear();
            if (all)
            {
                for (size_t i = 0; i < m_pendingUploads.size(); ++i)
                    if (!m_pendingUploads[i].done)
                        takeList.push_back(i);
            }
            else if (indexed)
            {
                std::vector<uint16_t> &work = m_scratchWork;
                work.clear();
                auto want = [&](uint16_t b) {
                    if (m_wantStamp[b] == stamp)
                        return;
                    m_wantStamp[b] = stamp;
                    if (m_blockPending[b])
                        work.push_back(b);
                };
                for (uint16_t b : blocks)
                    want(b);
                while (!work.empty())
                {
                    const uint16_t b = work.back();
                    work.pop_back();
                    std::vector<uint64_t> &ids = m_blockUploads[b];
                    size_t kept = 0;
                    for (size_t k = 0; k < ids.size(); ++k)
                    {
                        PendingUpload *u = pendingById(ids[k]);
                        if (!u)
                            continue; // written or dropped: pruned
                        ids[kept++] = ids[k];
                        if (u->takeStamp == stamp)
                            continue;
                        u->takeStamp = stamp;
                        takeList.push_back(static_cast<size_t>(ids[k] - m_pendingFrontId));
                        for (uint16_t ub : u->blocks)
                            want(ub);
                    }
                    ids.resize(kept);
                }
                std::sort(takeList.begin(), takeList.end());
            }
            else
            {
                auto wanted = [&](uint16_t b) { return m_wantStamp[b] == stamp; };
                for (uint16_t b : blocks)
                    m_wantStamp[b] = stamp;
                std::vector<uint8_t> &take = m_scratchTake;
                take.assign(m_pendingUploads.size(), 0u);
                for (bool changed = true; changed;)
                {
                    changed = false;
                    for (size_t i = 0; i < m_pendingUploads.size(); ++i)
                    {
                        const PendingUpload &u = m_pendingUploads[i];
                        if (take[i] || u.done)
                            continue;
                        bool hit = false;
                        for (size_t k = 0; k < u.blocks.size() && !hit; ++k)
                            hit = wanted(u.blocks[k]);
                        if (!hit)
                            continue;
                        take[i] = 1u;
                        changed = true;
                        for (uint16_t b : u.blocks)
                            m_wantStamp[b] = stamp;
                    }
                }
                for (size_t i = 0; i < take.size(); ++i)
                    if (take[i])
                        takeList.push_back(i);
            }
            bool wrote = false;
            for (size_t i : takeList)
            {
                PendingUpload &u = m_pendingUploads[i];
                m_cpu.BeginTransfer(u.cmd);
                m_cpu.UploadImage(u.data.data(), static_cast<uint32_t>(u.data.size()));
                finishUpload(u);
                ++m_lazyWritten;
                wrote = true;
            }
            while (!m_pendingUploads.empty() && m_pendingUploads.front().done)
            {
                m_pendingUploads.pop_front();
                ++m_pendingFrontId;
            }
            return wrote;
        }

        // Before an upload that is written straight away: queued uploads it overwrites completely are dropped; queued
        // uploads it only partly overwrites, or that keep other live blocks, are written first (in order), so a later
        // write of theirs cannot land on top of this one. True if anything was written.
        bool prepareDirectUpload()
        {
            if (m_pendingUploads.empty())
                return false;
            const GSTransferCommand &t = m_transfer;
            m_scratchTouched.clear();
            m_scratchFull.clear();
            rectBlocks(t.bitbltbuf.dpsm, t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw, t.trxreg.rrh,
                       m_scratchTouched, &m_scratchFull);
            for (uint16_t b : m_scratchFull)
            {
                if (!m_blockPending[b])
                    continue;
                for (uint64_t id : m_blockWriters[b])
                    if (PendingUpload *old = pendingById(id))
                        if (old->live && --old->live == 0u)
                        {
                            retire(*old);
                            ++m_lazyDropped;
                        }
                m_blockWriters[b].clear();
            }
            // whatever is still queued on these blocks (partly covered, or alive elsewhere) goes out first
            return materializeBlocks(m_scratchTouched);
        }

        bool materializeRect(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
        {
            if (m_pendingUploads.empty())
                return false;
            m_scratchRead.clear();
            rectBlocks(psm, bp, bw, x, y, w, h, m_scratchRead, nullptr);
            return materializeBlocks(m_scratchRead);
        }

        bool materializeAll()
        {
            if (m_pendingUploads.empty())
                return false;
            static const std::vector<uint16_t> none;
            return materializeBlocks(none, true);
        }

        // Outside an upload: afterwards the CPU backend's transfer state is put back to the current transfer (an
        // upload that has not received its data yet - the usual case between GIF packets).
        bool materializeRectKeepTransfer(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
        {
            if (!materializeRect(psm, bp, bw, x, y, w, h))
                return false;
            if (m_transfer.direction == 0u)
                m_cpu.BeginTransfer(m_transfer);
            return true;
        }
        void materializeAllKeepTransfer()
        {
            if (materializeAll())
            {
                ++m_lazyWhy[3];
                if (m_transfer.direction == 0u)
                    m_cpu.BeginTransfer(m_transfer);
            }
        }

        void reportLazyStats()
        {
            static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
            static auto lastReport = ps2x::hostNow();
            if (!stats || ps2x::hostNow() - lastReport < std::chrono::seconds(5))
                return;
            lastReport = ps2x::hostNow();
            std::fprintf(stderr, "[upload] block lists: %llu reused of %llu deferred\n",
                         (unsigned long long)m_reusedBlockLists, (unsigned long long)m_lazyDeferred);
            m_reusedBlockLists = 0;
            std::fprintf(stderr, "[upload] pending rectangles: %llu reused, %llu checked, %llu mismatches\n",
                         (unsigned long long)m_rectsReused, (unsigned long long)m_rectsChecked, (unsigned long long)m_rectMismatches);
            m_rectsReused = m_rectsChecked = m_rectMismatches = 0;
            if (m_compareProbes)
            {
                std::fprintf(stderr, "[upload] pending compare (%s): %llu probes, %llu matches, %llu bytes matched, %llu disagreements, "
                                     "%llu bytes probed\n",
                             m_pendingCompare == 2 ? "verify" : "active",
                             (unsigned long long)m_compareProbes, (unsigned long long)m_compareHits,
                             (unsigned long long)m_compareBytes, (unsigned long long)m_compareMismatches,
                             (unsigned long long)m_compareBytesProbed);
                m_compareProbes = m_compareHits = m_compareBytes = m_compareMismatches = m_compareBytesProbed = 0;
            }
            std::fprintf(stderr, "[upload] lazy: deferred %llu, written later %llu, made obsolete %llu, queued now %zu (%zu KB); forced by clut %llu, decode %llu, direct upload %llu, other %llu\n",
                         (unsigned long long)m_lazyDeferred, (unsigned long long)m_lazyWritten, (unsigned long long)m_lazyDropped,
                         m_pendingUploads.size(), m_pendingBytes >> 10, (unsigned long long)m_lazyWhy[0], (unsigned long long)m_lazyWhy[1],
                         (unsigned long long)m_lazyWhy[2], (unsigned long long)m_lazyWhy[3]);
            std::fprintf(stderr, "[upload] clut loads from the queued upload: %llu; textures decoded from it: %llu (%llu in another format, %llu straight from its pixels); from VRAM: %llu\n",
                         (unsigned long long)m_clutFromUpload, (unsigned long long)m_decodeFromUpload, (unsigned long long)m_decodeCrossFormat,
                         (unsigned long long)m_decodeFast, (unsigned long long)m_decodeFromVram);
            std::fprintf(stderr, "[upload] textures made: %llu named by their raster, %llu not (%zu rasters known)\n",
                         (unsigned long long)m_texNamed, (unsigned long long)m_texUnnamed, g_rasterTextures.size());
            std::fprintf(stderr, "[upload] texture binds: %llu, %llu as the last one, %llu looked up (%llu found cached)\n",
                         (unsigned long long)m_bindCalls, (unsigned long long)m_bindRepeats, (unsigned long long)m_bindLookups,
                         (unsigned long long)m_bindLookupHits);
            std::fprintf(stderr, "[upload] texture binds from the memo: %llu\n", (unsigned long long)m_bindMemoHits);
            m_bindMemoHits = 0;
            m_texNamed = m_texUnnamed = 0;
            m_bindCalls = m_bindRepeats = m_bindLookups = m_bindLookupHits = 0;
            m_clutFromUpload = m_decodeFromUpload = m_decodeCrossFormat = m_decodeFromVram = m_decodeFast = 0;
            if (m_uploadLayouts.builds || m_uploadLayouts.hits)
            {
                std::fprintf(stderr, "[upload-layout] builds=%llu hits=%llu evictions=%llu bytes=%zu total_us=%llu build_us=%llu "
                                     "verified=%llu mismatches=%llu jobs=%llu\n",
                             (unsigned long long)m_uploadLayouts.builds, (unsigned long long)m_uploadLayouts.hits,
                             (unsigned long long)m_uploadLayouts.evictions, m_uploadLayouts.retainedBytes(),
                             (unsigned long long)m_layoutUs, (unsigned long long)m_layoutBuildUs,
                             (unsigned long long)m_layoutVerifySame, (unsigned long long)m_layoutVerifyDiffer,
                             (unsigned long long)m_layoutJobs);
                m_uploadLayouts.builds = m_uploadLayouts.hits = m_uploadLayouts.evictions = 0;
                m_layoutUs = m_layoutBuildUs = m_layoutVerifySame = m_layoutVerifyDiffer = 0;
                m_layoutJobs = 0;
            }
            m_lazyDeferred = m_lazyWritten = m_lazyDropped = 0;
            for (uint64_t &w : m_lazyWhy)
                w = 0;
        }

        // ---- frame hand-over (game thread) -------------------------------------------------------------------
        void endFrame(const uint64_t (&privRegs)[15]) override
        {
            Frame &f = *m_frame;
            std::memcpy(f.privRegs, privRegs, sizeof(f.privRegs));
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && m_frameIndex >= 100u && m_frameIndex < 130u)
                std::fprintf(stderr, "[gs-hw] vblank %llu: draws=%zu dispfb1=%llx dispfb2=%llx last draw fbp=%u\n",
                             static_cast<unsigned long long>(m_frameIndex), f.draws.size(), static_cast<unsigned long long>(privRegs[7]),
                             static_cast<unsigned long long>(privRegs[9]), f.draws.empty() ? 9999u : f.draws.back().s.fbp);
            if (debug && m_frameIndex >= 100u && m_frameIndex < 104u)
                for (const DrawCmd &dc : f.draws)
                    std::fprintf(stderr, "[gs-hw]   draw fbp=%u fbw=%u psm=%u zbp=%u zte=%u n=%u mode=%u tme=%u rt=%u(%u @%u,%u) tex=%llx %ux%u tfx=%u abe=%u fbmsk=%x sc=%u,%u-%u,%u\n",
                                 dc.s.fbp, dc.s.fbw, dc.s.fpsm, dc.s.zbp, dc.s.zte, dc.count, dc.s.mode, dc.s.tme, dc.s.texIsRt,
                                 dc.s.rtFbp, dc.s.rtOx, dc.s.rtOy, static_cast<unsigned long long>(dc.s.texKey), dc.s.tw, dc.s.th,
                                 dc.s.tfx, dc.s.abe, dc.s.fbmsk, dc.s.scx0, dc.s.scy0, dc.s.scx1, dc.s.scy1);
            // Which buffer is displayed: circuit 1 if enabled, else 2.
            const uint64_t pmode = privRegs[0];
            const bool use1 = (pmode & 1u) != 0u || (pmode & 2u) == 0u;
            const uint64_t dispfb = use1 ? privRegs[7] : privRegs[9];
            const uint64_t display = use1 ? privRegs[8] : privRegs[10];
            const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
            const uint32_t fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
            const uint32_t psm = static_cast<uint32_t>((dispfb >> 15) & 0x1Fu);
            const uint32_t dbx = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
            const uint32_t dby = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
            const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0xFu) + 1u;
            const uint32_t magv = static_cast<uint32_t>((display >> 27) & 0x3u) + 1u;
            uint32_t w = (static_cast<uint32_t>((display >> 32) & 0xFFFu) + 1u) / magh;
            uint32_t h = (static_cast<uint32_t>((display >> 44) & 0x7FFu) + 1u) / magv;
            w = std::clamp<uint32_t>(w, 1u, 1024u);
            h = std::clamp<uint32_t>(h, 1u, 1024u);
            f.displayFbp = fbp;
            f.displayX = dbx;
            f.displayY = dby;
            f.displayW = w;
            f.displayH = h;
            f.displayFromRt = m_rts.count(fbp) != 0;
            if (!f.displayFromRt && display != 0u && fbw != 0u)
            {
                // Not drawn by the GPU this session: show what CPU VRAM holds (uploaded images).
                f.cpuDisplayW = w;
                f.cpuDisplayH = h;
                f.cpuDisplay.resize(static_cast<size_t>(w) * h);
                for (uint32_t y = 0; y < h; ++y)
                    for (uint32_t x = 0; x < w; ++x)
                    {
                        uint32_t v = m_cpu.ReadVram(psm, fbp * 32u, fbw, dbx + x, dby + y);
                        if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
                            v = ((v & 0x1Fu) << 3) | (((v >> 5) & 0x1Fu) << 11) | (((v >> 10) & 0x1Fu) << 19);
                        f.cpuDisplay[static_cast<size_t>(y) * w + x] = v | 0xFF000000u;
                    }
            }
            ps2perf::add(ps2perf::Counter::Draws, f.draws.size() + f.nativeDraws.size()); // [gta-recomp] once per frame
            ps2perf::add(ps2perf::Counter::Vertices, f.vertices.size() + f.nativeVertices);
            ps2perf::add(ps2perf::Counter::TexUploads, f.textures.size());
            ++m_frameIndex;
            shrinkTargets(); // [gta-recomp]
            {
                m_frame->builtNs = steadyNs(); // [gta-recomp] the motion blur's frame history (blurHistoryPick)
                noteFrameBuild(m_frame->inputNs, m_frame->builtNs); // [gta-recomp] input -> ready (gsHwFrameBuildNs), before any queue wait
                std::unique_lock<std::mutex> lock(m_queueMutex);
                // Don't let the game run more than a few frames ahead of the main thread.
                const size_t depth = frameQueueDepth(); // [gta-recomp] gsHwSetShowEveryFrame
                ps2x::waitFor(m_queueCv, lock, std::chrono::milliseconds(100), [&] { return m_queue.size() < depth; });
                m_frame->inputNs = PSPadBackend::lastInputNs();
                m_frame->queuedNs = steadyNs();
                // [gta-recomp] Includes the queue lock and pacing. Reuse the input-delay timestamps.
                ps2perf::addFrameQueueTime(static_cast<uint64_t>(m_frame->queuedNs - m_frame->builtNs));
                m_queue.push_back(std::move(m_frame));
            }
            m_frame = takeFreeFrame();
        }

        // [gta-recomp] Frames are recycled with their vectors' capacity: building each from empty vectors cost
        // reallocation copies on the game thread and page frees on the main thread (~10% of a busy frame).
        std::unique_ptr<Frame> takeFreeFrame()
        {
            std::unique_ptr<Frame> frame;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                if (!m_freeFrames.empty())
                {
                    frame = std::move(m_freeFrames.back());
                    m_freeFrames.pop_back();
                }
            }
            if (!frame)
                return std::make_unique<Frame>();
            Frame &f = *frame;
            f.cmds.clear();
            f.vertices.clear();
            f.draws.clear();
            f.textures.clear(); // owns pixel vectors; their memory goes with them
            f.texDeletes.clear();
            f.rtUploads.clear();
            f.rtDrops.clear();
            f.clears.clear();
            f.depthFills.clear();
            f.meshes.clear();
            f.meshDeletes.clear();
            f.nativeDraws.clear();
            f.nativeBytes.clear();
            f.nativeVertices = 0;
            f.had3d = false;
            f.wide3d = -1;
            f.shown = -1;
            f.menu = false;
            std::memset(f.privRegs, 0, sizeof(f.privRegs));
            f.cpuDisplay.clear();
            f.cpuDisplayW = f.cpuDisplayH = 0;
            f.displayFromRt = false;
            f.displayFbp = f.displayX = f.displayY = f.displayW = f.displayH = 0;
            return frame;
        }

        // [gta-recomp] packet-level HLE: a draw the GPU transforms (see GSNativeDraw)
        bool AcceptsNative(const GSNativeDraw &draw) const override
        {
            return (draw.kind == GSNativeDraw::VcsWorld || draw.kind == GSNativeDraw::VcsLit) && draw.drawCount && draw.vertexCount &&
                   draw.constantCount <= 124u;
        }

        bool SubmitNative(const GSDrawState &state, const GSNativeDraw &draw) override
        {
            if (!AcceptsNative(draw)) // (the only refusal: the GS stage relies on it)
                return false;
            GSPrimitiveBatch batch{};
            batch.state = state;
            HwState s{};
            if (!buildState(batch, s))
                return true; // ZTST NEVER: nothing drawn
            s.mode = draw.kind == GSNativeDraw::VcsLit ? 4 : 3; // native strip kinds (pipeline / merge key only)
            if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
            {
                DepthInfo &di = m_depthBufs[s.zbp];
                di.zpsm = s.zpsm;
                di.fbw = s.fbw;
                di.height = std::max<uint32_t>(di.height, std::min<uint32_t>(s.scy1 + 1u, 1024u));
            }
            HwVertex extent{};
            extent.y = static_cast<float>(s.scy1); // the scissor bounds what the draw can touch
            noteTarget(s.fbp, s.fbw, s.fpsm, &extent, 1, s.scy1);
            Frame &f = *m_frame;
            uint32_t transientOffset = 0;
            if (draw.transient)
            {
                transientOffset = static_cast<uint32_t>(f.nativeBytes.size());
                const auto *bytes = static_cast<const uint8_t *>(draw.vertices);
                f.nativeBytes.insert(f.nativeBytes.end(), bytes, bytes + size_t(draw.vertexStride) * draw.vertexCount);
            }
            auto lru = draw.transient ? m_meshLru.end() : m_meshLru.find(draw.meshKey);
            if (draw.transient)
            {
            }
            else if (lru == m_meshLru.end())
            {
                MeshCreate mc;
                mc.key = draw.meshKey;
                mc.stride = draw.vertexStride;
                mc.count = draw.vertexCount;
                const auto *bytes = static_cast<const uint8_t *>(draw.vertices);
                mc.bytes.assign(bytes, bytes + size_t(draw.vertexStride) * draw.vertexCount);
                f.cmds.push_back({CmdType::MeshCreate, static_cast<uint32_t>(f.meshes.size())});
                f.meshes.push_back(std::move(mc));
                m_meshLru[draw.meshKey] = m_frameIndex;
                if (m_meshLru.size() > kMaxMeshes)
                    evictMeshes();
            }
            else
            {
                lru->second = m_frameIndex;
            }
            NativeDrawCmd nd;
            nd.s = s;
            nd.meshKey = draw.meshKey;
            nd.kind = draw.kind;
            nd.drawCount = draw.drawCount;
            nd.transient = draw.transient;
            nd.transientOffset = transientOffset;
            std::memcpy(nd.constants, draw.constants, sizeof(float) * draw.constantCount);
            const float zs = (s.zpsm == GS_PSM_Z32) ? (1.0f / 4294967296.0f)
                           : (s.zpsm == GS_PSM_Z16 || s.zpsm == GS_PSM_Z16S) ? (1.0f / 65536.0f)
                                                                             : (1.0f / 16777216.0f);
            nd.constants[124] = state.context.xyoffset.ofx / 16.0f;
            nd.constants[125] = state.context.xyoffset.ofy / 16.0f;
            nd.constants[126] = zs;
            if (NativeBatchStats::enabled())
            {
                m_nativeBatchStats.note(f, f.cmds.size(), nd);
                m_nativeBatchStats.report("record");
            }
            f.cmds.push_back({CmdType::NativeDraw, static_cast<uint32_t>(f.nativeDraws.size())});
            f.nativeDraws.push_back(nd);
            f.nativeVertices += draw.drawCount;
            f.had3d = true;
            ps2hle::g_gsVerticesRecorded += draw.drawCount;
            return true;
        }

        void evictMeshes()
        {
            std::vector<std::pair<uint64_t, uint64_t>> byAge(m_meshLru.begin(), m_meshLru.end());
            std::sort(byAge.begin(), byAge.end(), [](auto &a, auto &b) { return a.second < b.second; });
            Frame &f = *m_frame;
            for (size_t i = 0; i < byAge.size() / 4; ++i)
            {
                if (byAge[i].second == m_frameIndex)
                    break;
                f.cmds.push_back({CmdType::MeshDelete, static_cast<uint32_t>(f.meshDeletes.size())});
                f.meshDeletes.push_back(byAge[i].first);
                m_meshLru.erase(byAge[i].first);
            }
        }

        GSHwPresenter &presenter() override { return *this; }

        // ---- GSHwPresenter (main thread) ---------------------------------------------------------------------
        bool executeAndGetDisplay(rhi::Device &device, rhi::Texture *&texture, uint32_t &width, uint32_t &height) override
        {
            if (!m_rhi)
            {
                m_rhi = std::make_unique<RhiExecutor>(device, m_scale, m_msaa, m_anisotropy);
                std::fprintf(stderr, m_rhi->ready() ? "[gs-hw] renderer ready (%s), scale %ux\n" : "[gs-hw] renderer failed (%s)\n",
                             device.adapterName().c_str(), m_scale);
                // [gta-recomp] The GS owns these settings. Metal reports the attachments and drawable it actually uses.
                if (const char *e = std::getenv("PS2X_METAL_SUMMARY"); e && *e == '1' && device.backend() == rhi::Backend::Metal)
                    std::fprintf(stderr, "[metal-summary] gs scale=%u native=%u msaa_requested=%u anisotropy=%u trails_blur=%u\n",
                                 m_scale, unsigned(m_nativeFrame), m_msaa, m_anisotropy > 1u ? m_anisotropy : 0u,
                                 unsigned(g_trailsBlur.load(std::memory_order_relaxed)));
            }
            if (!m_rhi->ready())
                return false;
            // [gta-recomp] PS2X_HW_EARLY_TEXTURES: 0 off, 1 on; unset: on with D3D11, off with Vulkan - its main thread
            // only records a copy per new texture (~8 ms a 350-texture burst, D3D11's creation was 52), and on a
            // 2-core CPU the helpers slowed the GS stage's decode more than they saved there (PERFORMANCE.md 25). Metal
            // (macOS): on, as D3D11 - a new texture's contents are written in place on the helper thread
            static const int early = [] {
                const char *e = std::getenv("PS2X_HW_EARLY_TEXTURES");
                return e && *e ? (*e == '0' ? 0 : 1) : -1;
            }();
            const bool earlyOn = early == 1 || (early < 0 && (device.backend() == rhi::Backend::D3D11 ||
                                                              device.backend() == rhi::Backend::Metal));
            if (earlyOn && !m_earlyDevice.load(std::memory_order_relaxed) && device.freeThreadedCreation())
                m_earlyDevice.store(&device, std::memory_order_release);
            if (m_nativeFrame) // [gta-recomp] the picture's targets follow the window (gsHwSetFrameSize)
            {
                // PS2X_HW_FRAME=WxH (testing): a full-screen window's frame size whatever the window
                static const std::pair<uint32_t, uint32_t> forced = [] {
                    unsigned fw = 0, fh = 0;
                    if (const char *e = std::getenv("PS2X_HW_FRAME"))
                        if (std::sscanf(e, "%ux%u", &fw, &fh) != 2)
                            fw = fh = 0;
                    return std::pair<uint32_t, uint32_t>(fw, fh);
                }();
                if (forced.first)
                    m_rhi->setFrameSize(forced.first, forced.second);
                else
                    m_rhi->setFrameSize(g_frameW.load(std::memory_order_relaxed), g_frameH.load(std::memory_order_relaxed));
            }
            else
            {
                // [gta-recomp] an integer scale in widescreen: the picture's targets as many times wider as the view is
                // (gsHwSetAspectWidening), so the wider picture has the 4:3 picture's pixels per degree across instead
                // of 640 x scale stretched (2.67 times softer across than down at 32:9); at most 8192 wide.
                // PS2X_HW_WIDE_SCALE=0: every target at the plain integer scale (before 2026-10-27)
                static const bool wide = [] {
                    const char *e = std::getenv("PS2X_HW_WIDE_SCALE");
                    return !(e && e[0] == '0');
                }();
                const float r = g_aspectWidening.load(std::memory_order_relaxed);
                if (wide && r > 1.0001f)
                    m_rhi->setFrameSize(std::min<uint32_t>(8192u, static_cast<uint32_t>(std::lround(640.0 * m_scale * r))), 448u * m_scale);
                else
                    m_rhi->setFrameSize(0u, 0u);
            }
            std::deque<std::unique_ptr<Frame>> frames;
            {
                // [gta-recomp] frames per host frame (gsHwSetShowEveryFrame): all queued ones (the last shown), or one
                const size_t batchMax = frameBatchMax();
                std::lock_guard<std::mutex> lock(m_queueMutex);
                if (batchMax && m_queue.size() > batchMax)
                    for (size_t i = 0; i < batchMax; ++i)
                    {
                        frames.push_back(std::move(m_queue.front()));
                        m_queue.pop_front();
                    }
                else
                    frames.swap(m_queue);
            }
            m_queueCv.notify_all();
            ps2NoteFramesTaken(static_cast<uint32_t>(frames.size())); // [gta-recomp] frames on their way (ps2_present.h)
            const int64_t takenNs = steadyNs();
            if (!frames.empty())
            {
                // [gta-recomp] F12 (or PS2X_HW_DUMP=<frame>): list the next frame's draws and dump its targets. The key
                // only with PS2X_HW_DUMP_KEY=1: F12 is the screenshot / record key of Steam, Bandicam and others, and
                // a player pressing it got hundreds of [draw] lines and the targets as files (GitHub issue 89)
                static const long dumpAt = std::getenv("PS2X_HW_DUMP") ? std::atol(std::getenv("PS2X_HW_DUMP")) : -1;
                static const bool dumpKey = [] {
                    const char *e = std::getenv("PS2X_HW_DUMP_KEY");
                    return e && *e && *e != '0';
                }();
                const bool f12 = dumpKey && ps2control::keyDown(301 /* KEY_F12 */);
                if (f12 && !m_f12Down)
                    m_dumpPending = true;
                m_f12Down = f12;
                if (dumpAt >= 0 && !m_dumped && m_executedFrames + frames.size() >= static_cast<uint64_t>(dumpAt))
                    m_dumpPending = true;
                // the next batch that draws anything (the game draws in every other VBlank at 30 fps)
                const bool dumpNow = m_dumpPending &&
                                     std::any_of(frames.begin(), frames.end(), [](const auto &fr) { return !fr->cmds.empty(); });
                // PS2X_HW_DUMP_BATCHES=<n>: list the draws of n consecutive batches (a game frame's 3D and its
                // post-effect / HUD frame can arrive in different batches); the targets are written after the last
                static const int dumpBatches = std::max(1, std::getenv("PS2X_HW_DUMP_BATCHES") ? std::atoi(std::getenv("PS2X_HW_DUMP_BATCHES")) : 1);
                if (dumpNow)
                {
                    m_dumpPending = false;
                    m_dumpBatchesLeft = dumpBatches;
                }
                const bool logThis = m_dumpBatchesLeft > 0;
                const bool dumpTargets = logThis && m_dumpBatchesLeft == 1;
                for (auto &frame : frames)
                {
                    if (logThis)
                        std::fprintf(stderr, "[draw] --- frame (%zu draws, %zu native, 3d %d) ---\n", frame->draws.size(),
                                     frame->nativeDraws.size(), frame->had3d ? 1 : 0);
                    decideShape(*frame);
                    m_rhi->execute(*frame, logThis);
                }
                if (m_dumpBatchesLeft > 0)
                    --m_dumpBatchesLeft;
                m_rhi->composeDisplay(*frames.back());
                if (rhi::metalTrace::enabled)
                    m_displayContent = ++rhi::metalTrace::contentSerial;
                g_shownInputNs.store(frames.back()->inputNs, std::memory_order_relaxed); // [gta-recomp] gsHwShownInputNs
                noteDelayStages(frames.back()->inputNs, frames.back()->queuedNs, takenNs);
                // [gta-recomp] the shape on screen is the displayed picture's own (shapeOf), not the newest frame's
                {
                    const Frame &shown = *frames.back();
                    m_shownWide = shown.displayFromRt ? m_rhi->shapeOf(shown.displayFbp, shown.shown != 0) : shown.shown != 0;
                }
                {
                    // [gta-recomp] lastFrameInfo: per frame of the batch: draws / native draws / clears / rt drops,
                    // 3D, displayed buffer
                    std::string info = "batch " + std::to_string(frames.size()) + ":";
                    for (auto &fr : frames)
                    {
                        char b[192];
                        std::snprintf(b, sizeof(b), " [draws %zu native %zu clears %zu drops %zu 3d %d menu %d wide %d/%d disp fbp %u rt %d]",
                                      fr->draws.size(), fr->nativeDraws.size(), fr->clears.size(), fr->rtDrops.size(),
                                      fr->had3d ? 1 : 0, fr->menu ? 1 : 0, fr->wide3d, fr->shown, fr->displayFbp, fr->displayFromRt ? 1 : 0);
                        info += b;
                    }
                    std::lock_guard<std::mutex> lock(m_infoMutex);
                    m_lastInfo = std::move(info);
                }
                m_executedFrames += frames.size();
                if (dumpTargets)
                {
                    m_dumped = true;
                    m_rhi->dump();
                }
                static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
                if (debug)
                {
                    static auto since = ps2x::hostNow();
                    static uint64_t nFrames = 0, nDraws = 0, nVerts = 0, nTex = 0;
                    for (auto &fr : frames)
                    {
                        ++nFrames;
                        nDraws += fr->draws.size();
                        nVerts += fr->vertices.size();
                        nTex += fr->textures.size();
                    }
                    const auto now = ps2x::hostNow();
                    if (std::chrono::duration<double>(now - since).count() >= 1.0)
                    {
                        const Frame &l = *frames.back();
                        std::fprintf(stderr, "[gs-hw] %llu frames, %llu draws, %llu verts, %llu tex | display fbp=%u %ux%u at %u,%u fromRt=%d cpu=%zu | rts:%s",
                                     (unsigned long long)nFrames, (unsigned long long)nDraws, (unsigned long long)nVerts,
                                     (unsigned long long)nTex, l.displayFbp, l.displayW, l.displayH, l.displayX, l.displayY,
                                     l.displayFromRt ? 1 : 0, l.cpuDisplay.size(), m_rhi->describeTargets().c_str());
                        std::fprintf(stderr, " pmode=%llx dispfb1=%llx display1=%llx dispfb2=%llx display2=%llx\n",
                                     (unsigned long long)l.privRegs[0], (unsigned long long)l.privRegs[7], (unsigned long long)l.privRegs[8],
                                     (unsigned long long)l.privRegs[9], (unsigned long long)l.privRegs[10]);
                        nFrames = nDraws = nVerts = nTex = 0;
                        since = now;
                    }
                }
                std::lock_guard<std::mutex> lock(m_queueMutex);
                for (auto &frame : frames)
                    if (m_freeFrames.size() < 6u)
                        m_freeFrames.push_back(std::move(frame));
            }
            texture = m_rhi->display();
            if (!texture)
                return false;
            if (rhi::metalTrace::enabled)
                rhi::metalTrace::content = m_displayContent;
            width = m_rhi->displayWidth();
            height = m_rhi->displayHeight();
            return true;
        }

    private:
        // ---- recording helpers (game thread) -----------------------------------------------------------------
        bool buildState(const GSPrimitiveBatch &batch, HwState &s)
        {
            const GSDrawState &d = batch.state;
            const GSContext &c = d.context;
            s.fbp = c.frame.fbp;
            s.fbw = std::max<uint32_t>(1u, c.frame.fbw);
            s.fpsm = c.frame.psm;
            s.fbmsk = c.frame.fbmsk;
            s.zbp = c.zbuf.zbp;
            s.zpsm = c.zbuf.psm;
            s.zmsk = c.zbuf.zmask ? 1u : 0u;
            s.scx0 = c.scissor.x0;
            s.scy0 = c.scissor.y0;
            s.scx1 = c.scissor.x1;
            s.scy1 = c.scissor.y1;
            const uint64_t test = c.test;
            s.ate = test & 1u;
            s.atst = (test >> 1) & 7u;
            s.aref = (test >> 4) & 0xFFu;
            s.afail = (test >> 12) & 3u;
            s.zte = (test >> 16) & 1u;
            s.ztst = (test >> 17) & 3u;
            if (s.zte && s.ztst == 0u)
                return false; // ZTST NEVER
            s.abe = d.prim.abe ? 1u : 0u;
            const uint64_t a = c.alpha;
            s.ba = a & 3u;
            s.bb = (a >> 2) & 3u;
            s.bc = (a >> 4) & 3u;
            s.bd = (a >> 6) & 3u;
            s.fix = (a >> 32) & 0xFFu;
            s.iip = d.prim.iip ? 1u : 0u;
            s.fge = d.prim.fge ? 1u : 0u;
            s.fogR = d.fogR;
            s.fogG = d.fogG;
            s.fogB = d.fogB;
            s.tme = d.prim.tme ? 1u : 0u;
            if (s.tme)
            {
                const GSTex0Reg &t = c.tex0;
                s.tfx = t.tfx;
                s.tcc = t.tcc;
                s.fst = d.prim.fst ? 1u : 0u;
                s.linear = d.linearFilter ? 1u : 0u;
                s.tw = d.textureWidth;
                s.th = d.textureHeight;
                const uint64_t cl = c.clamp;
                s.wms = cl & 3u;
                s.wmt = (cl >> 2) & 3u;
                s.minu = (cl >> 4) & 0x3FFu;
                s.maxu = (cl >> 14) & 0x3FFu;
                s.minv = (cl >> 24) & 0x3FFu;
                s.maxv = (cl >> 34) & 0x3FFu;
                if (!bindTexture(d, s))
                    s.tme = 0u;
            }
            else
            {
                s.fst = d.prim.fst ? 1u : 0u;
            }
            return true;
        }

        // Texture source: a render target (GPU) or decoded CPU VRAM (cached).
        bool bindTexture(const GSDrawState &d, HwState &s)
        {
            // [gta-recomp] Consecutive primitives mostly use the same texture: reuse the last binding while the texture
            // registers and everything the key depends on (page generations, CLUT, render targets) are unchanged.
            // Recomputing it per primitive (page-generation hash, CLUT hash, cache lookup) was ~4% of a busy frame.
            const GSTex0Reg &t = d.context.tex0;
            TexBindInput in;
            std::memset(&in, 0, sizeof(in)); // compared bytewise, padding included
            in.version = m_texStateVersion;
            in.tbp0 = t.tbp0;
            in.cbp = t.cbp;
            in.tbw = t.tbw;
            in.psm = t.psm;
            in.cpsm = t.cpsm;
            in.csm = t.csm;
            in.csa = t.csa;
            in.ta0 = d.texa.ta0;
            in.ta1 = d.texa.ta1;
            in.aem = d.texa.aem ? 1u : 0u;
            in.w = d.textureWidth;
            in.h = d.textureHeight;
            ++m_bindCalls;
            if (m_bindCacheValid && std::memcmp(&in, &m_bindIn, sizeof(in)) == 0)
            {
                ++m_bindRepeats;
                s.texIsRt = m_bindOut.texIsRt;
                s.rtFbp = m_bindOut.rtFbp;
                s.rtOx = m_bindOut.rtOx;
                s.rtOy = m_bindOut.rtOy;
                s.texKey = m_bindOut.texKey;
                if (!s.texIsRt && m_bindTouchedFrame != m_frameIndex)
                {
                    m_texLru[s.texKey] = m_frameIndex;
                    m_bindTouchedFrame = m_frameIndex;
                }
                return m_bindResult;
            }
            // [gta-recomp] Second level: recent bindings by their registers (the version left out), each valid while what
            // its result depends on is unchanged - the texture's VRAM page generations, the CLUT (paletted), the render
            // targets, the texture cache's evictions. VCS reloads a CLUT or uploads a texture before most draws, so the
            // version above changes all the time; ~840 binds a frame found their texture again through the full
            // lookup (four hash maps) at a busy city spot.
            TexBindInput memoIn = in;
            memoIn.version = 0;
            const bool paletted = t.psm == GS_PSM_T4 || t.psm == GS_PSM_T8 || t.psm == GS_PSM_T8H || t.psm == GS_PSM_T4HL ||
                                  t.psm == GS_PSM_T4HH;
            uint32_t first = 0, last = 0;
            pageRange(t.tbp0, t.tbw, t.psm, 0, 0, d.textureWidth, d.textureHeight, first, last);
            uint64_t deps = mix64(m_rtVersion, m_texEvictions);
            if (paletted)
                deps = mix64(deps, m_cpu.ClutHash(t));
            for (uint32_t p = first; p < last && p < kPages; ++p)
                deps = mix64(deps, m_pageGen[p]);
            uint64_t memoHash = 0x2545F4914F6CDD1Dull;
            {
                uint64_t words[4] = {};
                static_assert(sizeof(TexBindInput) <= sizeof(words));
                std::memcpy(words, &memoIn, sizeof(memoIn));
                for (uint64_t w : words)
                    memoHash = mix64(memoHash, w);
            }
            BindMemo &memo = m_bindMemo[memoHash & (kBindMemoSize - 1u)];
            if (memo.valid && memo.deps == deps && std::memcmp(&memo.in, &memoIn, sizeof(memoIn)) == 0)
            {
                ++m_bindMemoHits;
                s.texIsRt = memo.texIsRt;
                s.rtFbp = memo.rtFbp;
                s.rtOx = memo.rtOx;
                s.rtOy = memo.rtOy;
                s.texKey = memo.texKey;
                if (!s.texIsRt && memo.touchedFrame != m_frameIndex)
                    m_texLru[s.texKey] = m_frameIndex;
                memo.touchedFrame = m_frameIndex;
                m_bindIn = in;
                m_bindOut = s;
                m_bindResult = memo.result;
                m_bindTouchedFrame = m_frameIndex;
                m_bindCacheValid = true;
                return memo.result;
            }
            const bool result = bindTextureUncached(d, s);
            // the deps again: binding can create a texture (and evict others) or note a render target
            uint64_t after = mix64(m_rtVersion, m_texEvictions);
            if (paletted)
                after = mix64(after, m_cpu.ClutHash(t));
            for (uint32_t p = first; p < last && p < kPages; ++p)
                after = mix64(after, m_pageGen[p]);
            memo.valid = true;
            memo.in = memoIn;
            memo.deps = after;
            memo.texIsRt = s.texIsRt;
            memo.rtFbp = s.rtFbp;
            memo.rtOx = s.rtOx;
            memo.rtOy = s.rtOy;
            memo.texKey = s.texKey;
            memo.result = result;
            memo.touchedFrame = m_frameIndex;
            m_bindIn = in;
            m_bindOut = s;
            m_bindResult = result;
            m_bindTouchedFrame = m_frameIndex;
            m_bindCacheValid = true;
            return result;
        }

        bool bindTextureUncached(const GSDrawState &d, HwState &s)
        {
            const GSTex0Reg &t = d.context.tex0;
            const uint32_t texStart = t.tbp0 * 256u;
            if (t.psm == GS_PSM_CT32 || t.psm == GS_PSM_CT24 || t.psm == GS_PSM_CT16 || t.psm == GS_PSM_CT16S)
            {
                // Targets can overlap in VRAM (a 640x448 buffer's tail is the next buffer's head): use the target
                // whose base is the closest at or below the texture.
                const RtInfo *best = nullptr;
                uint32_t bestFbp = 0;
                for (const auto &[fbp, rt] : m_rts)
                {
                    const uint32_t rtStart = fbp * 8192u;
                    const uint32_t rtEnd = rtStart + rt.pageRows * rt.fbw * 8192u;
                    if (texStart >= rtStart && texStart < rtEnd && (!best || fbp > bestFbp))
                    {
                        best = &rt;
                        bestFbp = fbp;
                    }
                }
                if (best)
                {
                    const uint32_t page = (texStart - bestFbp * 8192u) / 8192u;
                    s.texIsRt = 1u;
                    s.rtFbp = bestFbp;
                    s.rtOx = static_cast<uint16_t>((page % best->fbw) * 64u);
                    s.rtOy = static_cast<uint16_t>((page / best->fbw) * 32u);
                    return true;
                }
            }
            uint32_t first, last;
            pageRange(t.tbp0, t.tbw, t.psm, 0, 0, d.textureWidth, d.textureHeight, first, last);
            uint64_t key = 0x1234567ull;
            key = mix64(key, t.tbp0 | (uint64_t(t.tbw) << 16) | (uint64_t(t.psm) << 24) | (uint64_t(d.textureWidth) << 32) |
                                 (uint64_t(d.textureHeight) << 48));
            key = mix64(key, uint64_t(d.texa.ta0) | (uint64_t(d.texa.ta1) << 8) | (uint64_t(d.texa.aem) << 16));
            const bool paletted = t.psm == GS_PSM_T4 || t.psm == GS_PSM_T8 || t.psm == GS_PSM_T8H || t.psm == GS_PSM_T4HL ||
                                  t.psm == GS_PSM_T4HH;
            if (paletted)
                key = mix64(key, m_cpu.ClutHash(t));
            // [gta-recomp] Texture = an intact whole upload (same base/format/width, covers it, pages untouched since):
            // key it by the upload's content instead of the page generations, so a texture that is streamed into a
            // shared VRAM area every frame finds its decoded GPU copy again.
            bool contentKeyed = false;
            uint32_t raster = 0;
            if (auto up = m_uploadAt.find(t.tbp0); up != m_uploadAt.end())
            {
                const UploadInfo &u = up->second;
                if (u.dpsm == t.psm && u.dbw == t.tbw && u.x == 0u && u.y == 0u && u.w >= d.textureWidth && u.h >= d.textureHeight &&
                    first >= u.first && last <= u.first + u.gens.size())
                {
                    contentKeyed = true;
                    for (uint32_t p = first; p < last && contentKeyed; ++p)
                        contentKeyed = m_pageGen[p] == u.gens[p - u.first];
                    if (contentKeyed)
                    {
                        key = mix64(mix64(key ^ 0xC0FFEEull, u.hash), u.w | (uint64_t(u.h) << 16));
                        raster = u.raster;
                    }
                }
                // [gta-recomp] step 3d: named by the raster of the upload at its base when that upload's pages hold the
                // texture and are untouched since - in any format (VCS sends T4 as CT16 and T8 as CT32, keyed by page
                // generations above)
                else if (u.x == 0u && u.y == 0u && first >= u.first && last <= u.first + u.gens.size())
                {
                    bool untouched = true;
                    for (uint32_t p = first; p < last && untouched; ++p)
                        untouched = m_pageGen[p] == u.gens[p - u.first];
                    if (untouched)
                        raster = u.raster;
                    // [gta-recomp] PS2X_HW_CONTENT_KEY_ANY=1: such a texture keyed by the upload's content too, when the
                    // upload (another format at the same base: T8 sent as CT32, T4 as CT16) holds at least as many bytes
                    // as the texture reads - the decoded texture is then a function of those bytes, the texture registers
                    // and the CLUT. Without it the key is the pages' generations, which change at every re-upload: Liberty
                    // City Stories re-sends its textures every frame and decoded ~25 MB of them a frame (30 ms of the GS
                    // stage), VCS names them by raster through its own hooks instead.
                    static const bool anyFormat = [] {
                        const char *e = std::getenv("PS2X_HW_CONTENT_KEY_ANY");
                        return e && e[0] == '1';
                    }();
                    const uint64_t upBits = static_cast<uint64_t>(u.w) * u.h * static_cast<uint64_t>(transferBitsPerPixel(u.dpsm));
                    const uint64_t texBits = static_cast<uint64_t>(d.textureWidth) * d.textureHeight *
                                             static_cast<uint64_t>(transferBitsPerPixel(t.psm));
                    const bool sharedPageFormat = t.psm == GS_PSM_T8H || t.psm == GS_PSM_T4HL || t.psm == GS_PSM_T4HH;
                    if (anyFormat && untouched && !sharedPageFormat && upBits != 0u && texBits != 0u && upBits >= texBits)
                    {
                        contentKeyed = true;
                        key = mix64(mix64(key ^ 0xA11F0Bull, u.hash),
                                    u.w | (uint64_t(u.h) << 16) | (uint64_t(u.dpsm) << 32) | (uint64_t(u.dbw) << 40));
                    }
                }
            }
            if (!raster && !m_pendingUploads.empty()) // [gta-recomp] step 3d: or the queued upload that wrote all its blocks
            {
                m_scratchRead.clear();
                rectBlocks(t.psm, t.tbp0, t.tbw, 0u, 0u, d.textureWidth, d.textureHeight, m_scratchRead, nullptr);
                if (const PendingUpload *w = soleQueuedWriter(m_scratchRead))
                    raster = w->raster;
            }
            // [gta-recomp] PS2X_HW_CONTENT_KEY_ANY=1 (see above), block by block: the queued upload that is the latest
            // writer of every block the texture reads, in any format, keys it by its content. The page check above fails
            // for LCS's textures: the CLUT loaded right after a texture lands in one of its pages.
            if (!contentKeyed && !m_pendingUploads.empty())
            {
                static const bool anyFormat = [] {
                    const char *e = std::getenv("PS2X_HW_CONTENT_KEY_ANY");
                    return e && e[0] == '1';
                }();
                const bool sharedPageFormat = t.psm == GS_PSM_T8H || t.psm == GS_PSM_T4HL || t.psm == GS_PSM_T4HH;
                if (anyFormat && !sharedPageFormat)
                {
                    m_scratchRead.clear();
                    rectBlocks(t.psm, t.tbp0, t.tbw, 0u, 0u, d.textureWidth, d.textureHeight, m_scratchRead, nullptr);
                    if (const PendingUpload *w = soleQueuedWriter(m_scratchRead); w && !w->data.empty())
                    {
                        const GSTransferCommand &c = w->cmd;
                        contentKeyed = true;
                        key = mix64(mix64(key ^ 0xB10C5ull, w->hash ? w->hash : hashBytes(w->data.data(), static_cast<uint32_t>(w->data.size()))),
                                    uint64_t(c.bitbltbuf.dbp) | (uint64_t(c.bitbltbuf.dbw) << 16) | (uint64_t(c.bitbltbuf.dpsm) << 24) |
                                        (uint64_t(c.trxpos.dsax) << 32) | (uint64_t(c.trxpos.dsay) << 44));
                        key = mix64(key, uint64_t(c.trxreg.rrw) | (uint64_t(c.trxreg.rrh) << 16));
                    }
                }
            }
            if (!contentKeyed)
                for (uint32_t p = first; p < last && p < kPages; ++p)
                    key = mix64(key, m_pageGen[p]);
            s.texKey = key;
            if (raster) // [gta-recomp] step 3d: the texture by the raster it came from
                g_rasterTextures[raster] = key;
            ++m_bindLookups;
            auto it = m_texLru.find(key);
            if (it != m_texLru.end())
            {
                ++m_bindLookupHits;
                it->second = m_frameIndex;
                return true;
            }
            ++(raster ? m_texNamed : m_texUnnamed);
            {
                static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
                static int logged = 0;
                if (stats && logged++ < 60 && (m_frameIndex % 7u) == 0u)
                {
                    const auto up = m_uploadAt.find(t.tbp0);
                    std::fprintf(stderr, "[upload] texture miss (raster %x, content-keyed %d): tbp %u tbw %u psm %u %ux%u pages %u..%u, %s", raster,
                                 contentKeyed ? 1 : 0, t.tbp0, t.tbw, t.psm, d.textureWidth, d.textureHeight, first, last,
                                 up == m_uploadAt.end() ? "no whole upload at its base" : "upload at its base:");
                    if (up != m_uploadAt.end())
                    {
                        const UploadInfo &u = up->second;
                        int touched = 0;
                        for (uint32_t p = first; p < last && p >= u.first && p < u.first + u.gens.size(); ++p)
                            touched += m_pageGen[p] != u.gens[p - u.first];
                        std::fprintf(stderr, " psm %u dbw %u at %u,%u %ux%u pages %u..%zu, %d touched since", u.dpsm, u.dbw, u.x, u.y,
                                     u.w, u.h, u.first, u.first + u.gens.size(), touched);
                    }
                    std::fprintf(stderr, "\n");
                }
            }
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && m_loggedTextures < 60u)
            {
                ++m_loggedTextures;
                std::fprintf(stderr, "[gs-hw] texture tbp=%u tbw=%u psm=%u %ux%u cbp=%u cpsm=%u csm=%u csa=%u tfx=%u\n", t.tbp0, t.tbw, t.psm,
                             d.textureWidth, d.textureHeight, t.cbp, t.cpsm, t.csm, t.csa, t.tfx);
            }
            Frame &f = *m_frame;
            TexCreate tc;
            tc.key = key;
            tc.w = d.textureWidth;
            tc.h = d.textureHeight;
            static const bool cpuMips = [] {
                const char *e = std::getenv("PS2X_HW_CPU_MIPS");
                return !(e && *e == '0');
            }();
            const bool mipChain = m_anisotropy > 1u && cpuMips && tc.w <= 4096u && tc.h <= 4096u;
            const auto decodeStart = ps2x::hostNow(); // [gta-recomp] tex_decode_us
            if (!decodeFromQueuedUpload(d, tc, mipChain)) // [gta-recomp] step 3c
            {
                if (materializeRectKeepTransfer(t.psm, t.tbp0, t.tbw, 0u, 0u, d.textureWidth, d.textureHeight))
                    ++m_lazyWhy[1];
                m_cpu.DecodeTexture(d, tc.pixels);
                ++m_decodeFromVram;
                static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
                static int logged = 0;
                if (stats && logged++ < 12)
                    std::fprintf(stderr, "[upload] texture from VRAM: tbp %u tbw %u psm %u %ux%u (%s)\n", t.tbp0, t.tbw, t.psm, d.textureWidth,
                                 d.textureHeight, m_pendingUploads.empty() ? "nothing queued" : "not one queued upload's");

            }
            // [gta-recomp] its tag by content (gsHwSetTextureTagger), for the glyph classifier
            if (const GSHwTextureTagFn tagger = g_textureTagger.load(std::memory_order_relaxed);
                tagger && tc.w <= 256u && tc.h <= 256u && tc.pixels.size() == size_t(tc.w) * tc.h)
            {
                if (const int tag = tagger(tc.w, tc.h, tc.pixels.data()))
                    m_texTags[key] = tag;
                else
                    m_texTags.erase(key);
            }
            // [gta-recomp] anisotropic filtering samples a mip chain: built here, on the GS stage, not on the main thread's
            // GPU queue (PS2X_HW_CPU_MIPS=0: a render-target texture and GenerateMips each, as before)
            if (!tc.early && tc.pixels.size() == size_t(tc.w) * tc.h && !makeTextureEarly(tc, mipChain) && mipChain)
                buildMipChain(tc.pixels, tc.w, tc.h, tc.mips);
            ps2perf::add(ps2perf::Counter::TexDecodeUs, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                            ps2x::hostNow() - decodeStart).count()));
            f.cmds.push_back({CmdType::TexCreate, static_cast<uint32_t>(f.textures.size())});
            f.textures.push_back(std::move(tc));
            m_texLru[key] = m_frameIndex;
            if (m_texLru.size() > kMaxTextures)
                evictTextures();
            return true;
        }

        // [gta-recomp] With a free-threaded device (D3D11, Vulkan) a new texture is made by helper threads, right after its decode:
        // the driver's creation and first upload ran on the main thread between its draws, and a burst of new textures
        // (driving into a new area: 100-600 in a frame) held the picture back there (PERFORMANCE.md 21, issue #29); made
        // on the GS stage itself, the burst held back the frame being built. The helpers (two) make it - with its mip
        // chain for anisotropic filtering - while the GS stage goes on; the main thread takes it when it executes the
        // TexCreate (waiting only if it is not done yet). True when handed off (tc.pixels moved there).
        // PS2X_HW_EARLY_TEXTURES=0: made on the main thread, as before (the default with Vulkan; =1 turns it on there).
        bool makeTextureEarly(TexCreate &tc, bool mipChain, const GSDrawState *state = nullptr,
                              std::span<const uint8_t> source = {}, std::shared_ptr<const gsUploadLayout::Map> layout = {})
        {
            rhi::Device *dev = m_earlyDevice.load(std::memory_order_acquire);
            if (!dev)
                return false;
            static const bool adapt = [] {
                const char *e = std::getenv("PS2X_HW_ADAPTIVE_TEXTURES");
                return e && *e == '1';
            }();
            const bool adaptive = adapt && dev->backend() == rhi::Backend::Metal;
            const size_t pixels = size_t(tc.w) * tc.h;
            if (layout && (!adaptive || pixels < 16384u ||
                           (tc.w <= 256u && tc.h <= 256u && g_textureTagger.load(std::memory_order_relaxed))))
                return false; // immediate tag classification needs the decoded pixels on the GS stage
            if (adaptive && (pixels > (256u << 10) || source.size() > (1u << 20) ||
                             rhi::metalThermal::level.load(std::memory_order_relaxed) >= rhi::metalThermal::Level::Serious))
                return false;
            if (m_anisotropy > 1u && !mipChain)
                return false; // a chain by GenerateMips (PS2X_HW_CPU_MIPS=0): the immediate context, main thread only
            static const bool dumping = std::getenv("PS2X_HW_DUMP_TEX") != nullptr; // the executor writes t.pixels
            if (dumping)
                return false;
            // A single GS producer admits jobs, and consumers can only remove them while the snapshot is copied.
            if (adaptive)
            {
                std::lock_guard<std::mutex> lock(m_makeMutex);
                if (m_makeQueue.size() >= 8u)
                    return false;
            }
            auto job = std::make_shared<EarlyTexture>();
            job->w = tc.w;
            job->h = tc.h;
            job->mipChain = mipChain;
            job->adaptive = adaptive;
            if (layout)
            {
                auto upload = std::make_unique<EarlyTexture::FrozenUpload>();
                if (!m_cpu.SnapshotTexturePalette(*state, upload->palette))
                    return false;
                upload->source.assign(source.begin(), source.end());
                upload->layout = std::move(layout);
                job->upload = std::move(upload);
            }
            else
                job->pixels = std::move(tc.pixels);
            tc.early = job;
            {
                std::lock_guard<std::mutex> lock(m_makeMutex);
                m_makeQueue.push_back(std::move(job));
                const size_t wanted = adaptive ? std::min(textureWorkerLimit(), m_makeQueue.size() + m_makeRunning) : 2u;
                while (m_makers.size() < wanted)
                    m_makers.emplace_back([this, dev, adaptive] { textureMaker(*dev, adaptive); });
            }
            m_makeCv.notify_one();
            return true;
        }

        static size_t textureWorkerLimit()
        {
            if (rhi::metalThermal::level.load(std::memory_order_relaxed) >= rhi::metalThermal::Level::Fair)
                return 1;
            static const size_t limit = std::clamp(std::thread::hardware_concurrency(), 4u, 7u) - 3u;
            return limit;
        }

        void textureMaker(rhi::Device &dev, bool adaptive)
        {
#if defined(__APPLE__)
            if (adaptive)
                pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
            for (;;)
            {
                std::shared_ptr<EarlyTexture> job;
                {
                    std::unique_lock<std::mutex> lock(m_makeMutex);
                    m_makeCv.wait(lock, [&] {
                        return m_makeStop || (!m_makeQueue.empty() && (!adaptive || m_makeRunning < textureWorkerLimit()));
                    });
                    if (m_makeQueue.empty())
                        return;
                    job = std::move(m_makeQueue.front());
                    m_makeQueue.pop_front();
                    if (adaptive)
                        ++m_makeRunning;
                }
                if (!adaptive)
                {
                    job->make(dev);
                    job->claim.finish();
                    continue;
                }
                if (job->claim.take())
                {
                    try { job->make(dev); }
                    catch (const std::bad_alloc &) {} // decoded inputs stay owned for the first-use retry
                    job->claim.finish();
                }
                {
                    std::lock_guard<std::mutex> lock(m_makeMutex);
                    --m_makeRunning;
                }
                m_makeCv.notify_one();
            }
        }

        void stopTextureMakers()
        {
            {
                std::lock_guard<std::mutex> lock(m_makeMutex);
                m_makeStop = true;
            }
            m_makeCv.notify_all();
            for (std::thread &t : m_makers)
                t.join();
            m_makers.clear();
        }

        void evictTextures()
        {
            ++m_texEvictions;
            std::vector<std::pair<uint64_t, uint64_t>> byAge(m_texLru.begin(), m_texLru.end());
            std::sort(byAge.begin(), byAge.end(), [](auto &a, auto &b) { return a.second < b.second; });
            Frame &f = *m_frame;
            for (size_t i = 0; i < byAge.size() / 4; ++i)
            {
                if (byAge[i].second == m_frameIndex)
                    break;
                f.cmds.push_back({CmdType::TexDelete, static_cast<uint32_t>(f.texDeletes.size())});
                f.texDeletes.push_back(byAge[i].first);
                ++m_texStateVersion;
                m_texLru.erase(byAge[i].first);
            }
        }

        // [gta-recomp] scissorMaxY: the GS writes nothing below the scissor, so a draw whose vertices reach further
        // (VCS's sky gradient goes to y 738 on a 448-line screen) must not grow the target past it. An oversized target
        // claims VRAM pages it never uses, and an upload there (the game puts a texture into the Z-buffer area at
        // night) dropped the whole picture: the evening black frames.
        void noteTarget(uint32_t fbp, uint32_t fbw, uint32_t psm, const HwVertex *v, uint32_t n, uint32_t scissorMaxY)
        {
            auto found = m_rts.find(fbp);
            if (found == m_rts.end())
            {
                ++m_texStateVersion; // a new render target: textures there now come from it
                ++m_rtVersion;
            }
            RtInfo &rt = found != m_rts.end() ? found->second : m_rts[fbp];
            if (fbw > rt.fbw)
                ++m_rtVersion;
            rt.fbw = std::max(rt.fbw, fbw);
            rt.psm = psm;
            float maxY = 0.0f;
            for (uint32_t i = 0; i < n; ++i)
                maxY = std::max(maxY, v[i].y);
            maxY = std::min(maxY, static_cast<float>(scissorMaxY) + 1.0f); // vertex y is an edge: pixels up to maxY - 1
            uint32_t pw, ph;
            pageSize(psm, pw, ph);
            const uint32_t lastLine = static_cast<uint32_t>(std::max(maxY - 1.0f, 0.0f));
            const uint32_t rows = std::min<uint32_t>(32u, lastLine / ph + 1u);
            rt.recentRows = std::max(rt.recentRows, rows);
            if (rows > rt.pageRows)
            {
                ++m_texStateVersion;
                ++m_rtVersion;
                static int logged = 0;
                if (rows > 15u && logged < 40 && logDrops())
                {
                    ++logged;
                    std::fprintf(stderr, "[gs-hw] rt fbp=%u fbw=%u grows to %u page rows: draw of %u vertices, max y %.0f, scissor %u\n", fbp,
                                 fbw, rows, n, maxY, scissorMaxY);
                }
            }
            rt.pageRows = std::max(rt.pageRows, std::max<uint32_t>(rows, 1u));
        }

        void touchTransferDest()
        {
            ++m_texStateVersion;
            const GSTransferCommand &t = m_transfer;
            uint32_t first, last;
            pageRange(t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.bitbltbuf.dpsm, t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw,
                      t.trxreg.rrh, first, last);
            for (uint32_t p = first; p < last && p < kPages; ++p)
                ++m_pageGen[p];
            std::vector<uint16_t> written; // [gta-recomp] blocks this upload wrote (for patchTarget), filled on demand
            bool writtenKnown = false;
            auto uploadBlocks = [&]() -> const std::vector<uint16_t> & {
                if (!writtenKnown)
                {
                    rectBlocks(t.bitbltbuf.dpsm, t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw,
                               t.trxreg.rrh, written, nullptr);
                    writtenKnown = true;
                }
                return written;
            };
            // An upload over a render target: copy the uploaded rect into it (same base), copy the blocks it wrote
            // (other base), or drop the target (formats without a block layout).
            for (auto it = m_rts.begin(); it != m_rts.end();)
            {
                const uint32_t rtFirst = it->first * 32u / 32u * 1u; // fbp is in 8 KiB pages already
                const uint32_t rtLast = it->first + it->second.pageRows * it->second.fbw;
                if (first < rtLast && last > rtFirst)
                {
                    Frame &f = *m_frame;
                    if (t.bitbltbuf.dbp == it->first * 32u && t.bitbltbuf.dbw == it->second.fbw && t.trxreg.rrw && t.trxreg.rrh)
                    {
                        RtUpload up;
                        up.fbp = it->first;
                        up.fbw = it->second.fbw;
                        up.x = t.trxpos.dsax;
                        up.y = t.trxpos.dsay;
                        up.w = std::min<uint32_t>(t.trxreg.rrw, 2048u);
                        up.h = std::min<uint32_t>(t.trxreg.rrh, 2048u);
                        up.pixels.resize(static_cast<size_t>(up.w) * up.h);
                        const uint32_t psm = it->second.psm;
                        for (uint32_t y = 0; y < up.h; ++y)
                            for (uint32_t x = 0; x < up.w; ++x)
                            {
                                uint32_t v = m_cpu.ReadVram(psm, it->first * 32u, up.fbw, up.x + x, up.y + y);
                                if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
                                    v = ((v & 0x1Fu) << 3) | (((v >> 5) & 0x1Fu) << 11) | (((v >> 10) & 0x1Fu) << 19) |
                                        ((v & 0x8000u) ? 0x80000000u : 0u);
                                up.pixels[static_cast<size_t>(y) * up.w + x] = v;
                            }
                        f.cmds.push_back({CmdType::RtUpload, static_cast<uint32_t>(f.rtUploads.size())});
                        f.rtUploads.push_back(std::move(up));
                        ++it;
                    }
                    else if (patchTargets() && patchTarget(it->first, it->second, uploadBlocks()))
                    {
                        ++it; // [gta-recomp] the written blocks were copied into the target
                    }
                    else
                    {
                        static int logged = 0; // [gta-recomp] which uploads drop render targets (evening black frames)
                        if (logged < 200 && logDrops())
                        {
                            ++logged;
                            std::fprintf(stderr,
                                         "[gs-hw] upload dbp=%u dbw=%u psm=%u %ux%u at %u,%u (pages %u-%u) drops rt fbp=%u fbw=%u rows=%u "
                                         "(pages %u-%u)\n",
                                         t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.bitbltbuf.dpsm, t.trxreg.rrw, t.trxreg.rrh, t.trxpos.dsax,
                                         t.trxpos.dsay, first, last, it->first, it->second.fbw, it->second.pageRows, rtFirst, rtLast);
                        }
                        f.cmds.push_back({CmdType::RtDrop, static_cast<uint32_t>(f.rtDrops.size())});
                        f.rtDrops.push_back(it->first);
                        it = m_rts.erase(it);
                        ++m_rtVersion;
                    }
                }
                else
                {
                    ++it;
                }
            }
        }

        // ---- state --------------------------------------------------------------------------------------------
        struct RtInfo
        {
            uint32_t fbw = 1, psm = 0, pageRows = 1;
            uint32_t recentRows = 0; // [gta-recomp] rows drawn since the last trim (shrinkTargets)
        };

        // [gta-recomp] A target grows to the tallest draw ever made into it (VCS clears all of VRAM through FBP 0 at
        // boot: 1472 lines); every 300 frames trim each target to what was drawn in that time, so it stops claiming
        // pages other data lives in (an upload there would drop or rewrite it for nothing).
        void shrinkTargets()
        {
            if (m_frameIndex % 300u != 0u)
                return;
            for (auto &[fbp, rt] : m_rts)
            {
                if (rt.recentRows && rt.recentRows < rt.pageRows)
                {
                    if (logDrops())
                        std::fprintf(stderr, "[gs-hw] rt fbp=%u trimmed %u -> %u page rows\n", fbp, rt.pageRows, rt.recentRows);
                    rt.pageRows = rt.recentRows;
                    ++m_texStateVersion;
                    ++m_rtVersion;
                }
                rt.recentRows = 0;
            }
        }

        // [gta-recomp] Block (8x8 / 16x8 pixels) position inside a page for each of its 32 blocks, per format; false for
        // formats GSMem::RectBlocks does not know.
        bool blockLayout(uint32_t psm, std::array<std::pair<uint8_t, uint8_t>, 32> &where, uint32_t &bw, uint32_t &bh)
        {
            uint32_t pw, ph;
            pageSize(psm, pw, ph);
            bw = pw / 8u;
            bh = ph / 4u;
            if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
            {
                bw = 16u;
                bh = 8u;
            }
            if (pw / bw * (ph / bh) != 32u)
                return false;
            std::vector<uint16_t> touched;
            for (uint32_t by = 0; by < ph / bh; ++by)
                for (uint32_t bx = 0; bx < pw / bw; ++bx)
                {
                    touched.clear();
                    if (!GSMem::RectBlocks(psm, 0u, pw / 64u, bx * bw, by * bh, bw, bh, touched, nullptr) || touched.size() != 1u ||
                        touched[0] >= 32u)
                        return false;
                    where[touched[0]] = {static_cast<uint8_t>(bx), static_cast<uint8_t>(by)};
                }
            return true;
        }

        // [gta-recomp] PS2X_HW_PATCH_TARGETS=1 turns patchTarget on. Off by default: VCS streams textures into the VRAM
        // around its bloom buffer (FBP 420) every frame - ~6000 small uploads a second - and patching each one costs
        // more than the game frame (3 fps). Doing it right needs lazy patching (dirty blocks resolved only when the
        // target is read); until then overlapped targets are dropped as before.
        static bool patchTargets()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_PATCH_TARGETS");
                return e && *e && *e != '0';
            }();
            return on;
        }

        // [gta-recomp] An upload that overlaps a render target at another base: copy just the blocks it wrote into the
        // target (as the GS would - the rest of the target keeps what was drawn), read back from CPU VRAM in the
        // target's own layout. VCS puts a CLUT inside its bloom buffer and a texture in the Z-buffer area each frame;
        // dropping the whole target there lost the picture. False when the format is not supported (then drop).
        bool patchTarget(uint32_t fbp, const RtInfo &rt, const std::vector<uint16_t> &written)
        {
            std::array<std::pair<uint8_t, uint8_t>, 32> where{};
            uint32_t bw = 0, bh = 0, pw = 0, ph = 0;
            if (!blockLayout(rt.psm, where, bw, bh))
                return false;
            pageSize(rt.psm, pw, ph);
            const uint32_t firstBlock = fbp * 32u, lastBlock = (fbp + rt.pageRows * rt.fbw) * 32u;
            std::vector<uint32_t> perPage(rt.pageRows * rt.fbw, 0u); // bitmask of written blocks per target page
            uint32_t count = 0;
            for (uint16_t b : written)
                if (b >= firstBlock && b < lastBlock)
                {
                    perPage[(b - firstBlock) / 32u] |= 1u << ((b - firstBlock) % 32u);
                    ++count;
                }
            if (!count)
                return true;
            // Large overwrites (VCS: a 512x512 texture into the Z-buffer area every frame, seen through the Z-clear view
            // FBP 280) are dropped as before: reading them back per pixel cost ~200 ms a frame, and a target mostly
            // overwritten has little worth keeping. Small ones (a CLUT inside the bloom buffer) are patched.
            if (count > 256u)
                return false;
            static uint64_t patches = 0, blocks = 0;
            ++patches;
            blocks += count;
            if (logDrops() && (patches & (patches - 1)) == 0) // powers of two
                std::fprintf(stderr, "[gs-hw] patched %llu uploads into targets (%llu blocks; last: fbp %u, %u blocks)\n",
                             static_cast<unsigned long long>(patches), static_cast<unsigned long long>(blocks), fbp, count);
            Frame &f = *m_frame;
            auto emit = [&](uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
                RtUpload up;
                up.fbp = fbp;
                up.fbw = rt.fbw;
                up.x = x;
                up.y = y;
                up.w = w;
                up.h = h;
                up.pixels.resize(static_cast<size_t>(w) * h);
                for (uint32_t yy = 0; yy < h; ++yy)
                    for (uint32_t xx = 0; xx < w; ++xx)
                    {
                        uint32_t v = m_cpu.ReadVram(rt.psm, fbp * 32u, rt.fbw, x + xx, y + yy);
                        if (rt.psm == GS_PSM_CT16 || rt.psm == GS_PSM_CT16S)
                            v = ((v & 0x1Fu) << 3) | (((v >> 5) & 0x1Fu) << 11) | (((v >> 10) & 0x1Fu) << 19) |
                                ((v & 0x8000u) ? 0x80000000u : 0u);
                        up.pixels[static_cast<size_t>(yy) * w + xx] = v;
                    }
                f.cmds.push_back({CmdType::RtUpload, static_cast<uint32_t>(f.rtUploads.size())});
                f.rtUploads.push_back(std::move(up));
            };
            for (uint32_t pg = 0; pg < perPage.size(); ++pg)
            {
                const uint32_t mask = perPage[pg];
                if (!mask)
                    continue;
                const uint32_t px = (pg % rt.fbw) * pw, py = (pg / rt.fbw) * ph;
                if (mask == 0xFFFFFFFFu)
                {
                    emit(px, py, pw, ph);
                    continue;
                }
                for (uint32_t k = 0; k < 32u; ++k)
                    if (mask & (1u << k))
                        emit(px + where[k].first * bw, py + where[k].second * bh, bw, bh);
            }
            return true;
        }
        static constexpr uint32_t kPages = 512u; // 4 MiB / 8 KiB
        static constexpr size_t kMaxTextures = 3000u;
        static constexpr size_t kMaxMeshes = 12000u; // [gta-recomp] native draws' vertex data (~3-10 KB each)

        uint32_t m_scale;
        bool m_nativeFrame = false; // [gta-recomp] GSHwOptions::nativeFrame
        uint32_t m_msaa = 1, m_anisotropy = 0; // [gta-recomp] GSHwOptions
        uint64_t m_glyphGeneration = 0;        // [gta-recomp] the glyph atlas the executor has (gsHwSetGlyphAtlas)
        std::atomic<rhi::Device *> m_earlyDevice{nullptr}; // [gta-recomp] makeTextureEarly: set by the main thread
        std::mutex m_makeMutex;                             // [gta-recomp] makeTextureEarly's helper threads
        std::condition_variable m_makeCv;
        std::deque<std::shared_ptr<EarlyTexture>> m_makeQueue;
        std::vector<std::thread> m_makers;
        bool m_makeStop = false;
        size_t m_makeRunning = 0; // [gta-recomp] adaptive helper limit (m_makeMutex)
        GSCpuBackend m_cpu;
        GSTransferCommand m_transfer{};
        std::unique_ptr<Frame> m_frame;
        uint64_t m_frameIndex = 0;
        uint32_t m_pageGen[kPages]{};
        struct UploadRecord // [gta-recomp] last whole-transfer upload per destination (see UploadImage)
        {
            uint64_t hash = 0;
            uint32_t first = 0;
            std::vector<uint32_t> gens;
        };
        std::unordered_map<uint64_t, UploadRecord> m_uploads;
        struct UploadInfo // [gta-recomp] last whole upload per base pointer (content-keyed textures)
        {
            uint64_t hash = 0;
            uint64_t pendingId = kNoPending;
            uint32_t dbw = 0, dpsm = 0, x = 0, y = 0, w = 0, h = 0, first = 0;
            uint32_t raster = 0; // [gta-recomp] the game's raster it sent (RAM address), 0 unknown
            std::vector<uint32_t> gens;
        };
        uint64_t m_texNamed = 0, m_texUnnamed = 0; // [gta-recomp] textures made, by whether their raster is known
        uint64_t m_bindCalls = 0, m_bindRepeats = 0, m_bindLookups = 0, m_bindLookupHits = 0; // [gta-recomp] PS2X_HW_UPSTATS
        std::unordered_map<uint32_t, UploadInfo> m_uploadAt;
        uint64_t m_skippedUploads = 0;
        uint64_t m_rectsReused = 0, m_rectsChecked = 0, m_rectMismatches = 0;
        const int m_pendingCompare = [] {
            const char *e = std::getenv("PS2X_HW_PENDING_COMPARE");
            return !e ? 0 : *e == 'v' ? 2 : *e == '1' ? 1 : 0;
        }();
        uint64_t m_compareProbes = 0, m_compareHits = 0, m_compareBytes = 0, m_compareMismatches = 0;
        uint64_t m_compareBytesProbed = 0; // [gta-recomp] compare work even when no skip succeeds
        std::unordered_map<uint64_t, uint64_t> m_texLru;  // key -> last frame used
        std::unordered_map<uint64_t, int> m_texTags;      // [gta-recomp] gsHwSetTextureTagger: a texture key's tag (GS stage)
        std::unordered_map<uint64_t, uint64_t> m_meshLru; // [gta-recomp] native draws' meshes: key -> last frame used
        std::unordered_map<uint32_t, RtInfo> m_rts;       // fbp -> extent (game thread's view)
        struct TexBindInput // [gta-recomp] bindTexture cache (see there)
        {
            uint64_t version;
            uint32_t tbp0, cbp;
            uint16_t w, h;
            uint8_t tbw, psm, cpsm, csm, csa, ta0, ta1, aem;
        };
        uint64_t m_texStateVersion = 1;
        TexBindInput m_bindIn{};
        HwState m_bindOut{};
        bool m_bindResult = false, m_bindCacheValid = false;
        uint64_t m_bindTouchedFrame = 0;
        struct BindMemo // [gta-recomp] bindTexture's second level
        {
            TexBindInput in{};
            uint64_t deps = 0, texKey = 0, touchedFrame = 0;
            uint32_t rtFbp = 0;
            uint16_t rtOx = 0, rtOy = 0;
            uint8_t texIsRt = 0;
            bool result = false, valid = false;
        };
        static constexpr size_t kBindMemoSize = 4096;
        std::vector<BindMemo> m_bindMemo = std::vector<BindMemo>(kBindMemoSize);
        uint64_t m_rtVersion = 1;    // [gta-recomp] the render targets (m_rts) changed: bindTexture's memo
        uint64_t m_texEvictions = 0; // [gta-recomp] evictTextures ran: bindTexture's memo
        uint64_t m_bindMemoHits = 0;
        std::deque<PendingUpload> m_pendingUploads;       // [gta-recomp] lazy uploads, in submission order
        uint64_t m_pendingFrontId = 0;                    // id of m_pendingUploads.front()
        std::vector<uint16_t> m_blockPending = std::vector<uint16_t>(kBlocks, 0u); // queued uploads touching each block
        std::vector<std::vector<uint64_t>> m_blockWriters = std::vector<std::vector<uint64_t>>(kBlocks); // their ids
        // ids of every queued upload touching each block, also after a later one overwrote it completely (m_blockWriters
        // forgets those) - materializeBlocks' index; ids of uploads no longer queued are pruned when met
        std::vector<std::vector<uint64_t>> m_blockUploads = std::vector<std::vector<uint64_t>>(kBlocks);
        std::vector<uint16_t> m_scratchWork;
        std::vector<size_t> m_scratchTakeList;
        std::vector<uint16_t> m_scratchTouched, m_scratchFull, m_scratchRead;
        std::vector<uint32_t> m_wantStamp = std::vector<uint32_t>(kBlocks, 0u);
        uint32_t m_wantGeneration = 0;
        std::vector<uint8_t> m_scratchTake;
        size_t m_pendingBytes = 0;
        uint64_t m_lazyDeferred = 0, m_lazyWritten = 0, m_lazyDropped = 0;
        uint64_t m_clutFromUpload = 0, m_clutVerifySame = 0, m_clutVerifyDiffer = 0; // [gta-recomp] loadClutFromQueuedUpload
        uint64_t m_decodeFromUpload = 0, m_decodeVerifySame = 0, m_decodeVerifyDiffer = 0; // [gta-recomp] decodeFromQueuedUpload
        uint64_t m_decodeCrossFormat = 0, m_decodeFromVram = 0, m_decodeFast = 0;
        gsUploadLayout::Cache m_uploadLayouts; // [gta-recomp] GS-thread-only geometry cache
        NativeBatchStats m_nativeBatchStats; // [gta-recomp] producer-side potential draws saved
        uint64_t m_layoutUs = 0, m_layoutBuildUs = 0, m_layoutVerifySame = 0, m_layoutVerifyDiffer = 0;
        uint64_t m_layoutJobs = 0;
        std::vector<int32_t> m_scratchPixelAt; // decodeFromQueuedUpload: upload pixel index by VRAM address
        uint64_t m_lazyWhy[4]{}; // what forced queued uploads out: clut load, texture decode, direct upload, other
        std::unordered_map<uint32_t, DepthInfo> m_depthBufs; // zbp -> format / width

        std::mutex m_queueMutex;
        std::condition_variable m_queueCv;
        std::deque<std::unique_ptr<Frame>> m_queue;
        std::vector<std::unique_ptr<Frame>> m_freeFrames; // executed frames for reuse (m_queueMutex)

        // main thread
        std::unique_ptr<RhiExecutor> m_rhi; // [gta-recomp] the renderer (D3D11)
        uint64_t m_executedFrames = 0;
        uint64_t m_displayContent = 0; // [gta-recomp] Metal trace only
        uint32_t m_loggedTransfers = 0, m_loggedTextures = 0;
        bool m_dumped = false;
        bool m_f12Down = false; // [gta-recomp]
        bool m_dumpPending = false; // [gta-recomp] F12 / PS2X_HW_DUMP waiting for a frame with draws
        int m_dumpBatchesLeft = 0;  // [gta-recomp] PS2X_HW_DUMP_BATCHES
        uint32_t m_3dHistory = ~0u; // [gta-recomp] showing3d: had3d of the last 32 frames, newest in bit 0
        std::atomic<bool> m_showing3d{true}; // main thread writes, the game thread's Submit reads
        std::atomic<bool> m_shownWide{true}; // [gta-recomp] the displayed picture's shape: the presented one (showing3d)
        bool m_menuShown = false;            // [gta-recomp] 4:3 because of the game's menu (decideShape)

        // 3D or not over the last 32 frames (the game draws 3D in every other VBlank at 30 fps): 3D in 4 or more of them
        // shows 3D, none shows 2D, in between keeps the current shape (fades, loading flashes).
        // [gta-recomp] Decided per frame when it is executed, from all of it: the game's menu over no 3D (the pause menu)
        // is 4:3 at once, and the first 3D frame after it wide at once (half a second of the menu's backdrop stretched
        // on the way in and four frames of the game squashed into 4:3 on the way out before; PS2X_HW_MENU_SWITCH=0: the
        // history alone, as before).
        void decideShape(Frame &frame)
        {
            static const bool menuSwitch = [] {
                const char *e = std::getenv("PS2X_HW_MENU_SWITCH");
                return !(e && e[0] == '0');
            }();
            m_3dHistory = (m_3dHistory << 1) | (frame.had3d ? 1u : 0u);
            // [gta-recomp] gsHwSetFill2d: frames without 3D (menus, loading screens) wide like the game's
            if (g_fill2d.load(std::memory_order_relaxed))
            {
                m_3dHistory = ~0u;
                m_showing3d = true;
                m_menuShown = false;
                frame.shown = 1;
                return;
            }
            if (menuSwitch && frame.menu && !frame.had3d)
            {
                m_3dHistory = 0u;
                m_menuShown = true;
            }
            else if (menuSwitch && frame.had3d && m_menuShown)
                m_3dHistory = ~0u;
            const int n = std::popcount(m_3dHistory);
            if (n >= 4)
            {
                m_showing3d = true;
                m_menuShown = false;
            }
            else if (n == 0)
                m_showing3d = false;
            frame.shown = m_showing3d.load(std::memory_order_relaxed) ? 1 : 0;
        }

    public:
        bool showing3d() const override { return m_shownWide.load(std::memory_order_relaxed); }

        // [gta-recomp] The recording side's guess whether the frame is shown wide, for the draws squeezed into the
        // buffer itself (the HUD layer's squeeze waits for decideShape): m_showing3d when the frame first asks, kept for
        // the whole frame.
        bool frameWide()
        {
            Frame &f = *m_frame;
            if (f.wide3d < 0)
                f.wide3d = m_showing3d.load(std::memory_order_relaxed) ? 1 : 0;
            return f.wide3d != 0;
        }
        std::string lastFrameInfo() const override
        {
            std::lock_guard<std::mutex> lock(m_infoMutex);
            return m_lastInfo;
        }
        mutable std::mutex m_infoMutex; // [gta-recomp] lastFrameInfo
        std::string m_lastInfo;
    };
}

std::unique_ptr<GSHwBackendHandle> makeHwRasterBackend(const GSHwOptions &options)
{
    return std::make_unique<HwBackend>(options);
}

std::string gsHwDrawSourceReport(bool reset) // [gta-recomp]
{
    std::lock_guard<std::mutex> lock(g_drawSourcesMutex);
    return g_drawSources.report(reset);
}

// [gta-recomp] The pack's probes read on a helper thread as soon as it is switched on: read at the first draw that wanted
// them (a few hundred files), the matches came after the first loading screen had gone.
void gsHwPreloadHudPack()
{
    if (g_hudPackDir.empty())
        return;
    std::thread([dir = g_hudPackDir] { hudpack::entries(dir); }).detach();
}
