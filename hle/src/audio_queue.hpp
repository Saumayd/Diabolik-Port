#pragma once

#include <algorithm>

namespace vitahle {

// Queued SDL audio is consumed in device-sized chunks. Tiny guest buffers
// still have to supply at least two chunks before playback begins.
struct AudioQueue {
    unsigned minimum{}, target{}, limit{}, stable{}, empty{};

    void configure(unsigned rate, unsigned frames, unsigned device_frames) {
        const unsigned prefill = (2 * device_frames + frames - 1) / frames;
        minimum = target = std::max(prefill, std::clamp(rate / 16 / frames, 2u, 24u));
        limit = std::max(minimum, std::min(rate / 5 / frames, 64u));
    }

    void observe(unsigned rate, unsigned frames, bool starved) {
        if (starved) {
            ++empty;
            stable = 0;
            target = std::min(target + 4, limit);
        } else if (++stable >= 5 * rate / frames) {
            stable = 0;
            if (target > minimum) --target;
        }
    }

    // The caller has just submitted one block. Refill immediately when
    // low, run at device pace near target and let old backlog drain when
    // the adaptive target shrinks. Bound each correction to one period.
    unsigned delay(unsigned before, unsigned bytes, unsigned period_us) const {
        if (before < bytes * (target - 1)) return 0;
        const unsigned periods = before >= bytes * target ? 2u : 1u;
        // A sleep of 500 us or less only yields in the guest scheduler.
        return std::max(1000u, periods * period_us);
    }
};

} // namespace vitahle
