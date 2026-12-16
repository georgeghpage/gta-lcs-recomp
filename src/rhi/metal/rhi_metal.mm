// Metal backend of rhi.h (macOS on Apple Silicon, docs/MACOS.md). The only file that sees Metal. Objective-C++ with
// ARC. It keeps D3D11's behaviour, which the renderer was written against (rhi_d3d11.cpp), as the Vulkan backend does:
//
// - Metal's clip space is D3D's (y up, depth 0..1, pixel centres at +0.5): no flip.
// - Shaders are MSL text (tools/hlsl_msl.py: HLSL -> SPIR-V -> SPIRV-Cross), compiled here at run time with fast math
//   off - the Command Line Tools have no Metal compiler, the OS does. Bindings follow the D3D registers: cbuffer bN ->
//   [[buffer(N)]] in both stages, tN -> [[texture(N)]], sN -> [[sampler(N)]]; vertex buffers at buffer 30.
// - Unbound texture slots read zeros (a 1x1 black texture and a default sampler), as D3D's null views do; so does a
//   texture that is also the pass's target.
// - State (pipeline, buffers, textures, viewport, scissor) stays set across draws and passes, as in D3D11; beginPass
//   unbinds the textures and resets the viewport and scissor to the target. Each new render encoder gets it all again.
// - Dynamic buffers rewritten whole (WRITE_DISCARD): each update takes a new slice of the frame's upload ring, so
//   draws encoded earlier keep their data; a buffer drawn in a later frame without an update is copied again from its
//   CPU copy.
// - A pass's render encoder starts at its first draw; copies, uploads and readbacks inside a pass end it and the next
//   draw starts another that loads the contents (counted as suspends in PS2X_RHI_STATS: on a tile-based GPU each one
//   stores and reloads the target).
// - New render targets and depth textures start cleared to zero (D3D drivers hand them out that way).
// - Objects freed while the GPU may still use them stay alive: command buffers retain what they use. Freed objects
//   unbind themselves.
#include "rhi/rhi.h"
#include "rhi/metal/encoder_binding.h"
#include "rhi/metal/host_trace.h"
#include "rhi/metal/thermal_policy.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if !__has_feature(objc_arc)
#error "rhi_metal.mm is built with ARC (-fobjc-arc)"
#endif

namespace rhi
{
    namespace
    {
        constexpr uint32_t kFrames = 2;             // frames in flight
        constexpr uint32_t kUniformSlots = 4;       // cbuffer b0..b3
        constexpr uint32_t kTextureSlots = 8;       // t0..t7 / s0..s7
        constexpr uint32_t kVertexBufferIndex = 30; // tools/hlsl_msl.py
        constexpr size_t kRingChunk = 8u << 20;
        constexpr size_t kRingAlign = 256u;

        MTLPixelFormat pixelFormat(Format f)
        {
            switch (f)
            {
            case Format::RGBA8: return MTLPixelFormatRGBA8Unorm;
            case Format::R32F: return MTLPixelFormatR32Float;
            case Format::D32F: return MTLPixelFormatDepth32Float;
            default: return MTLPixelFormatInvalid;
            }
        }

        uint32_t bytesPerPixel(Format f) { return f == Format::Unknown ? 0u : 4u; }

        MTLBlendFactor blendFactor(BlendFactor f)
        {
            switch (f)
            {
            case BlendFactor::Zero: return MTLBlendFactorZero;
            case BlendFactor::One: return MTLBlendFactorOne;
            case BlendFactor::SrcAlpha: return MTLBlendFactorSourceAlpha;
            case BlendFactor::InvSrcAlpha: return MTLBlendFactorOneMinusSourceAlpha;
            case BlendFactor::DstAlpha: return MTLBlendFactorDestinationAlpha;
            case BlendFactor::InvDstAlpha: return MTLBlendFactorOneMinusDestinationAlpha;
            case BlendFactor::Src1Alpha: return MTLBlendFactorSource1Alpha;
            case BlendFactor::InvSrc1Alpha: return MTLBlendFactorOneMinusSource1Alpha;
            case BlendFactor::Constant: return MTLBlendFactorBlendColor;
            case BlendFactor::InvConstant: return MTLBlendFactorOneMinusBlendColor;
            }
            return MTLBlendFactorOne;
        }

        MTLBlendOperation blendOp(BlendOp op)
        {
            switch (op)
            {
            case BlendOp::Add: return MTLBlendOperationAdd;
            case BlendOp::Subtract: return MTLBlendOperationSubtract;
            case BlendOp::ReverseSubtract: return MTLBlendOperationReverseSubtract;
            case BlendOp::Min: return MTLBlendOperationMin;
            case BlendOp::Max: return MTLBlendOperationMax;
            }
            return MTLBlendOperationAdd;
        }

        MTLCompareFunction compare(Compare c)
        {
            switch (c)
            {
            case Compare::Never: return MTLCompareFunctionNever;
            case Compare::Less: return MTLCompareFunctionLess;
            case Compare::Equal: return MTLCompareFunctionEqual;
            case Compare::LessEqual: return MTLCompareFunctionLessEqual;
            case Compare::Greater: return MTLCompareFunctionGreater;
            case Compare::NotEqual: return MTLCompareFunctionNotEqual;
            case Compare::GreaterEqual: return MTLCompareFunctionGreaterEqual;
            case Compare::Always: return MTLCompareFunctionAlways;
            }
            return MTLCompareFunctionAlways;
        }

        MTLVertexFormat vertexFormat(VertexFormat f)
        {
            switch (f)
            {
            case VertexFormat::Float1: return MTLVertexFormatFloat;
            case VertexFormat::Float2: return MTLVertexFormatFloat2;
            case VertexFormat::Float3: return MTLVertexFormatFloat3;
            case VertexFormat::Float4: return MTLVertexFormatFloat4;
            case VertexFormat::UByte4Norm: return MTLVertexFormatUChar4Normalized;
            case VertexFormat::UInt1: return MTLVertexFormatUInt;
            }
            return MTLVertexFormatFloat4;
        }

        MTLPrimitiveType primitive(Topology t)
        {
            switch (t)
            {
            case Topology::Triangles: return MTLPrimitiveTypeTriangle;
            case Topology::TriangleStrip: return MTLPrimitiveTypeTriangleStrip;
            case Topology::Lines: return MTLPrimitiveTypeLine;
            case Topology::Points: return MTLPrimitiveTypePoint;
            }
            return MTLPrimitiveTypeTriangle;
        }

        // the RHI's write mask is R = bit 0 ... A = bit 3 (D3D's); Metal's is A = bit 0 ... R = bit 3
        MTLColorWriteMask writeMask(uint8_t m)
        {
            MTLColorWriteMask out = MTLColorWriteMaskNone;
            if (m & 1u)
                out |= MTLColorWriteMaskRed;
            if (m & 2u)
                out |= MTLColorWriteMaskGreen;
            if (m & 4u)
                out |= MTLColorWriteMaskBlue;
            if (m & 8u)
                out |= MTLColorWriteMaskAlpha;
            return out;
        }

        NSString *nsString(const char *s) { return s ? [NSString stringWithUTF8String:s] : nil; }

        const char *thermalName(NSProcessInfoThermalState state)
        {
            switch (state)
            {
            case NSProcessInfoThermalStateNominal: return "nominal";
            case NSProcessInfoThermalStateFair: return "fair";
            case NSProcessInfoThermalStateSerious: return "serious";
            case NSProcessInfoThermalStateCritical: return "critical";
            }
            return "unknown";
        }

        class MetalDevice;

        class MtlTexture final : public Texture
        {
        public:
            MtlTexture(MetalDevice *owner, const TextureDesc &desc) : owner(owner) { m_desc = desc; }
            ~MtlTexture() override;
            uint32_t actualSamples() const override { return [texture sampleCount]; }
            MetalDevice *owner;
            id<MTLTexture> texture = nil;
        };

        class MtlBuffer final : public Buffer
        {
        public:
            MtlBuffer(MetalDevice *owner, const BufferDesc &desc) : owner(owner) { m_desc = desc; }
            ~MtlBuffer() override;
            MetalDevice *owner;
            id<MTLBuffer> buffer = nil;      // static buffers (dynamic = false): their own storage
            std::vector<uint8_t> shadow;     // dynamic buffers: the CPU copy, placed in the frame's ring when used
            id<MTLBuffer> placed = nil;      // ... where the current contents are this frame
            size_t placedOffset = 0;
            uint64_t placedFrame = ~0ull;
            bool frameStream = false;
        };

        class MtlSampler final : public Sampler
        {
        public:
            id<MTLSamplerState> state = nil;
        };

        class MtlPipeline final : public Pipeline
        {
        public:
            MtlPipeline(MetalDevice *owner) : owner(owner) {}
            ~MtlPipeline() override;
            MetalDevice *owner;
            PipelineDesc desc;
            id<MTLFunction> vs = nil, ps = nil;
            MTLVertexDescriptor *vertexDescriptor = nil;
            MTLPrimitiveType primitive = MTLPrimitiveTypeTriangle;
            std::unordered_map<uint32_t, id<MTLRenderPipelineState>> variants; // by (colour, depth, samples)
            bool failed = false;
        };

        struct Ring
        {
            struct Chunk
            {
                id<MTLBuffer> buffer = nil;
                size_t used = 0;
            };
            std::vector<Chunk> chunks;
            size_t current = 0;
            size_t usedBytes = 0;

            void reset()
            {
                for (Chunk &c : chunks)
                    c.used = 0;
                current = 0;
                usedBytes = 0;
                // Keep at most four chunks per ring. A single large upload can exceed kRingChunk.
                if (chunks.size() > 4u)
                    chunks.resize(4u);
            }
        };

        struct TraceFrame
        {
            uint64_t semaphoreNs = 0, commandNs = 0, drawableNs = 0, readbackNs = 0, commitNs = 0;
            uint64_t libraryNs = 0, pipelineNs = 0;
            unsigned libraries = 0, pipelineMisses = 0, pipelineFailures = 0, commandFailures = 0;
            unsigned buffers = 0, dropped = 0, readbacks = 0, resolves = 0, resolveCopies = 0, suspensions = 0;
            unsigned resolveClearsAvoided = 0;
            unsigned sampleMask = 0; // effective counts (Metal sample counts are powers of two)
            const char *semaphoreFrom = "none";
            const char *presentation = "not_requested";
        };

