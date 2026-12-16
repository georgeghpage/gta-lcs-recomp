#pragma once

// [gta-recomp] Classify adjacent static world strips before choosing a batching scheme.
#include <array>
#include <cstdint>
#include <cstring>

namespace gsNativeBatch
{
    enum class Break : uint8_t { Compatible, Barrier, Kind, Ineligible, State, Transform, Count };

    template <typename Draw>
    bool eligible(const Draw &d, uint32_t worldKind)
    {
        const auto &s = d.s;
        return d.kind == worldKind && !d.transient && d.drawCount >= 3 && s.iip &&
               !s.abe && (!s.ate || s.atst == 1u) && !s.texIsRt && !s.rtFull;
    }

    struct Stats
    {
        std::array<uint64_t, static_cast<size_t>(Break::Count)> outcomes{};
        uint64_t runs = 0, sameMesh = 0, differentMesh = 0;
        uint64_t world = 0, other = 0;
        size_t longest = 0, current = 0;

        template <typename Draw>
        void note(const Draw *previous, const Draw &draw, uint32_t worldKind)
        {
            const Break reason = compare(previous, draw, worldKind);
            ++outcomes[static_cast<size_t>(reason)];
            ++(draw.kind == worldKind ? world : other);
            if (reason == Break::Compatible)
            {
                ++(previous->meshKey == draw.meshKey ? sameMesh : differentMesh);
                if (current == 1)
                    ++runs;
                if (++current > longest)
                    longest = current;
            }
            else
                current = 1;
        }

        template <typename Draw>
        static Break compare(const Draw *a, const Draw &b, uint32_t worldKind)
        {
            if (!a)
                return Break::Barrier;
            if (a->kind != b.kind)
                return Break::Kind;
            if (!eligible(*a, worldKind) || !eligible(b, worldKind))
                return Break::Ineligible;
            if (std::memcmp(&a->s, &b.s, sizeof(b.s)) != 0)
                return Break::State;
            if (std::memcmp(a->constants, b.constants, sizeof(b.constants)) != 0)
                return Break::Transform;
            return Break::Compatible;
        }
    };
}
