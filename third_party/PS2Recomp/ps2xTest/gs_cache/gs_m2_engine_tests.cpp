// [gta-recomp] CPU checks for opt-in Metal and GS paths. No device or game data needed.
#include "gs_test_support.h"
#include "gs_native_batch.h"
#include "gs_texture_job.h"
#include "gs_upload_layout.h"
#include "rhi/metal/encoder_binding.h"
#include "rhi/metal/thermal_policy.h"

namespace
{
    using namespace GSTest;

    void encoder()
    {
        rhi::metal::EncoderBinding<std::pair<int, int>> slice;
        require(slice.replace({1, 0}), "first binding");
        require(!slice.replace({1, 0}), "identical slice");
        require(slice.replace({1, 256}), "same buffer with a new ring offset");
        require(slice.replace({2, 256}), "different buffer with the same offset");
        slice = {};
        require(slice.replace({2, 256}), "new encoder rebinds even the same slice");
    }

    void batch()
    {
        struct Draw
        {
            struct { uint32_t iip = 1, abe = 0, ate = 0, atst = 1, texIsRt = 0, rtFull = 0, scissor = 0; } s;
            uint32_t kind = 1, drawCount = 4;
            bool transient = false;
            uint64_t meshKey = 3;
            float constants[4]{};
        } first, next;
        using gsNativeBatch::Break;
        using gsNativeBatch::Stats;
        require(Stats::compare<Draw>(nullptr, next, 1) == Break::Barrier, "first draw or intervening command");
        next.meshKey++;
        Stats stats;
        stats.note<Draw>(nullptr, first, 1);
        stats.note(&first, next, 1);
        require(stats.runs == 1 && stats.differentMesh == 1 && stats.longest == 2, "adjacent identical state and transform");
        next.s.scissor++;
        require(Stats::compare(&first, next, 1) == Break::State, "scissor change");
        next = first;
        next.constants[2] = 1.0f;
        require(Stats::compare(&first, next, 1) == Break::Transform, "transform change");
        for (auto member : {&decltype(next.s)::texIsRt, &decltype(next.s)::abe, &decltype(next.s)::ate})
        {
            next = first;
            next.s.*member = 1;
            next.s.atst = 2;
            require(Stats::compare(&first, next, 1) == Break::Ineligible, "feedback, blend or alpha test");
        }
    }

    constexpr auto valid = [](gsUploadLayout::Pages, gsUploadLayout::Pages) { return true; };

    template <bool Four>
    void layout()
    {
        constexpr uint32_t bpp = Four ? 2 : 4;
        GSMem::InitLookupTables();
        GSMem::TexturePageCache vramCache;
        gsUploadLayout::Cache cache;
        const gsUploadLayout::Key key{{Four ? GS_PSM_CT16 : GS_PSM_CT32, 32, 1, 0, 0, 64, Four ? 64u : 32u},
                                      {Four ? GS_PSM_T4 : GS_PSM_T8, 32, 2, 0, 0, 128, Four ? 128u : 64u}};
        std::vector<uint8_t> linear(8192), vram(kVramSize, 0);
        std::vector<uint32_t> texels;
        const auto map = cache.get(key, linear.size(), valid);
        require(bool(map), "full page cross-format layout");
        for (uint32_t pass = 0; pass < 2; ++pass)
        {
            for (uint32_t y = 0; y < key.upload.h; ++y)
                for (uint32_t x = 0; x < key.upload.w; ++x)
                {
                    uint32_t value = (x + y * 64u + (pass ? 109u : 0u)) * 0x713bf535u;
                    std::memcpy(linear.data() + (y * 64u + x) * bpp, &value, bpp);
                    if constexpr (Four)
                        GSMem::WriteCT16(vram.data(), 32, 1, x, y, value);
                    else
                        GSMem::WriteCT32(vram.data(), 32, 1, x, y, value);
                }
            uint32_t palette[256];
            for (uint32_t i = 0; i < 256; ++i)
                palette[i] = (i + pass * 256u) ^ 0xab001234u;
            require(cache.get(key, linear.size(), valid) == map, "reuse geometry with new bytes and palette");
            map->unpack(linear, texels, palette);
            vramCache.Invalidate();
            for (uint32_t y = 0; y < key.texture.h; ++y)
                for (uint32_t x = 0; x < key.texture.w; ++x)
                {
                    const auto index = GSMem::ReadTexture(vramCache, vram.data(), key.texture.psm, 32, 2, x, y);
                    expectEqual(texels[y * 128u + x], palette[index], "cached expansion matches swizzled VRAM");
                }
        }
        require(cache.hits == 2 && cache.builds == 1, "layout constructed once");
    }

