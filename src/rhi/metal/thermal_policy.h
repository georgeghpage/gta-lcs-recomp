#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace rhi::metalThermal
{
    enum class Level : uint8_t { Nominal, Fair, Serious, Critical };
    inline std::atomic<Level> level{Level::Nominal};
    inline std::atomic<bool> guestPaused{false};
    inline thread_local std::chrono::nanoseconds guestPauseTime{};

    struct Policy
    {
        using Clock = std::chrono::steady_clock;
        Level applied = Level::Nominal;
        Level observed = Level::Nominal;
        Clock::time_point since{};

        constexpr Level update(Level state, Clock::time_point now)
        {
            if (observed != state)
            {
                observed = state;
                since = now;
            }
            if (state > applied)
                applied = state;
            else if (state < applied && now - since >= std::chrono::seconds(30))
            {
                applied = static_cast<Level>(static_cast<uint8_t>(applied) - 1u);
                since = now;
            }
            return applied;
        }
    };
}