        struct TracePresentations
        {
            struct Slot
            {
                uint64_t serial = 0;
                double time = 0;
                std::atomic<bool> ready{false};
            };
            std::array<Slot, 64> slots;
            size_t next = 0;

            void drain()
            {
                for (auto &slot : slots)
                {
                    if (!slot.ready.load(std::memory_order_acquire))
                        continue;
                    std::fprintf(stderr, "[metal-trace] presented frame=%llu time=%.9f\n",
                                 static_cast<unsigned long long>(slot.serial), slot.time);
                    slot.serial = 0;
                    slot.ready.store(false, std::memory_order_relaxed);
                }
            }
        };

        struct TraceCompletions
        {
            struct Slot
            {
                uint64_t serial = 0;
                unsigned ordinal = 0;
                const char *kind = nullptr;
                const char *status = nullptr;
                double start = 0, end = 0;
                std::atomic<bool> ready{false};
            };
            std::array<Slot, 64> slots;
            size_t next = 0; // submission and draining are on the render thread

            static void print(uint64_t serial, unsigned ordinal, const char *kind, const char *status, double start, double end)
            {
                std::fprintf(stderr, "[metal-trace] buffer frame=%llu ordinal=%u kind=%s status=%s start=%.9f end=%.9f\n",
                             static_cast<unsigned long long>(serial), ordinal, kind, status, start, end);
            }

            void drain()
            {
                for (auto &slot : slots)
                {
                    if (!slot.ready.load(std::memory_order_acquire))
                        continue;
                    print(slot.serial, slot.ordinal, slot.kind, slot.status, slot.start, slot.end);
                    slot.kind = nullptr;
                    slot.ready.store(false, std::memory_order_relaxed);
                }
            }
        };

        struct BindingCount
        {
            uint64_t requested = 0, identical = 0, skipped = 0;
        };

        struct BindingTrace
        {
            struct BufferSlice
            {
                id<MTLBuffer> buffer = nil;
                size_t offset = 0;
                bool operator==(const BufferSlice &) const = default;
            };
            struct EncoderState
            {
                metal::EncoderBinding<id<MTLRenderPipelineState>> pipeline;
                metal::EncoderBinding<id<MTLDepthStencilState>> depth;
                metal::EncoderBinding<MTLDepthClipMode> clip;
                metal::EncoderBinding<MTLCullMode> cull;
                metal::EncoderBinding<BufferSlice> vertex;
                metal::EncoderBinding<std::array<NSUInteger, 4>> scissor;
                std::array<metal::EncoderBinding<BufferSlice>, kUniformSlots> constants;
                std::array<metal::EncoderBinding<id<MTLTexture>>, kTextureSlots> textures;
                std::array<metal::EncoderBinding<id<MTLSamplerState>>, kTextureSlots> samplers;
            } encoder;
            bool suppress = false, stats = false;
            BindingCount pipeline, vertex, constants, textures, samplers, scissor;
            uint64_t cpuNs = 0;
            std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();

            template <typename T>
            bool needsBind(metal::EncoderBinding<T> &binding, const T &value, BindingCount &count, unsigned calls = 1)
            {
                const bool same = !binding.replace(value);
                const bool skip = same && suppress;
                if (stats)
                {
                    count.requested += calls;
                    count.identical += same ? calls : 0;
                    count.skipped += skip ? calls : 0;
                }
                return !skip;
            }

            struct CpuTimer
            {
                static uint64_t now() { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }
                BindingTrace *trace;
                uint64_t start = trace ? now() : 0;
                ~CpuTimer()
                {
                    if (trace)
                        trace->cpuNs += now() - start;
                }
            };

            void report()
            {
                const auto now = std::chrono::steady_clock::now();
                if (now - last < std::chrono::seconds(5))
                    return;
                const auto n = [](uint64_t value) { return static_cast<unsigned long long>(value); };
                std::fprintf(stderr, "[metal-bindings] pipeline=%llu/%llu vertex=%llu/%llu constants=%llu/%llu "
                                     "textures=%llu/%llu samplers=%llu/%llu scissor=%llu/%llu "
                                     "skipped=%llu cpu_ns=%llu (identical/requested)\n",
                             n(pipeline.identical), n(pipeline.requested), n(vertex.identical), n(vertex.requested),
                             n(constants.identical), n(constants.requested), n(textures.identical), n(textures.requested),
                             n(samplers.identical), n(samplers.requested), n(scissor.identical), n(scissor.requested),
                             n(pipeline.skipped + vertex.skipped + constants.skipped + textures.skipped + samplers.skipped + scissor.skipped),
                             n(cpuNs));
                pipeline = vertex = constants = textures = samplers = scissor = {};
                cpuNs = 0;
                last = now;
            }
        };

        class MetalDevice final : public Device
        {
        public:
            MetalDevice() = default;

            bool init(const DeviceDesc &desc, std::string &error)
            {
                id<MTLDevice> device = nil;
                NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
                for (id<MTLDevice> d in all)
                    if (desc.gpu && gpuIdOf(d) == desc.gpu)
                        device = d;
                if (!device)
                    device = MTLCreateSystemDefaultDevice();
                if (!device)
                {
                    error = "no Metal device";
                    return false;
                }
                m_device = device;
                m_adapterName = [[device name] UTF8String];
                m_queue = [device newCommandQueueWithMaxCommandBufferCount:64];
                m_frameSemaphore = dispatch_semaphore_create(kFrames);
                if (!m_queue || !m_frameSemaphore)
                {
                    error = "could not create the Metal command queue or frame semaphore";
                    return false;
                }
                if (const char *fault = std::getenv("PS2X_METAL_TEST_ALLOC_FAIL"))
                {
                    m_failRingAllocation = std::strcmp(fault, "ring") == 0;
                    m_failReadbackAllocation = std::strcmp(fault, "readback") == 0;
                }
                m_debug = desc.debug;
                m_stats = std::getenv("PS2X_RHI_STATS") != nullptr;
                const char *trace = std::getenv("PS2X_METAL_TRACE");
                if (trace && *trace == '1')
                {
                    m_completions = std::make_shared<TraceCompletions>();
                    metalTrace::enabled = true;
                }
                if (const char *summary = std::getenv("PS2X_METAL_SUMMARY"); summary && *summary == '1')
                    metalTrace::summaryEnabled = true;
                if (const char *thermal = std::getenv("PS2X_METAL_THERMAL"); thermal && *thermal == '1' && !desc.offscreen)
                {
                    auto changed = std::make_shared<std::atomic<bool>>(true);
                    m_thermalChanged = changed;
                    NSProcessInfo *process = [NSProcessInfo processInfo];
                    m_thermalState = process.thermalState; // Foundation requires a read before registering.
                    m_thermalObserver = [[NSNotificationCenter defaultCenter]
                        addObserverForName:NSProcessInfoThermalStateDidChangeNotification object:process queue:nil
                        usingBlock:^(NSNotification *) { changed->store(true, std::memory_order_release); }];
                    metalTrace::thermalEnabled = true;
                    updateThermal();
                }
                const char *bindings = std::getenv("PS2X_METAL_BIND_STATS");
                const char *suppress = std::getenv("PS2X_METAL_BIND_DEDUPE");
                const char *direct = std::getenv("PS2X_METAL_DIRECT_STREAM");
                m_directStream = direct && *direct == '1';
                if ((bindings && *bindings == '1') || (suppress && *suppress == '1'))
                {
                    m_bindings = std::make_unique<BindingTrace>();
                    m_bindings->stats = bindings && *bindings == '1';
                    m_bindings->suppress = suppress && *suppress == '1';
                }
                const char *eager = std::getenv("PS2X_METAL_EAGER_CLEAR");
                m_eagerClear = eager && *eager == '1';
                const char *resolveClear = std::getenv("PS2X_METAL_RESOLVE_INIT");
                m_resolveInit = !m_eagerClear && resolveClear && *resolveClear == '1';
                m_width = std::max(1u, desc.width);
                m_height = std::max(1u, desc.height);
                logGpus(all, device);

                if (desc.metalLayer && !desc.offscreen)
                {
                    if (m_completions)
                        m_presentations = std::make_shared<TracePresentations>();
                    m_layer = (__bridge CAMetalLayer *)desc.metalLayer;
                    m_layer.device = device;
                    m_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
                    m_layer.framebufferOnly = YES;
                    m_layer.maximumDrawableCount = 3;
                    m_layer.displaySyncEnabled = YES;
                    m_layer.drawableSize = CGSizeMake(m_width, m_height);
                    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                    m_layer.colorspace = srgb; // the values as they are, shown as sRGB: as D3D11's and Vulkan's UNORM swapchains
                    CGColorSpaceRelease(srgb);
                }
                else
                    makeOffscreenBack();

                // what an unbound slot reads (D3D's null views read zeros)
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                              width:1
                                                                                             height:1
                                                                                          mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                td.usage = MTLTextureUsageShaderRead;
                m_dummyTexture = [device newTextureWithDescriptor:td];
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                m_defaultSampler = [device newSamplerStateWithDescriptor:sd];
                m_zeroBuffer = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
                void *zeros = [m_zeroBuffer contents];
                if (!m_dummyTexture || !m_defaultSampler || !zeros || (!m_layer && !m_offscreenBack))
                {
                    error = "could not allocate Metal initialization resources";
                    return false;
                }
                const uint32_t black = 0;
                [m_dummyTexture replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&black bytesPerRow:4];
                std::memset(zeros, 0, 4096);
                return true;
            }

            ~MetalDevice() override
            {
                if (m_thermalObserver)
                {
                    [[NSNotificationCenter defaultCenter] removeObserver:m_thermalObserver];
                    metalThermal::level.store(metalThermal::Level::Nominal, std::memory_order_relaxed);
                    metalTrace::thermalEnabled = false;
                }
                endEncoders();
                if (m_frameOpen)
                {
                    commitCommandBuffer("shutdown", m_frameSemaphore);
                    [m_cmd waitUntilCompleted];
                    if (m_completions)
                        reportTrace("shutdown");
                    m_cmd = nil;
                }
                // let the frames in flight finish
                if (m_frameSemaphore)
                {
                    for (uint32_t i = 0; i < kFrames; ++i)
                        dispatch_semaphore_wait(m_frameSemaphore, DISPATCH_TIME_FOREVER);
                    for (uint32_t i = 0; i < kFrames; ++i)
                        dispatch_semaphore_signal(m_frameSemaphore);
                }
                if (m_completions)
                {
                    m_completions->drain();
                    metalTrace::enabled = false;
                }
                if (m_presentations)
                    m_presentations->drain();
                metalTrace::summaryEnabled = false;
            }

