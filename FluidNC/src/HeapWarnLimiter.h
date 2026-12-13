// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// When the main loop logs "Low memory" (, R1e). Pure; host-tested in
// tests/HeapWarnLimiterTest.cpp.
//
// The loop logged every new all-time low under the threshold. A collapse
// while an upload allocates sets a new low on nearly every pass, so it logged
// 15-20 lines in a burst; each line is a heap string, so the burst cost
// 1.5-2 KB at the worst moment, and on the bench the warning itself was the
// allocation that ran out (pass-B investigation, run 22 hwm0).
//
// Now a warning needs the low to be at least kStepBytes below the last one
// warned about, and at least kMinIntervalMs since it. The first low under the
// threshold always warns. A low that is skipped is not lost: $Heap reports the
// all-time minimum.
#include <cstdint>

class HeapWarnLimiter {
public:
    static constexpr uint32_t kStepBytes     = 1024;
    static constexpr uint32_t kMinIntervalMs = 500;

    // lowWater: the new all-time low just recorded. nowMs: a wrapping
    // millisecond clock. True when the caller should log the warning.
    bool shouldWarn(uint32_t lowWater, uint32_t threshold, uint32_t nowMs) {
        if (lowWater >= threshold) {
            return false;
        }
        if (_warned) {
            if (lowWater + kStepBytes > _lastWarned) {
                return false;
            }
            if (static_cast<uint32_t>(nowMs - _lastWarnMs) < kMinIntervalMs) {
                return false;
            }
        }
        _warned     = true;
        _lastWarned = lowWater;
        _lastWarnMs = nowMs;
        return true;
    }

private:
    bool     _warned     = false;
    uint32_t _lastWarned = 0;
    uint32_t _lastWarnMs = 0;
};