    void layoutBarriers()
    {
        GSMem::InitLookupTables();
        gsUploadLayout::Cache cache;
        const gsUploadLayout::Key key{{GS_PSM_CT16, 32, 1, 0, 0, 64, 64}, {GS_PSM_T4, 32, 2, 0, 0, 128, 128}};
        const auto map = cache.get(key, 8192, valid);
        require(bool(map), "prime cache");
        require(!cache.get(key, 8191, valid), "short write cannot reuse a map");
        require(!cache.get(key, 8192, [](auto, auto) { return false; }), "writer or target validation runs on hits");
        auto changed = key;
        changed.upload.w = 32;
        require(!cache.get(changed, 8192, valid), "partial rectangle leaves missing texels");
        changed = key;
        changed.texture.base = changed.upload.base = 16383;
        require(!cache.get(changed, 8192, valid), "reject VRAM wrap");
        for (uint32_t page = 2; page <= 66; ++page)
        {
            changed = key;
            changed.upload.base = changed.texture.base = page * 32u;
            require(bool(cache.get(changed, 8192, valid)), "distinct physical base builds a map");
        }
        require(cache.evictions > 0 && cache.retainedBytes() <= (4u << 20), "bounded map cache");
        require(map->offsets.size() == 128u * 128u && cache.get(key, 8192, valid) != map, "in-flight job retains an evicted map");
    }

    void jobOwnership()
    {
        gsTextureJob::Claim late;
        require(late.take(), "first use takes a queued job");
        require(!late.take() && !late.ready(), "helper cannot start the claimed job");
        late.finish();
        late.wait();
        gsTextureJob::Claim inProgress;
        require(inProgress.take() && !inProgress.take(), "consumer cannot cancel a running helper");
        inProgress.finish();
        require(inProgress.ready(), "helper publishes completion");
    }

    constexpr bool thermalTransitions()
    {
        using namespace rhi::metalThermal;
        using namespace std::chrono_literals;
        Policy policy;
        const Policy::Clock::time_point start{};
        const auto age = [&](Level state, std::chrono::seconds t) { return policy.update(state, start + t); };
        return age(Level::Nominal, 0s) == Level::Nominal &&
               age(Level::Fair, 1s) == Level::Fair &&
               age(Level::Critical, 2s) == Level::Critical &&
               age(Level::Nominal, 3s) == Level::Critical &&
               age(Level::Fair, 32s) == Level::Critical &&
               age(Level::Fair, 62s) == Level::Serious &&
               age(Level::Fair, 92s) == Level::Fair &&
               age(Level::Nominal, 93s) == Level::Fair &&
               age(Level::Nominal, 123s) == Level::Nominal;
    }

    static_assert(thermalTransitions(), "thermal escalation and recovery with injected time");

    void thermal() { require(thermalTransitions(), "thermal escalation and recovery with injected time"); }
}

int main(int argc, char **argv)
{
    return GSTest::run(argc, argv, {{"encoder", encoder}, {"batch", batch}, {"layout_ct16_t4", layout<true>},
                                   {"layout_ct32_t8", layout<false>}, {"layout_barriers", layoutBarriers},
                                   {"job_ownership", jobOwnership}, {"thermal", thermal}});
}