            Backend backend() const override { return Backend::Metal; }
            const std::string &adapterName() const override { return m_adapterName; }
            const char *failure() const override { return m_failure; }

            static int gpuIdOf(id<MTLDevice> d)
            {
                const uint64_t r = [d registryID];
                return gpuId(0x106Bu, static_cast<uint32_t>(r ^ (r >> 32)), 0);
            }

            void logGpus(NSArray<id<MTLDevice>> *all, id<MTLDevice> used)
            {
                std::string line = "[rhi] graphics cards, fastest first:";
                for (id<MTLDevice> d in all)
                    line += std::string(" ") + [[d name] UTF8String] + ([d hasUnifiedMemory] ? " (integrated)" : "") + " [" +
                            std::to_string(gpuIdOf(d)) + "]";
                line += std::string("; using ") + [[used name] UTF8String];
                std::fprintf(stderr, "%s\n", line.c_str());
            }

            // ---- resources ----------------------------------------------------------------------------------------
            std::unique_ptr<Texture> createTexture(const TextureDesc &desc, const void *data, uint32_t rowPitch) override
            {
                return createTextureImpl(desc, data, rowPitch, false);
            }

            std::unique_ptr<Texture> createTextureImpl(const TextureDesc &desc, const void *data, uint32_t rowPitch, bool resolveInit)
            {
                auto t = std::make_unique<MtlTexture>(this, desc);
                const uint32_t w = std::max(1u, desc.width), h = std::max(1u, desc.height);
                const bool msaa = desc.samples > 1u;
                const bool target = (desc.usage & (UsageRenderTarget | UsageDepth)) != 0u;
                const bool mips = desc.mipLevels != 1u && !msaa;
                uint32_t levels = 1u;
                if (mips)
                    levels = desc.mipLevels ? desc.mipLevels : 1u + static_cast<uint32_t>(std::floor(std::log2(std::max(w, h))));
                MTLTextureDescriptor *td = [MTLTextureDescriptor new];
                td.textureType = msaa ? MTLTextureType2DMultisample : MTLTextureType2D;
                td.pixelFormat = pixelFormat(desc.format);
                td.width = w;
                td.height = h;
                td.mipmapLevelCount = levels;
                td.sampleCount = msaa ? sampleCount(desc.samples) : 1u;
                td.usage = MTLTextureUsageShaderRead;
                if (target || mips)
                    td.usage |= MTLTextureUsageRenderTarget;
                td.storageMode = (target || msaa) ? MTLStorageModePrivate : MTLStorageModeShared;
                t->texture = [m_device newTextureWithDescriptor:td];
                if (!t->texture)
                {
                    std::fprintf(stderr, "[rhi] metal: texture %ux%u failed\n", w, h);
                    return nullptr;
                }
                if (desc.name)
                    t->texture.label = nsString(desc.name);
                const uint32_t bpp = bytesPerPixel(desc.format);
                if (data && !target)
                    [t->texture replaceRegion:MTLRegionMake2D(0, 0, w, h)
                                  mipmapLevel:0
                                    withBytes:data
                                  bytesPerRow:rowPitch ? rowPitch : w * bpp];
                // makeTarget immediately clears the whole attachment with a load action.
                // Avoid a separate encoder, store and possible suspension for that same clear.
                if (target && !resolveInit)
                {
                    if (m_eagerClear || data || mips || !(desc.usage & UsageClearOnFirstPass))
                        clearNew(*t);
                    else if (m_stats)
                        ++m_elidedClears;
                }
                if (target && data)
                    updateTexture(*t, 0, 0, w, h, data, rowPitch);
                if (mips && data)
                    generateMips(*t);
                return t;
            }

            uint32_t sampleCount(uint32_t wanted)
            {
                uint32_t n = wanted;
                while (n > 1u && ![m_device supportsTextureSampleCount:n])
                    n >>= 1u;
                if (n != wanted && !m_msaaClampReported)
                {
                    m_msaaClampReported = true;
                    std::fprintf(stderr, "[rhi] metal: %ux MSAA is not supported here: %ux\n", wanted, n);
                }
                return std::max(1u, n);
            }

            void updateTexture(Texture &texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, const void *data,
                               uint32_t rowPitch) override
            {
                auto &t = static_cast<MtlTexture &>(texture);
                if (!width || !height)
                    return;
                const uint32_t bpp = bytesPerPixel(t.desc().format);
                const uint32_t pitch = rowPitch ? rowPitch : width * bpp;
                const size_t row = static_cast<size_t>(width) * bpp;
                id<MTLBuffer> buf;
                size_t offset;
                uint8_t *dst = ringAlloc(row * height, buf, offset);
                if (!dst)
                    return;
                id<MTLBlitCommandEncoder> blit = blitEncoder(true);
                if (!blit)
                    return;
                for (uint32_t r = 0; r < height; ++r)
                    std::memcpy(dst + r * row, static_cast<const uint8_t *>(data) + static_cast<size_t>(r) * pitch, row);
                [blit copyFromBuffer:buf
                           sourceOffset:offset
                      sourceBytesPerRow:row
                    sourceBytesPerImage:row * height
                             sourceSize:MTLSizeMake(width, height, 1)
                              toTexture:t.texture
                       destinationSlice:0
                       destinationLevel:0
                      destinationOrigin:MTLOriginMake(x, y, 0)];
                m_uploadBytes += row * height;
            }

            bool readTexture(Texture &texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, void *out,
                             uint32_t rowPitch) override
            {
                auto &t = static_cast<MtlTexture &>(texture);
                if (m_failure || !width || !height || t.desc().samples > 1u)
                    return false;
                if (m_completions)
                    ++m_trace.readbacks;
                const uint32_t bpp = bytesPerPixel(t.desc().format);
                const size_t row = static_cast<size_t>(width) * bpp;
                // The CPU still reads this buffer after flushAndWait releases the command buffer.
                __attribute__((objc_precise_lifetime)) id<MTLBuffer> staging = nil;
                if (!m_failReadbackAllocation)
                    staging = [m_device newBufferWithLength:row * height options:MTLResourceStorageModeShared];
                m_failReadbackAllocation = false;
                const uint8_t *src = static_cast<const uint8_t *>([staging contents]);
                if (!src)
                {
                    if (!m_readbackFailureReported)
                        std::fprintf(stderr, "[rhi] metal: could not allocate readback staging buffer\n");
                    m_readbackFailureReported = true;
                    return false;
                }
                id<MTLBlitCommandEncoder> blit = blitEncoder();
                if (!blit)
                    return false;
                [blit copyFromTexture:t.texture
                                 sourceSlice:0
                                 sourceLevel:0
                                sourceOrigin:MTLOriginMake(x, y, 0)
                                  sourceSize:MTLSizeMake(width, height, 1)
                                    toBuffer:staging
                           destinationOffset:0
                      destinationBytesPerRow:row
                    destinationBytesPerImage:row * height];
                if (!flushAndWait())
                    return false;
                const uint32_t pitch = rowPitch ? rowPitch : static_cast<uint32_t>(row);
                for (uint32_t r = 0; r < height; ++r)
                    std::memcpy(static_cast<uint8_t *>(out) + static_cast<size_t>(r) * pitch, src + r * row, row);
                return true;
            }

            void copyTexture(Texture &dst, uint32_t dstX, uint32_t dstY, Texture &src, uint32_t srcX, uint32_t srcY, uint32_t width,
                             uint32_t height) override
            {
                encodeCopy(dst, dstX, dstY, src, srcX, srcY, width, height);
            }

            bool encodeCopy(Texture &dst, uint32_t dstX, uint32_t dstY, Texture &src, uint32_t srcX, uint32_t srcY,
                            uint32_t width, uint32_t height)
            {
                if (!width || !height)
                    return false;
                id<MTLBlitCommandEncoder> blit = blitEncoder();
                if (!blit)
                    return false;
                [blit copyFromTexture:static_cast<MtlTexture &>(src).texture
                          sourceSlice:0
                          sourceLevel:0
                         sourceOrigin:MTLOriginMake(srcX, srcY, 0)
                           sourceSize:MTLSizeMake(width, height, 1)
                            toTexture:static_cast<MtlTexture &>(dst).texture
                     destinationSlice:0
                     destinationLevel:0
                    destinationOrigin:MTLOriginMake(dstX, dstY, 0)];
                return true;
            }

            void resolveTexture(Texture &dst, Texture &src) override { encodeResolve(dst, src); }

            std::unique_ptr<Texture> tryCreateResolvedTexture(const TextureDesc &desc, Texture &src) override
            {
                if (!m_resolveInit || desc.format != Format::RGBA8 || desc.samples != 1 || desc.mipLevels != 1 ||
                    desc.usage != (UsageSampled | UsageRenderTarget))
                    return nullptr;
                id<MTLTexture> source = static_cast<MtlTexture &>(src).texture;
                if (src.desc().samples <= 1 || src.desc().width != desc.width || src.desc().height != desc.height ||
                    source.width != desc.width || source.height != desc.height || source.pixelFormat != MTLPixelFormatRGBA8Unorm ||
                    source.mipmapLevelCount != 1 || source.arrayLength != 1 ||
                    source.textureType != (source.sampleCount > 1 ? MTLTextureType2DMultisample : MTLTextureType2D))
                    return nullptr;
                auto dst = createTextureImpl(desc, nullptr, 0, true);
                if (!dst || !encodeResolve(*dst, src))
                    return nullptr;
                if (m_stats)
                    ++m_resolveClearsAvoided;
                if (m_completions)
                    ++m_trace.resolveClearsAvoided;
                return dst;
            }

