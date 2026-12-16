#pragma once

#include <atomic>

// [gta-recomp] A queued texture can be claimed by its first consumer before a helper starts it.
namespace gsTextureJob
{
    struct Claim
    {
        bool take() { return !started.exchange(true, std::memory_order_acq_rel); }
        bool ready() const { return done.load(std::memory_order_acquire); }
        void wait() const { done.wait(false, std::memory_order_acquire); }
        void finish()
        {
            done.store(true, std::memory_order_release);
            done.notify_all();
        }

    private:
        std::atomic<bool> started{false}, done{false};
    };
}
