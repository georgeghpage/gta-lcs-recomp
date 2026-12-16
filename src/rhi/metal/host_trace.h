#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace rhi::metalTrace
{
    enum class Stage : uint8_t
    {
        Idle, Events, Begin, Upload, Overlay, Window, Capture, Present, Pace,
        Semaphore, CommandBuffer, Drawable, Readback, Library, Pipeline, Commit
    };

    inline const char *name(Stage stage)
    {
        constexpr const char *names[] = {"idle", "events+tick", "begin", "UploadFrame", "overlay", "window",
                                         "capture", "present", "pace", "in-flight semaphore", "command buffer",
                                         "nextDrawable", "flushAndWait", "shader library", "pipeline variant", "commit"};
        return names[static_cast<uint8_t>(stage)];
    }

    // Only the render thread writes. The watchdog reads a single coherent snapshot.
    inline bool enabled = false;
    inline bool summaryEnabled = false;
    inline bool thermalEnabled = false;
    inline uint64_t serial = 0, startNs = 0, gameEpochNs = 0;
    inline uint64_t contentSerial = 0;
    inline uint64_t content = 0; // composition identity for this host frame, 0 when unknown
    inline Stage entered = Stage::Idle, completed = Stage::Idle;
    inline std::atomic<uint64_t> progress{0};

    inline uint64_t nowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    inline void publish()
    {
        progress.store((serial << 16) | (uint64_t(entered) << 8) | uint64_t(completed), std::memory_order_relaxed);
    }

    inline void begin(uint64_t epoch)
    {
        ++serial;
        startNs = nowNs();
        gameEpochNs = epoch;
        content = 0;
        entered = Stage::Events;
        publish();
    }

    inline void advance(Stage next)
    {
        if (!enabled)
            return;
        completed = entered;
        entered = next;
        publish();
    }

    struct TimedStage
    {
        Stage parent;
        uint64_t start = 0;
        uint64_t *total;

        TimedStage(Stage stage, uint64_t *ns) : parent(entered), total(ns)
        {
            if (total)
            {
                entered = stage;
                publish();
                start = nowNs();
            }
        }

        ~TimedStage()
        {
            if (total)
            {
                *total += nowNs() - start;
                completed = entered;
                entered = parent;
                publish();
            }
        }
    };
}