            bool encodeResolve(Texture &dst, Texture &src)
            {
                auto &s = static_cast<MtlTexture &>(src);
                auto &d = static_cast<MtlTexture &>(dst);
                const unsigned samples = s.desc().samples > 1u ? [s.texture sampleCount] : 1u;
                if (m_completions)
                    m_trace.sampleMask |= samples;
                if (s.desc().samples <= 1u || samples <= 1u)
                {
                    if (m_completions)
                        ++m_trace.resolveCopies;
                    return encodeCopy(dst, 0, 0, src, 0, 0, s.desc().width, s.desc().height);
                }
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                if (s.desc().format == Format::D32F)
                {
                    rp.depthAttachment.texture = s.texture;
                    rp.depthAttachment.resolveTexture = d.texture;
                    rp.depthAttachment.loadAction = MTLLoadActionLoad;
                    rp.depthAttachment.storeAction = MTLStoreActionStoreAndMultisampleResolve;
                }
                else
                {
                    rp.colorAttachments[0].texture = s.texture;
                    rp.colorAttachments[0].resolveTexture = d.texture;
                    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
                }
                if (!ensureCommandBuffer())
                    return false;
                if (m_completions)
                {
                    ++m_trace.resolves;
                    m_trace.suspensions += m_enc != nil;
                }
                endEncoders();
                id<MTLRenderCommandEncoder> enc = [m_cmd renderCommandEncoderWithDescriptor:rp];
                [enc endEncoding];
                ++m_suspendsThisFrame;
                return enc != nil;
            }

            void generateMips(Texture &texture) override
            {
                auto &t = static_cast<MtlTexture &>(texture);
                if ([t.texture mipmapLevelCount] > 1u)
                    [blitEncoder() generateMipmapsForTexture:t.texture];
            }

            bool freeThreadedCreation() const override { return true; } // MTLDevice is thread-safe; a new texture is no one's yet

            std::unique_ptr<Texture> createTextureLevels(const TextureDesc &desc, const void *const *levels, uint32_t levelCount) override
            {
                TextureDesc sized = desc;
                sized.width = std::max(1u, desc.width);
                sized.height = std::max(1u, desc.height);
                sized.mipLevels = std::min(std::max(1u, levelCount), 16u);
                auto t = std::make_unique<MtlTexture>(this, sized);
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                              width:sized.width
                                                                                             height:sized.height
                                                                                          mipmapped:NO];
                td.mipmapLevelCount = sized.mipLevels;
                td.usage = MTLTextureUsageShaderRead;
                td.storageMode = MTLStorageModeShared;
                t->texture = [m_device newTextureWithDescriptor:td];
                if (!t->texture)
                    return nullptr;
                if (desc.name)
                    t->texture.label = nsString(desc.name);
                for (uint32_t i = 0; i < sized.mipLevels; ++i)
                {
                    const uint32_t w = std::max(1u, sized.width >> i), h = std::max(1u, sized.height >> i);
                    [t->texture replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:i withBytes:levels[i] bytesPerRow:w * 4u];
                }
                return t;
            }

            std::unique_ptr<Buffer> createBuffer(const BufferDesc &desc, const void *data) override
            {
                auto b = std::make_unique<MtlBuffer>(this, desc);
                const size_t size = std::max<size_t>(desc.size, 16u);
                if (desc.dynamic)
                {
                    b->frameStream = m_directStream && desc.frameStream && desc.usage == BufferUsage::Vertex && !data;
                    if (b->frameStream)
                        return b;
                    b->shadow.assign(size, 0);
                    if (data)
                        std::memcpy(b->shadow.data(), data, desc.size);
                    return b;
                }
                const size_t storageSize = (size + 3u) & ~size_t(3); // static blits must be four-byte aligned
                b->buffer = [m_device newBufferWithLength:storageSize options:MTLResourceStorageModeShared];
                auto *dst = static_cast<uint8_t *>([b->buffer contents]);
                if (!dst)
                    return nullptr;
                const size_t initialBytes = data ? desc.size : 0;
                if (initialBytes)
                    std::memcpy(dst, data, initialBytes);
                std::memset(dst + initialBytes, 0, storageSize - initialBytes);
                if (desc.name)
                    b->buffer.label = nsString(desc.name);
                return b;
            }

            void updateBuffer(Buffer &buffer, const void *data, size_t size) override
            {
                if (m_failure)
                    return;
                auto &b = static_cast<MtlBuffer &>(buffer);
                size = std::min(size, b.desc().size);
                if (b.desc().dynamic)
                {
                    if (b.frameStream)
                    {
                        if (!placeBuffer(b, data, size, std::max<size_t>(size, 4u)))
                            return;
                        if (m_stats)
                            m_directStreamBytes += size;
                    }
                    else
                    {
                        std::memcpy(b.shadow.data(), data, size);
                        if (!placeShadow(b, size))
                            return;
                    }
                    m_uploadBytes += size;
                    markBufferRebind(&b);
                    return;
                }
                // a static buffer: in command order (D3D's UpdateSubresource)
                id<MTLBuffer> src;
                size_t offset;
                const size_t alignedSize = (size + 3u) & ~size_t(3);
                uint8_t *dst = ringAlloc(alignedSize, src, offset);
                if (!dst)
                    return;
                id<MTLBlitCommandEncoder> blit = blitEncoder(true);
                if (!blit)
                    return;
                std::memcpy(dst, data, size);
                std::memset(dst + size, 0, alignedSize - size);
                [blit copyFromBuffer:src sourceOffset:offset toBuffer:b.buffer destinationOffset:0 size:alignedSize];
                m_uploadBytes += size;
            }

            std::unique_ptr<Sampler> createSampler(const SamplerDesc &desc) override
            {
                auto s = std::make_unique<MtlSampler>();
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                const bool linear = desc.filter == Filter::Linear;
                sd.minFilter = sd.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                sd.mipFilter = linear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
                if (linear && desc.anisotropy > 1u)
                    sd.maxAnisotropy = std::min(desc.anisotropy, 16u);
                sd.sAddressMode = desc.wrapU == Wrap::Repeat ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
                sd.tAddressMode = desc.wrapV == Wrap::Repeat ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
                sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
                s->state = [m_device newSamplerStateWithDescriptor:sd];
                return s->state ? std::move(s) : nullptr;
            }

            id<MTLFunction> function(const ShaderCode &code, const char *pipelineName)
            {
                if (!code.data || !code.size)
                    return nil;
                auto it = m_functions.find(code.data);
                if (it != m_functions.end())
                    return it->second;
                NSString *source = [[NSString alloc] initWithBytes:code.data
                                                            length:strnlen(static_cast<const char *>(code.data), code.size)
                                                          encoding:NSUTF8StringEncoding];
                MTLCompileOptions *options = [MTLCompileOptions new];
                // the PS2's numbers, not fast math's (it reassociates, flushes and ignores NaN / infinity)
                if (@available(macOS 15.0, *))
                    options.mathMode = MTLMathModeSafe;
                else
                {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                    options.fastMathEnabled = NO;
#pragma clang diagnostic pop
                }
                options.languageVersion = MTLLanguageVersion3_0;
                NSError *error = nil;
                const auto start = std::chrono::steady_clock::now();
                id<MTLLibrary> library;
                {
                    metalTrace::TimedStage timing(metalTrace::Stage::Library, m_completions ? &m_trace.libraryNs : nullptr);
                    library = [m_device newLibraryWithSource:source options:options error:&error];
                }
                m_libraryMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                if (m_completions)
                    ++m_trace.libraries;
                id<MTLFunction> fn = library ? [library newFunctionWithName:@"vcs_main"] : nil;
                if (!fn)
                    std::fprintf(stderr, "[rhi] metal: shader of pipeline '%s' rejected: %s\n", pipelineName ? pipelineName : "?",
                                 error ? [[error localizedDescription] UTF8String] : "no vcs_main");
                m_functions[code.data] = fn;
                return fn;
            }

            std::unique_ptr<Pipeline> createPipeline(const PipelineDesc &desc) override
            {
                auto p = std::make_unique<MtlPipeline>(this);
                p->desc = desc;
                p->vs = function(desc.vertex, desc.name);
                p->ps = function(desc.pixel, desc.name);
                if (!p->vs || !p->ps)
                    return nullptr;
                if (!desc.attributes.empty())
                {
                    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
                    for (size_t i = 0; i < desc.attributes.size(); ++i)
                    {
                        vd.attributes[i].format = vertexFormat(desc.attributes[i].format);
                        vd.attributes[i].offset = desc.attributes[i].offset;
                        vd.attributes[i].bufferIndex = kVertexBufferIndex;
                    }
                    vd.layouts[kVertexBufferIndex].stride = desc.stride;
                    vd.layouts[kVertexBufferIndex].stepFunction = MTLVertexStepFunctionPerVertex;
                    p->vertexDescriptor = vd;
                }
                p->primitive = primitive(desc.topology);
                if (std::getenv("VCS_METAL_EAGER_PIPELINES")) // the usual pass formats now, not at the first draw
                {
                    variant(*p, MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1);
                    variant(*p, MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1);
                }
                return p;
            }

