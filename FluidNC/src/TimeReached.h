// Copyright (c) 2026 - Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in
// the LICENSE file.
//
// Wrap-safe deadline test for 32-bit millisecond clocks . millis()
// wraps to 0 after ~49.7 days, so a deadline stored as millis() + N and tested
// with a plain `now >= deadline` misfires near the wrap: a deadline that ran
// past 0 reads as already reached, and one just below 2^32 is never reached
// again once the clock restarts near 0.
//
// time_reached() compares the signed difference instead. It is exact as long
// as the deadline is less than 2^31 ms (~24.8 days) ahead of `now` when set
// and is tested again within 2^31 ms after it passes; outside that horizon a
// stale deadline reads as in the future. Elapsed-time forms such as
// `now - start >= N` are already wrap-safe and need no helper.

#pragma once

#include <cstdint>

inline bool time_reached(uint32_t now, uint32_t deadline) {
    return static_cast<int32_t>(now - deadline) >= 0;
}
