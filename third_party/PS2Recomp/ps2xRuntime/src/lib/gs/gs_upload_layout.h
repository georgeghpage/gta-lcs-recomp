#pragma once

// [gta-recomp] Cache only transfer geometry. Bytes, writer identity and palette belong to each use.
#include "runtime/gs/ps2_gs_memory.h"

#include <deque>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace gsUploadLayout
{
    struct Rect
    {
        uint32_t psm, base, stride, x, y, w, h;
        bool operator==(const Rect &) const = default;
    };

    struct Key
    {
        Rect upload, texture;
        bool operator==(const Key &) const = default;
    };

    struct Pages { uint32_t first = 0, end = 0; };

    inline Pages pages(const Rect &r, uint32_t pageW, uint32_t pageH)
    {
        const uint32_t stride = r.stride * 64u / pageW;
        // GS fields are bounded before arithmetic, including the spare page an unaligned base can touch.
        if (!r.w || !r.h || r.x > 2047u || r.y > 2047u || r.w > 4095u || r.h > 4095u ||
            !stride || r.stride > 63u || r.base >= 16384u || r.x + r.w > stride * pageW)
            return {};
        const uint32_t end = r.base / 32u + (r.y + r.h - 1u) / pageH * stride +
                             (r.x + r.w - 1u) / pageW + 1u + (r.base % 32u != 0);
        return end <= 512u ? Pages{r.base / 32u, end} : Pages{};
    }

    struct Map
    {
        std::vector<uint32_t> offsets;
        uint32_t width;

        void unpack(std::span<const uint8_t> source, std::vector<uint32_t> &texels, const uint32_t *palette = nullptr) const
        {
            texels.resize(offsets.size());
            const uint32_t mask = (1u << width) - 1u;
            for (size_t i = 0; i < offsets.size(); ++i)
            {
                const uint32_t bit = offsets[i];
                const auto index = (source[bit / 8u] >> (bit % 8u)) & mask;
                texels[i] = palette ? palette[index] : index;
            }
        }
    };

    class Cache
    {
    public:
        template <typename ValidWriter>
        std::shared_ptr<const Map> get(const Key &key, size_t bytes, ValidWriter &&validWriter)
        {
            using namespace GSMem;
            const auto &[u, t] = key;
            const bool four = u.psm == uint32_t(C16) && t.psm == uint32_t(P4);
            if (!four && !(u.psm == uint32_t(C32) && t.psm == uint32_t(P8)))
                return nullptr;
            const uint32_t ubits = four ? 16u : 32u;
            const Pages upload = pages(u, 64u, four ? 64u : 32u);
            const Pages texture = pages(t, 128u, four ? 128u : 64u);
            const size_t count = size_t(t.w) * t.h;
            if (!upload.end || !texture.end || count > kMaxTexels || size_t(u.w) * u.h > kMaxTexels ||
                size_t(u.w) * u.h * (ubits / 8u) > bytes ||
                !validWriter(upload, texture))
                return nullptr;
            for (const Entry &entry : m_entries)
                if (entry.key == key)
                {
                    ++hits;
                    return entry.map;
                }

            ++builds;
            const uint32_t baseBit = upload.first * 65536u;
            std::vector<int32_t> uploadPixels((upload.end - upload.first) * 65536u / ubits, -1);
            for (uint32_t y = 0; y < u.h; ++y)
                for (uint32_t x = 0; x < u.w; ++x)
                {
                    uint32_t bit, width;
                    if (!PixelBits(u.psm, u.base, u.stride, u.x + x, u.y + y, bit, width) ||
                        width != ubits || bit < baseBit || bit >= upload.end * 65536u || bit % ubits)
                        return nullptr;
                    int32_t &pixel = uploadPixels[(bit - baseBit) / ubits];
                    if (pixel != -1)
                        return nullptr;
                    pixel = static_cast<int32_t>(y * u.w + x);
                }
            Map map{{}, four ? 4u : 8u};
            map.offsets.reserve(count);
            for (uint32_t y = 0; y < t.h; ++y)
                for (uint32_t x = 0; x < t.w; ++x)
                {
                    uint32_t bit, width;
                    if (!PixelBits(t.psm, t.base, t.stride, t.x + x, t.y + y, bit, width) ||
                        width != map.width || bit < baseBit || bit >= upload.end * 65536u || bit % width)
                        return nullptr;
                    const int32_t pixel = uploadPixels[(bit - baseBit) / ubits];
                    if (pixel < 0)
                        return nullptr;
                    map.offsets.push_back(static_cast<uint32_t>(pixel) * ubits + bit % ubits);
                }
            const size_t used = map.offsets.capacity() * sizeof(uint32_t);
            while (m_entries.size() >= 64 || (m_bytes + used > kMaxBytes && !m_entries.empty()))
            {
                m_bytes -= m_entries.front().map->offsets.capacity() * sizeof(uint32_t);
                m_entries.pop_front();
                ++evictions;
            }
            if (used > kMaxBytes)
                return nullptr;
            m_entries.push_back({key, std::make_shared<const Map>(std::move(map))});
            m_bytes += used;
            return m_entries.back().map;
        }

        size_t retainedBytes() const { return m_bytes; }
        uint64_t hits = 0, builds = 0, evictions = 0;

    private:
        static constexpr size_t kMaxBytes = 4u << 20, kMaxTexels = 256u << 10;
        struct Entry { Key key; std::shared_ptr<const Map> map; };
        std::deque<Entry> m_entries;
        size_t m_bytes = 0;
    };
}