            id<MTLRenderPipelineState> variant(MtlPipeline &p, MTLPixelFormat color, MTLPixelFormat depth, uint32_t samples)
            {
                const uint32_t key = (static_cast<uint32_t>(color) << 16) ^ (static_cast<uint32_t>(depth) << 4) ^ samples;
                auto it = p.variants.find(key);
                if (it != p.variants.end())
                    return it->second;
                metalTrace::TimedStage timing(metalTrace::Stage::Pipeline, m_completions ? &m_trace.pipelineNs : nullptr);
                MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
                rd.vertexFunction = p.vs;
                rd.fragmentFunction = p.ps;
                rd.vertexDescriptor = p.vertexDescriptor;
                rd.rasterSampleCount = samples;
                if (p.desc.name)
                    rd.label = nsString(p.desc.name);
                MTLRenderPipelineColorAttachmentDescriptor *ca = rd.colorAttachments[0];
                ca.pixelFormat = color;
                if (color != MTLPixelFormatInvalid)
                {
                    const BlendState &b = p.desc.blend;
                    ca.blendingEnabled = b.enable;
                    ca.sourceRGBBlendFactor = blendFactor(b.srcColor);
                    ca.destinationRGBBlendFactor = blendFactor(b.dstColor);
                    ca.rgbBlendOperation = blendOp(b.colorOp);
                    ca.sourceAlphaBlendFactor = blendFactor(b.srcAlpha);
                    ca.destinationAlphaBlendFactor = blendFactor(b.dstAlpha);
                    ca.alphaBlendOperation = blendOp(b.alphaOp);
                    ca.writeMask = writeMask(b.writeMask);
                }
                rd.depthAttachmentPixelFormat = depth;
                // points read the vertex shader's point size; any other class with one written is refused, so the
                // rest stay unspecified
                if (p.primitive == MTLPrimitiveTypePoint)
                    rd.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
                NSError *error = nil;
                const auto start = std::chrono::steady_clock::now();
                id<MTLRenderPipelineState> state = [m_device newRenderPipelineStateWithDescriptor:rd error:&error];
                m_pipelineMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                if (m_completions)
                {
                    ++m_trace.pipelineMisses;
                    m_trace.pipelineFailures += state == nil;
                }
                if (!state)
                    std::fprintf(stderr, "[rhi] metal: pipeline '%s' (colour %d, depth %d, x%u) failed: %s\n",
                                 p.desc.name ? p.desc.name : "?", static_cast<int>(color), static_cast<int>(depth), samples,
                                 error ? [[error localizedDescription] UTF8String] : "?");
                p.variants[key] = state;
                return state;
            }

            id<MTLDepthStencilState> depthState(const DepthState &d, bool haveDepth)
            {
                const bool test = haveDepth && (d.test || d.write);
                const bool write = haveDepth && d.write;
                const MTLCompareFunction func = test && d.test ? compare(d.func) : MTLCompareFunctionAlways;
                const uint32_t key = (test ? 1u : 0u) | (write ? 2u : 0u) | (static_cast<uint32_t>(func) << 2);
                auto it = m_depthStates.find(key);
                if (it != m_depthStates.end())
                    return it->second;
                MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
                dd.depthCompareFunction = func;
                dd.depthWriteEnabled = write;
                id<MTLDepthStencilState> s = [m_device newDepthStencilStateWithDescriptor:dd];
                m_depthStates[key] = s;
                return s;
            }

            // ---- drawing ------------------------------------------------------------------------------------------
            void beginPass(const PassDesc &pass) override
            {
                if (m_inPass)
                    endPass();
                if (!ensureCommandBuffer())
                    return;
                m_pass = pass;
                m_inPass = true;
                m_passStarted = false;
                m_passSkip = false;
                m_passColor = nil;
                m_passDepth = pass.depth ? static_cast<MtlTexture *>(pass.depth)->texture : nil;
                uint32_t w = m_width, h = m_height;
                if (!pass.depthOnly)
                {
                    if (pass.color)
                    {
                        m_passColor = static_cast<MtlTexture *>(pass.color)->texture;
                        w = pass.color->desc().width;
                        h = pass.color->desc().height;
                    }
                    else if (m_layer)
                    {
                        if (!m_drawable)
                        {
                            metalTrace::TimedStage timing(metalTrace::Stage::Drawable, m_completions ? &m_trace.drawableNs : nullptr);
                            m_drawable = [m_layer nextDrawable];
                        }
                        if (!m_drawable)
                            m_passSkip = true; // occluded or minimised: nothing to draw into this frame
                        else
                        {
                            m_passColor = m_drawable.texture;
                            w = static_cast<uint32_t>([m_passColor width]);
                            h = static_cast<uint32_t>([m_passColor height]);
                        }
                    }
                    else
                        m_passColor = m_offscreenBack;
                }
                else if (pass.depth)
                {
                    w = pass.depth->desc().width;
                    h = pass.depth->desc().height;
                }
                m_passWidth = w;
                m_passHeight = h;
                m_passColorFormat = m_passColor ? [m_passColor pixelFormat] : MTLPixelFormatInvalid;
                m_passDepthFormat = m_passDepth ? [m_passDepth pixelFormat] : MTLPixelFormatInvalid;
                m_passSamples = m_passColor ? static_cast<uint32_t>([m_passColor sampleCount])
                                            : m_passDepth ? static_cast<uint32_t>([m_passDepth sampleCount]) : 1u;
                for (uint32_t i = 0; i < kTextureSlots; ++i)
                    m_textures[i] = {};
                m_texturesDirty = (1u << kTextureSlots) - 1u;
                setViewport(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h));
                setScissor(0, 0, static_cast<int>(w), static_cast<int>(h));
                ++m_passesThisFrame;
            }

            void endPass() override
            {
                if (!m_inPass)
                    return;
                if (!m_passStarted && !m_passSkip && (m_pass.clearColor || m_pass.clearDepth))
                    startRendering(); // a pass with clears and no draws
                endEncoders();
                m_inPass = false;
                m_passColor = nil;
                m_passDepth = nil;
            }

            void setViewport(float x, float y, float width, float height) override
            {
                m_viewport = {x, y, width, height, 0.0, 1.0};
                m_viewportDirty = true;
            }

            void setScissor(int x, int y, int width, int height) override
            {
                // Metal wants it inside the target: clamped (an empty one draws nothing)
                const int x0 = std::clamp(x, 0, static_cast<int>(m_passWidth));
                const int y0 = std::clamp(y, 0, static_cast<int>(m_passHeight));
                const int x1 = std::clamp(x + std::max(width, 0), 0, static_cast<int>(m_passWidth));
                const int y1 = std::clamp(y + std::max(height, 0), 0, static_cast<int>(m_passHeight));
                m_scissorEmpty = x1 <= x0 || y1 <= y0;
                m_scissor = {static_cast<NSUInteger>(x0), static_cast<NSUInteger>(y0), static_cast<NSUInteger>(std::max(x1 - x0, 1)),
                             static_cast<NSUInteger>(std::max(y1 - y0, 1))};
                m_scissorDirty = true;
            }

            void setBlendConstant(const float rgba[4]) override
            {
                std::memcpy(m_blendConstant, rgba, sizeof(m_blendConstant));
                m_blendDirty = true;
            }

            void setPipeline(Pipeline &pipeline) override
            {
                m_pipeline = &static_cast<MtlPipeline &>(pipeline);
                m_pipelineDirty = true;
            }

            void setVertexBuffer(Buffer &buffer, uint32_t offset) override
            {
                m_vertexBuffer = &static_cast<MtlBuffer &>(buffer);
                m_vertexOffset = offset;
                m_vertexDirty = true;
            }

            void setIndexBuffer(Buffer &buffer, bool uint32Indices) override
            {
                m_indexBuffer = &static_cast<MtlBuffer &>(buffer);
                m_index32 = uint32Indices;
            }

            void setTexture(uint32_t slot, Texture *texture, Sampler *sampler) override
            {
                if (slot >= kTextureSlots)
                    return;
                m_textures[slot].texture = texture ? static_cast<MtlTexture *>(texture)->texture : nil;
                m_textures[slot].sampler = sampler ? static_cast<MtlSampler *>(sampler)->state : nil;
                m_texturesDirty |= 1u << slot;
            }

            void setConstants(uint32_t slot, Buffer &buffer) override
            {
                if (slot >= kUniformSlots)
                    return;
                m_constants[slot] = &static_cast<MtlBuffer &>(buffer);
                m_constantsDirty |= 1u << slot;
            }

            void draw(uint32_t vertexCount, uint32_t firstVertex) override
            {
                if (!vertexCount || !prepareDraw())
                    return;
                [m_enc drawPrimitives:m_pipeline->primitive vertexStart:firstVertex vertexCount:vertexCount];
                ++m_drawsThisFrame;
            }

            void drawIndexed(uint32_t indexCount, uint32_t firstIndex, int32_t baseVertex) override
            {
                if (!indexCount || !m_indexBuffer || !prepareDraw())
                    return;
                const size_t indexSize = m_index32 ? 4u : 2u;
                id<MTLBuffer> buf;
                size_t offset;
                if (!resolveBuffer(*m_indexBuffer, buf, offset))
                    return;
                offset += static_cast<size_t>(firstIndex) * indexSize;
                if (offset & 3u) // Metal wants a 4-byte aligned index offset: those indices again, aligned
                {
                    const uint8_t *src = static_cast<const uint8_t *>([buf contents]) + offset;
                    id<MTLBuffer> aligned;
                    size_t at;
                    uint8_t *dst = ringAlloc(indexCount * indexSize, aligned, at);
                    if (!dst)
                        return;
                    std::memcpy(dst, src, indexCount * indexSize);
                    buf = aligned;
                    offset = at;
                }
                [m_enc drawIndexedPrimitives:m_pipeline->primitive
                                  indexCount:indexCount
                                   indexType:m_index32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                                 indexBuffer:buf
                           indexBufferOffset:offset
                               instanceCount:1
                                  baseVertex:baseVertex
                                baseInstance:0];
                ++m_drawsThisFrame;
            }

            void pushMarker(const char *) override {}
            void popMarker() override {}

            // ---- swapchain ----------------------------------------------------------------------------------------
            void backbufferSize(uint32_t &width, uint32_t &height) const override
            {
                id<MTLTexture> texture = m_drawable.texture;
                width = texture ? static_cast<uint32_t>(texture.width) : m_width;
                height = texture ? static_cast<uint32_t>(texture.height) : m_height;
            }

            void resize(uint32_t width, uint32_t height) override
            {
                if (!width || !height)
                    return;
                const bool changed = width != m_width || height != m_height;
                m_width = width;
                m_height = height;
                if (m_layer)
                {
                    // SDL can reset the layer to the new window size even if the requested cap is unchanged.
                    const CGSize size = CGSizeMake(width, height);
                    if (!CGSizeEqualToSize(size, m_layer.drawableSize))
                        m_layer.drawableSize = size;
                }
                else if (changed)
                    makeOffscreenBack();
            }

            void present(PresentMode mode) override
            {
                if (m_thermalChanged)
                    updateThermal();
                if (m_inPass)
                    endPass();
                if (!ensureCommandBuffer())
                    return; // the destructor retires an open frame without presenting it
                endEncoders();
                if (m_layer)
                {
                    const BOOL sync = mode == PresentMode::Vsync;
                    if (m_layer.displaySyncEnabled != sync || !m_syncReported)
                    {
                        m_layer.displaySyncEnabled = sync;
                        m_syncReported = true;
                        std::fprintf(stderr, "[rhi] metal: vertical sync %s\n", sync ? "on" : "off");
                    }
                    if (m_drawable)
                    {
                        if (m_presentations)
                            tracePresentation();
                        [m_cmd presentDrawable:m_drawable];
                    }
                }
                commitCommandBuffer("present", m_frameSemaphore);
                if (m_completions)
                    reportTrace(m_layer ? (m_drawable ? "drawable" : "no_drawable") : "offscreen");
                if (metalTrace::summaryEnabled)
                    reportSummary();
                m_cmd = nil;
                m_drawable = nil;
                m_frameOpen = false;
                m_pipelineDirty = true;
                reportStats();
                if (m_bindings && m_bindings->stats)
                    m_bindings->report();
            }

            // ---- Dear ImGui: drawn through the RHI (render/ui_renderer.cpp) ----------------------------------------
            bool uiInit() override { return false; }
            void uiNewFrame() override {}
            void uiRender(void *) override {}
            void uiShutdown() override {}

            // ---- freed objects unbind themselves -------------------------------------------------------------------
            void forget(MtlBuffer *b)
            {
                if (m_vertexBuffer == b)
                    m_vertexBuffer = nullptr;
                if (m_indexBuffer == b)
                    m_indexBuffer = nullptr;
                for (MtlBuffer *&c : m_constants)
                    if (c == b)
                        c = nullptr;
            }

            void forget(MtlPipeline *p)
            {
                if (m_pipeline == p)
                    m_pipeline = nullptr;
            }

        private:
            struct BoundTexture
            {
                id<MTLTexture> texture = nil;
                id<MTLSamplerState> sampler = nil;
            };

            void makeOffscreenBack()
            {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                              width:m_width
                                                                                             height:m_height
                                                                                          mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                td.storageMode = MTLStorageModePrivate;
                m_offscreenBack = [m_device newTextureWithDescriptor:td];
                m_offscreenBack.label = @"back buffer (offscreen)";
            }

            bool ensureCommandBuffer()
            {
                if (m_failure)
                    return false;
                if (m_cmd)
                    return true;
                if (!m_frameOpen)
                {
                    // at most kFrames frames in flight: the ring of the frame kFrames ago is free once it has passed
                    {
                        if (m_completions)
                            m_trace.semaphoreFrom = metalTrace::entered == metalTrace::Stage::Upload ? "upload" :
                                metalTrace::entered == metalTrace::Stage::Begin ? "begin" :
                                metalTrace::entered == metalTrace::Stage::Window ? "window" : "other";
                        metalTrace::TimedStage timing(metalTrace::Stage::Semaphore, m_completions ? &m_trace.semaphoreNs : nullptr);
                        dispatch_semaphore_wait(m_frameSemaphore, DISPATCH_TIME_FOREVER);
                    }
                    m_frameOpen = true;
                    m_frameIndex = (m_frameIndex + 1u) % kFrames;
                    ++m_frameSerial;
                    m_rings[m_frameIndex].reset();
                    m_vertexDirty = true;
                    m_constantsDirty = (1u << kUniformSlots) - 1u;
                }
                metalTrace::TimedStage timing(metalTrace::Stage::CommandBuffer, m_completions ? &m_trace.commandNs : nullptr);
                m_cmd = [m_queue commandBuffer];
                if (!m_cmd)
                {
                    if (m_completions)
                        ++m_trace.commandFailures;
                    m_failure = "could not acquire a Metal command buffer";
                }
                return m_cmd != nil;
            }

            void endRendering()
            {
                if (!m_enc)
                    return;
                [m_enc endEncoding];
                m_enc = nil;
                if (m_bindings)
                    m_bindings->encoder = {};
            }

            void endEncoders()
            {
                endRendering();
                if (m_blit)
                {
                    [m_blit endEncoding];
                    m_blit = nil;
                }
            }

            uint64_t traceSerial() const { return std::max(m_lastTraceSerial + 1, metalTrace::serial); }

            void tracePresentation()
            {
                auto events = m_presentations;
                events->drain();
                const size_t index = events->next++ % events->slots.size();
                auto &slot = events->slots[index];
                if (slot.serial)
                {
                    m_trace.presentation = "queue_full";
                    return;
                }
                slot.serial = traceSerial();
                m_trace.presentation = "requested";
                [m_drawable addPresentedHandler:^(id<MTLDrawable> drawable) {
                  auto &finished = events->slots[index];
                  const double time = drawable.presentedTime;
                  finished.time = std::isfinite(time) && time >= 0.0 ? time : -1.0;
                  finished.ready.store(true, std::memory_order_release);
                }];
            }

            void commitCommandBuffer(const char *kind, dispatch_semaphore_t releaseFrame)
            {
                if (m_completions)
                {
                    const unsigned ordinal = ++m_trace.buffers;
                    const uint64_t serial = traceSerial();
                    if (!m_cmd)
                        TraceCompletions::print(serial, ordinal, kind, "no_buffer", 0, 0);
                    else
                    {
                        auto completions = m_completions;
                        const size_t index = completions->next++ % completions->slots.size();
                        auto &slot = completions->slots[index];
                        if (!slot.kind)
                        {
                            slot.serial = serial;
                            slot.ordinal = ordinal;
                            slot.kind = kind;
                            [m_cmd addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
                              auto &finished = completions->slots[index];
                              const double start = buffer.GPUStartTime, end = buffer.GPUEndTime;
                              const bool success = buffer.status == MTLCommandBufferStatusCompleted;
                              const bool valid = success && std::isfinite(start) && std::isfinite(end) && start > 0 && end >= start;
                              finished.status = valid ? "ok" : (success ? "missing_time" : "failed");
                              finished.start = valid ? start : 0;
                              finished.end = valid ? end : 0;
                              finished.ready.store(true, std::memory_order_release);
                              if (releaseFrame)
                                  dispatch_semaphore_signal(releaseFrame);
                            }];
                            // The trace handler now owns this frame's signal, after publishing the result.
                            releaseFrame = nullptr;
                        }
                        else
                            ++m_trace.dropped;
                    }
                }
                if (releaseFrame)
                {
                    if (m_cmd)
                        [m_cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
                          dispatch_semaphore_signal(releaseFrame);
                        }];
                    else
                        dispatch_semaphore_signal(releaseFrame);
                }
                metalTrace::TimedStage timing(metalTrace::Stage::Commit, m_completions ? &m_trace.commitNs : nullptr);
                [m_cmd commit];
            }

            void reportTrace(const char *view)
            {
                const uint64_t serial = traceSerial();
                const bool inLoop = serial == metalTrace::serial;
                const auto ns = [](uint64_t value) { return static_cast<unsigned long long>(value); };
                std::fprintf(stderr,
                             "[metal-trace] frame id=%llu view=%s start_ns=%llu game_epoch_ns=%llu close_ns=%llu "
                             "buffers=%u dropped=%u command_failures=%u semaphore_ns=%llu command_ns=%llu drawable_ns=%llu "
                             "readback_ns=%llu commit_ns=%llu library_ns=%llu pipeline_ns=%llu libraries=%u pipeline_misses=%u "
                             "pipeline_failures=%u readbacks=%u resolves=%u resolve_copies=%u suspensions=%u sample_mask=%u "
                             "resolve_clears_avoided=%u semaphore_from=%s presentation=%s content=%llu metal_draws=%llu\n",
                             ns(serial), view, ns(inLoop ? metalTrace::startNs : 0), ns(inLoop ? metalTrace::gameEpochNs : 0),
                             ns(metalTrace::nowNs()), m_trace.buffers, m_trace.dropped, m_trace.commandFailures,
                             ns(m_trace.semaphoreNs), ns(m_trace.commandNs), ns(m_trace.drawableNs), ns(m_trace.readbackNs),
                             ns(m_trace.commitNs), ns(m_trace.libraryNs), ns(m_trace.pipelineNs), m_trace.libraries,
                             m_trace.pipelineMisses, m_trace.pipelineFailures, m_trace.readbacks, m_trace.resolves,
                             m_trace.resolveCopies, m_trace.suspensions, m_trace.sampleMask, m_trace.resolveClearsAvoided,
                             m_trace.semaphoreFrom, m_trace.presentation, ns(inLoop ? metalTrace::content : 0), ns(m_drawsThisFrame));
                m_lastTraceSerial = serial;
                m_trace = {};
                m_completions->drain();
            }

            void updateThermal()
            {
                if (m_thermalChanged->exchange(false, std::memory_order_acquire))
                    m_thermalState = [NSProcessInfo processInfo].thermalState;
                if (m_thermalState < NSProcessInfoThermalStateNominal || m_thermalState > NSProcessInfoThermalStateCritical)
                    return;
                const auto applied = m_thermalPolicy.update(static_cast<metalThermal::Level>(m_thermalState),
                                                            metalThermal::Policy::Clock::now());
                if (metalThermal::level.exchange(applied, std::memory_order_relaxed) != applied)
                    std::fprintf(stderr, "[metal-thermal] state=%s policy=%s now_ns=%llu game_epoch_ns=%llu\n", thermalName(m_thermalState),
                                 thermalName(static_cast<NSProcessInfoThermalState>(applied)),
                                 static_cast<unsigned long long>(metalTrace::nowNs()),
                                 static_cast<unsigned long long>(metalTrace::gameEpochNs));
            }

            void reportSummary()
            {
                const uint64_t now = metalTrace::nowNs();
                if (m_summaryLastNs && now - m_summaryLastNs < 5'000'000'000ull)
                    return;
                m_summaryLastNs = now;

                NSProcessInfo *process = [NSProcessInfo processInfo];
                timespec cpu{};
                const long long cpuNs = clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu) == 0
                                            ? cpu.tv_sec * 1'000'000'000ll + cpu.tv_nsec : -1;
                id<MTLTexture> surface = m_layer ? m_drawable.texture : m_offscreenBack;
                const auto number = [](uint64_t value) { return static_cast<unsigned long long>(value); };
                std::fprintf(stderr, "[metal-summary] sample now_ns=%llu game_epoch_ns=%llu thermal=%s cpu_ns=%lld "
                                     "allocated_bytes=%llu recommended_bytes=%llu view=%s surface=%llux%llu "
                                     "vsync=%d sample_mask=%u low_power=%d policy=%s\n",
                             number(now), number(metalTrace::gameEpochNs), thermalName(process.thermalState), cpuNs,
                             number(m_device.currentAllocatedSize), number(m_device.recommendedMaxWorkingSetSize),
                             m_layer ? (surface ? "drawable" : "no_drawable") : "offscreen",
                             number(surface.width), number(surface.height),
                             m_layer ? int(m_layer.displaySyncEnabled) : -1, m_summarySampleMask, int(process.lowPowerModeEnabled),
                             m_thermalChanged ? thermalName(static_cast<NSProcessInfoThermalState>(m_thermalPolicy.applied)) : "off");
                m_summarySampleMask = 0;
            }

            id<MTLBlitCommandEncoder> blitEncoder(bool requiredUpload = false)
            {
                if (!ensureCommandBuffer())
                    return nil;
                if (m_enc)
                {
                    endRendering();
                    ++m_suspendsThisFrame;
                    if (m_completions)
                        ++m_trace.suspensions;
                }
                if (!m_blit)
                {
                    m_blit = [m_cmd blitCommandEncoder];
                    if (!m_blit && requiredUpload)
                        m_failure = "could not create a Metal upload blit encoder";
                }
                return m_blit;
            }

            // everything encoded so far, run to the end (readbacks); the frame goes on in a new command buffer
            bool flushAndWait()
            {
                if (!m_cmd)
                    return false;
                endEncoders();
                commitCommandBuffer("split", nullptr);
                {
                    metalTrace::TimedStage timing(metalTrace::Stage::Readback, m_completions ? &m_trace.readbackNs : nullptr);
                    [m_cmd waitUntilCompleted];
                }
                if (m_completions)
                    m_completions->drain();
                const bool completed = m_cmd.status == MTLCommandBufferStatusCompleted;
                m_cmd = nil;
                return completed;
            }

            void clearNew(MtlTexture &t)
            {
                if (!ensureCommandBuffer())
                    return;
                if (m_completions)
                {
                    m_trace.sampleMask |= [t.texture sampleCount];
                    m_trace.suspensions += m_enc != nil;
                }
                endEncoders();
                if (m_inPass && m_passStarted)
                    ++m_suspendsThisFrame;
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                if (t.desc().format == Format::D32F)
                {
                    rp.depthAttachment.texture = t.texture;
                    rp.depthAttachment.loadAction = MTLLoadActionClear;
                    rp.depthAttachment.clearDepth = 0.0;
                    rp.depthAttachment.storeAction = MTLStoreActionStore;
                }
                else
                {
                    rp.colorAttachments[0].texture = t.texture;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                }
                id<MTLRenderCommandEncoder> enc = [m_cmd renderCommandEncoderWithDescriptor:rp];
                if (!enc)
                    m_failure = "could not create a Metal clear encoder";
                [enc endEncoding];
            }

            bool startRendering()
            {
                if (m_failure)
                    return false;
                if (m_enc)
                    return true;
                if (!m_inPass || m_passSkip || (!m_passColor && !m_passDepth))
                    return false;
                if (!ensureCommandBuffer())
                    return false;
                if (m_blit)
                {
                    [m_blit endEncoding];
                    m_blit = nil;
                }
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                const bool first = !m_passStarted;
                if (m_passColor)
                {
                    rp.colorAttachments[0].texture = m_passColor;
                    rp.colorAttachments[0].loadAction = first && m_pass.clearColor ? MTLLoadActionClear : MTLLoadActionLoad;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(m_pass.clearRgba[0], m_pass.clearRgba[1], m_pass.clearRgba[2],
                                                                          m_pass.clearRgba[3]);
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                }
                if (m_passDepth)
                {
                    rp.depthAttachment.texture = m_passDepth;
                    rp.depthAttachment.loadAction = first && m_pass.clearDepth ? MTLLoadActionClear : MTLLoadActionLoad;
                    rp.depthAttachment.clearDepth = m_pass.clearDepthValue;
                    rp.depthAttachment.storeAction = MTLStoreActionStore;
                }
                m_enc = [m_cmd renderCommandEncoderWithDescriptor:rp];
                if (!m_enc)
                {
                    m_failure = "could not create a Metal render encoder";
                    return false;
                }
                if (m_completions)
                    m_trace.sampleMask |= m_passSamples;
                if (metalTrace::summaryEnabled)
                    m_summarySampleMask |= m_passSamples;
                if (m_pass.name)
                    m_enc.label = nsString(m_pass.name);
                m_passStarted = true;
                // a new encoder has no state
                m_pipelineDirty = m_viewportDirty = m_scissorDirty = m_blendDirty = m_vertexDirty = true;
                m_constantsDirty = (1u << kUniformSlots) - 1u;
                m_texturesDirty = (1u << kTextureSlots) - 1u;
                return true;
            }

            bool prepareDraw()
            {
                if (!m_pipeline || m_scissorEmpty || !startRendering())
                    return false;
                auto *b = m_bindings.get();
                const BindingTrace::CpuTimer timer{b && b->stats ? b : nullptr};
                if (m_pipelineDirty)
                {
                    id<MTLRenderPipelineState> state = variant(*m_pipeline, m_passColorFormat, m_passDepthFormat, m_passSamples);
                    if (!state)
                        return false;
                    id<MTLDepthStencilState> depth = depthState(m_pipeline->desc.depth, m_passDepth != nil);
                    const MTLDepthClipMode clip = m_pipeline->desc.depthClip ? MTLDepthClipModeClip : MTLDepthClipModeClamp;
                    if (!b || b->needsBind(b->encoder.pipeline, state, b->pipeline))
                        [m_enc setRenderPipelineState:state];
                    if (!b || b->needsBind(b->encoder.depth, depth, b->pipeline))
                        [m_enc setDepthStencilState:depth];
                    if (!b || b->needsBind(b->encoder.clip, clip, b->pipeline))
                        [m_enc setDepthClipMode:clip];
                    if (!b || b->needsBind(b->encoder.cull, MTLCullModeNone, b->pipeline))
                        [m_enc setCullMode:MTLCullModeNone];
                    m_pipelineDirty = false;
                }
                if (m_viewportDirty)
                {
                    [m_enc setViewport:m_viewport];
                    m_viewportDirty = false;
                }
                if (m_scissorDirty)
                {
                    if (!b || b->needsBind(b->encoder.scissor, {m_scissor.x, m_scissor.y, m_scissor.width, m_scissor.height}, b->scissor))
                        [m_enc setScissorRect:m_scissor];
                    m_scissorDirty = false;
                }
                if (m_blendDirty)
                {
                    [m_enc setBlendColorRed:m_blendConstant[0] green:m_blendConstant[1] blue:m_blendConstant[2] alpha:m_blendConstant[3]];
                    m_blendDirty = false;
                }
                if (m_vertexDirty)
                {
                    if (m_vertexBuffer)
                    {
                        id<MTLBuffer> buf;
                        size_t offset;
                        if (!resolveBuffer(*m_vertexBuffer, buf, offset))
                            return false;
                        offset += m_vertexOffset;
                        if (!b || b->needsBind(b->encoder.vertex, {buf, offset}, b->vertex))
                            [m_enc setVertexBuffer:buf offset:offset atIndex:kVertexBufferIndex];
                    }
                    m_vertexDirty = false;
                }
                for (uint32_t slot = 0; m_constantsDirty && slot < kUniformSlots; ++slot)
                {
                    if (!(m_constantsDirty & (1u << slot)))
                        continue;
                    id<MTLBuffer> buf = m_zeroBuffer;
                    size_t offset = 0;
                    if (m_constants[slot] && !resolveBuffer(*m_constants[slot], buf, offset))
                        return false;
                    if (!b || b->needsBind(b->encoder.constants[slot], {buf, offset}, b->constants, 2))
                    {
                        [m_enc setVertexBuffer:buf offset:offset atIndex:slot];
                        [m_enc setFragmentBuffer:buf offset:offset atIndex:slot];
                    }
                }
                m_constantsDirty = 0;
                for (uint32_t slot = 0; m_texturesDirty && slot < kTextureSlots; ++slot)
                {
                    if (!(m_texturesDirty & (1u << slot)))
                        continue;
                    id<MTLTexture> t = m_textures[slot].texture;
                    if (!t || t == m_passColor || t == m_passDepth) // D3D unbinds a texture that is the target: zeros
                        t = m_dummyTexture;
                    id<MTLSamplerState> sampler = m_textures[slot].sampler ? m_textures[slot].sampler : m_defaultSampler;
                    if (!b || b->needsBind(b->encoder.textures[slot], t, b->textures))
                        [m_enc setFragmentTexture:t atIndex:slot];
                    if (!b || b->needsBind(b->encoder.samplers[slot], sampler, b->samplers))
                        [m_enc setFragmentSamplerState:sampler atIndex:slot];
                }
                m_texturesDirty = 0;
                return true;
            }

            uint8_t *ringAlloc(size_t size, __strong id<MTLBuffer> &buffer, size_t &offset)
            {
                if (!ensureCommandBuffer())
                    return nullptr;
                Ring &ring = m_rings[m_frameIndex];
                size = std::max<size_t>(size, 4u);
                while (ring.current < ring.chunks.size())
                {
                    Ring::Chunk &c = ring.chunks[ring.current];
                    const size_t at = (c.used + kRingAlign - 1u) & ~(kRingAlign - 1u);
                    const size_t length = [c.buffer length];
                    if (at <= length && size <= length - at)
                    {
                        if (m_stats)
                            ring.usedBytes += at + size - c.used;
                        c.used = at + size;
                        buffer = c.buffer;
                        offset = at;
                        return static_cast<uint8_t *>([c.buffer contents]) + at;
                    }
                    ++ring.current;
                }
                Ring::Chunk c;
                if (!m_failRingAllocation || m_frameSerial == 1)
                    c.buffer = [m_device newBufferWithLength:std::max(kRingChunk, size) options:MTLResourceStorageModeShared];
                auto *dst = static_cast<uint8_t *>([c.buffer contents]);
                if (!dst)
                {
                    m_failure = "could not allocate a Metal upload ring chunk";
                    return nullptr;
                }
                c.buffer.label = @"upload ring";
                c.used = size;
                ring.chunks.push_back(c);
                ring.current = ring.chunks.size() - 1u;
                if (m_stats)
                {
                    ring.usedBytes += size;
                    ++m_statRingAllocations;
                    m_statRingAllocatedBytes += [c.buffer length];
                }
                buffer = c.buffer;
                offset = 0;
                return dst;
            }

            bool placeBuffer(MtlBuffer &b, const void *data, size_t copied, size_t reserved)
            {
                id<MTLBuffer> buf;
                size_t offset;
                uint8_t *dst = ringAlloc(reserved, buf, offset);
                if (!dst)
                    return false;
                if (copied)
                    std::memcpy(dst, data, copied);
                b.placed = buf;
                b.placedOffset = offset;
                b.placedFrame = m_frameSerial;
                return true;
            }

            bool placeShadow(MtlBuffer &b, size_t size)
            {
                const size_t bytes = b.desc().usage == BufferUsage::Constant ? b.shadow.size() : std::max<size_t>(size, 4u);
                return placeBuffer(b, b.shadow.data(), std::min(bytes, b.shadow.size()), bytes);
            }

            bool resolveBuffer(MtlBuffer &b, __strong id<MTLBuffer> &buf, size_t &offset)
            {
                if (!b.desc().dynamic)
                {
                    buf = b.buffer;
                    offset = 0;
                    return true;
                }
                // A later frame needs its own copy of the buffer.
                if (b.placedFrame != m_frameSerial)
                {
                    if (b.frameStream)
                    {
                        m_failure = "Metal frame stream used before its update";
                        return false;
                    }
                    if (!placeShadow(b, b.shadow.size()))
                        return false;
                }
                buf = b.placed;
                offset = b.placedOffset;
                return true;
            }

            void markBufferRebind(MtlBuffer *b)
            {
                if (m_vertexBuffer == b)
                    m_vertexDirty = true;
                for (uint32_t i = 0; i < kUniformSlots; ++i)
                    if (m_constants[i] == b)
                        m_constantsDirty |= 1u << i;
            }

            void reportStats()
            {
                ++m_statFrames;
                m_statDraws += m_drawsThisFrame;
                m_statSuspends += m_suspendsThisFrame;
                m_statPasses += m_passesThisFrame;
                m_drawsThisFrame = m_suspendsThisFrame = m_passesThisFrame = 0;
                if (!m_stats)
                    return;
                m_statRingPeakUsed = std::max(m_statRingPeakUsed, m_rings[m_frameIndex].usedBytes);
                const auto now = std::chrono::steady_clock::now();
                if (m_statStart.time_since_epoch().count() == 0)
                    m_statStart = now;
                const double s = std::chrono::duration<double>(now - m_statStart).count();
                if (s < 5.0)
                    return;
                const double f = std::max<double>(1.0, static_cast<double>(m_statFrames));
                std::fprintf(stderr, "[rhi] metal per frame: %.0f draws, %.1f passes, %.1f suspended, %.1f KB uploaded; %.0f ms "
                                     "compiling libraries, %.0f ms creating pipelines so far\n",
                             m_statDraws / f, m_statPasses / f, m_statSuspends / f, m_uploadBytes / f / 1024.0, m_libraryMs, m_pipelineMs);
                m_statFrames = m_statDraws = m_statSuspends = m_statPasses = 0;
                std::fprintf(stderr, "[rhi] metal: %llu redundant allocation clears avoided in this interval\n",
                             static_cast<unsigned long long>(m_elidedClears));
                m_elidedClears = 0;
                if (m_resolveInit)
                    std::fprintf(stderr, "[rhi] metal: %llu resolve allocation clears avoided in this interval\n",
                                 static_cast<unsigned long long>(m_resolveClearsAvoided));
                size_t retained = 0, idleOversize = 0;
                for (const Ring &ring : m_rings)
                    for (const Ring::Chunk &chunk : ring.chunks)
                    {
                        const size_t bytes = [chunk.buffer length];
                        retained += bytes;
                        if (!chunk.used && bytes > kRingChunk)
                            idleOversize += bytes;
                    }
                std::fprintf(stderr, "[rhi] metal rings retained_bytes=%zu idle_oversize_bytes=%zu peak_frame_used_bytes=%zu "
                                     "allocations=%zu allocated_bytes=%zu\n",
                             retained, idleOversize, m_statRingPeakUsed, m_statRingAllocations, m_statRingAllocatedBytes);
                m_statRingPeakUsed = m_statRingAllocations = m_statRingAllocatedBytes = 0;
                if (m_directStream)
                    std::fprintf(stderr, "[rhi] metal direct stream: shadow_bytes_avoided=%llu\n",
                                 static_cast<unsigned long long>(m_directStreamBytes));
                m_directStreamBytes = 0;
                m_resolveClearsAvoided = 0;
                m_uploadBytes = 0;
                m_statStart = now;
            }

            id<MTLDevice> m_device = nil;
            id<MTLCommandQueue> m_queue = nil;
            CAMetalLayer *m_layer = nil;
            id<CAMetalDrawable> m_drawable = nil;
            id<MTLTexture> m_offscreenBack = nil;
            id<MTLTexture> m_dummyTexture = nil;
            id<MTLSamplerState> m_defaultSampler = nil;
            id<MTLBuffer> m_zeroBuffer = nil;
            dispatch_semaphore_t m_frameSemaphore = nullptr;
            std::string m_adapterName;
            const char *m_failure = nullptr;
            bool m_failRingAllocation = false, m_failReadbackAllocation = false, m_readbackFailureReported = false;
            bool m_debug = false;
            bool m_stats = false;
            bool m_eagerClear = false;
            bool m_resolveInit = false;
            bool m_directStream = false;
            uint64_t m_directStreamBytes = 0;
            uint64_t m_elidedClears = 0;
            uint64_t m_resolveClearsAvoided = 0;
            bool m_msaaClampReported = false;
            bool m_syncReported = false; // the first frame's mode is logged, and every change after
            uint32_t m_width = 1, m_height = 1;

            std::unordered_map<const void *, id<MTLFunction>> m_functions;
            std::unordered_map<uint32_t, id<MTLDepthStencilState>> m_depthStates;
            double m_libraryMs = 0.0, m_pipelineMs = 0.0;
            std::shared_ptr<TraceCompletions> m_completions;
            std::shared_ptr<TracePresentations> m_presentations;
            std::shared_ptr<std::atomic<bool>> m_thermalChanged;
            id m_thermalObserver = nil;
            NSProcessInfoThermalState m_thermalState = NSProcessInfoThermalStateNominal;
            metalThermal::Policy m_thermalPolicy;
            std::unique_ptr<BindingTrace> m_bindings;
            TraceFrame m_trace;
            uint64_t m_lastTraceSerial = 0;
            uint64_t m_summaryLastNs = 0;
            unsigned m_summarySampleMask = 0;

            // the frame
            id<MTLCommandBuffer> m_cmd = nil;
            id<MTLRenderCommandEncoder> m_enc = nil;
            id<MTLBlitCommandEncoder> m_blit = nil;
            bool m_frameOpen = false;
            uint32_t m_frameIndex = 0;
            uint64_t m_frameSerial = 0;
            std::array<Ring, kFrames> m_rings;

            // the pass
            PassDesc m_pass;
            bool m_inPass = false, m_passStarted = false, m_passSkip = false;
            id<MTLTexture> m_passColor = nil, m_passDepth = nil;
            MTLPixelFormat m_passColorFormat = MTLPixelFormatInvalid, m_passDepthFormat = MTLPixelFormatInvalid;
            uint32_t m_passSamples = 1, m_passWidth = 1, m_passHeight = 1;

            // bound state (D3D11's: kept across draws and passes)
            MtlPipeline *m_pipeline = nullptr;
            MtlBuffer *m_vertexBuffer = nullptr;
            uint32_t m_vertexOffset = 0;
            MtlBuffer *m_indexBuffer = nullptr;
            bool m_index32 = false;
            std::array<MtlBuffer *, kUniformSlots> m_constants{};
            std::array<BoundTexture, kTextureSlots> m_textures{};
            MTLViewport m_viewport{};
            MTLScissorRect m_scissor{};
            bool m_scissorEmpty = false;
            float m_blendConstant[4] = {};
            bool m_pipelineDirty = true, m_viewportDirty = true, m_scissorDirty = true, m_blendDirty = true, m_vertexDirty = true;
            uint32_t m_constantsDirty = 0, m_texturesDirty = 0;

            // PS2X_RHI_STATS
            uint64_t m_drawsThisFrame = 0, m_suspendsThisFrame = 0, m_passesThisFrame = 0;
            uint64_t m_statFrames = 0, m_statDraws = 0, m_statSuspends = 0, m_statPasses = 0;
            size_t m_statRingPeakUsed = 0, m_statRingAllocations = 0, m_statRingAllocatedBytes = 0;
            double m_uploadBytes = 0.0;
            std::chrono::steady_clock::time_point m_statStart{};
        };

        MtlTexture::~MtlTexture() = default; // bound textures are held by id: nothing dangles
        MtlBuffer::~MtlBuffer()
        {
            if (owner)
                owner->forget(this);
        }
        MtlPipeline::~MtlPipeline()
        {
            if (owner)
                owner->forget(this);
        }
    }

    std::unique_ptr<Device> createMetalDevice(const DeviceDesc &desc, std::string &error)
    {
        @autoreleasepool
        {
            auto device = std::make_unique<MetalDevice>();
            if (!device->init(desc, error))
                return nullptr;
            return device;
        }
    }

    std::vector<Gpu> listMetalGpus()
    {
        std::vector<Gpu> gpus;
        @autoreleasepool
        {
            for (id<MTLDevice> d in MTLCopyAllDevices())
            {
                Gpu g;
                g.name = [[d name] UTF8String];
                g.vendorId = 0x106Bu; // Apple
                const uint64_t r = [d registryID];
                g.deviceId = static_cast<uint32_t>(r ^ (r >> 32));
                g.integrated = [d hasUnifiedMemory];
                gpus.push_back(g);
            }
        }
        numberGpus(gpus);
        return gpus;
    }
}
