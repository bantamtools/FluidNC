// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// OLED screensaver controller: idle timeout table, per-state tiers, stage
// progression (Normal -> Dim -> Saver), and the wake-swallow rules. Hardware-free;
// the display loop supplies the time and the machine state.
//
// Timekeeping: deadlines are absolute 64-bit values (a 32-bit millisecond clock plus
// a rollover epoch) compared with >=; no time is ever subtracted. The input path
// (on_user_input, on_wake_event) may run on another task and touches only atomics.
#pragma once

#include "Types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Screensaver {

    // Normal, then SoftDim at half the timeout, then Dim one minute before the
    // screensaver, then Saver. Dim-only states stop at Dim.
    enum class Stage : uint8_t { Normal = 0, Dim = 1, Saver = 2, SoftDim = 3 };

    enum class Tier : uint8_t { None = 0, DimOnly = 1, Full = 2 };

    // Numeric values are persisted; do not renumber.
    enum class Timeout : int8_t { Min2 = 0, Min5 = 1, Min10 = 2, Min15 = 3, Min30 = 4, Min60 = 5, Never = 6 };

    constexpr int     kTimeoutCount   = 7;
    constexpr Timeout kDefaultTimeout = Timeout::Min5;

    // Out-of-range values map to the default.
    constexpr Timeout clamp_to_timeout(int raw) {
        return (raw >= 0 && raw < kTimeoutCount) ? static_cast<Timeout>(raw) : kDefaultTimeout;
    }

    // Setting option keys for `$` and the WebUI: "2min", "5min", "10min", "15min",
    // "30min", "60min", "Never". None is a decimal integer, since EnumSetting also
    // accepts an option's numeric value and a numeric key would shadow it. NVS stores
    // the numeric value.
    const char* timeout_wire(Timeout t);
    // Menu text: "2 min", ... "Never".
    const char* timeout_label(Timeout t);

    // The persisted setting, clamped; the default when the setting is not yet created.
    // Defined in ScreensaverSetting.cpp (firmware only).
    Timeout configured_timeout();

    struct Timing {
        bool     enabled;
        uint32_t soft_ms;   // idle time until SoftDim
        uint32_t dim_ms;    // idle time until Dim
        uint32_t saver_ms;  // idle time until Saver
    };

    Timing timing_for(Timeout t);
    Timing dev_timing();

    Tier tier_for(State s);

    constexpr uint32_t kWakeLockoutMs     = 200;   // input swallowed this long after a Saver wake
    constexpr uint32_t kSampleIntervalMs  = 1000;  // check cadence in Normal and Dim
    constexpr uint32_t kStepIntervalMs    = 400;   // check and glider cadence in Saver

    constexpr uint32_t kWrapGuardMs       = 60000;  // thresholds this close to a rollover are not stored
    constexpr uint32_t kWrapFromMs        = 0xC0000000u;  // previous check at or above this ...
    constexpr uint32_t kWrapToMs          = 0x40000000u;  // ... and this check below this is a wrap

    using ClockFn = uint32_t (*)();

    class Controller {
    public:
        // The clock is read only for the wake lockout.
        explicit Controller(ClockFn clock) : _clock(clock) {}

        // True when a check is due; the only per-pass work.
        bool due(uint32_t now_ms) const { return now_ms >= _next_check_ms.load(std::memory_order_relaxed); }

        // Call only when due(), and always from the same task. Samples the inputs,
        // advances the stage, and sets the next check threshold.
        Stage check(uint32_t now_ms, State state, bool busy, const Timing& timing);

        // Button press or encoder turn. Returns true to swallow the event. Reads the
        // clock only on a Saver wake or during the lockout.
        bool on_user_input();

        // Other wake sources (SD insert). Never swallows and never reads the clock.
        void on_wake_event();

        Stage stage() const { return static_cast<Stage>(_stage.load(std::memory_order_relaxed)); }

    private:
        void request_check();

        ClockFn _clock;

        std::atomic<uint32_t> _next_check_ms { 0 };
        std::atomic<bool>     _pending { false };
        std::atomic<uint8_t>  _stage { static_cast<uint8_t>(Stage::Normal) };

        std::atomic<bool>     _lockout { false };
        std::atomic<uint32_t> _lockout_start { 0 };
        std::atomic<uint32_t> _lockout_end { 0 };

        // Owned by check().
        uint64_t _epoch          = 0;
        uint32_t _last_now       = 0;
        uint64_t _interaction64  = 0;
        State    _last_state     = State::Idle;
        bool     _last_busy      = false;
        Timing   _last_timing    = { false, 0, 0 };
        bool     _first          = true;
    };

    // Murmur3 32-bit finalizer.
    constexpr uint32_t fmix32(uint32_t h) {
        h ^= h >> 16;
        h *= 0x85EBCA6Bu;
        h ^= h >> 13;
        h *= 0xC2B2AE35u;
        h ^= h >> 16;
        return h;
    }

    constexpr int    kWidth      = 128;
    constexpr int    kHeight     = 64;
    constexpr size_t kFrameBytes = kWidth * kHeight / 8;

    // Mixes the millisecond clock with a per-session counter into a screensaver seed.
    uint32_t make_seed(uint32_t now_ms, uint32_t session);

    // Game of Life glider sprite. Each phase lists its five live cells relative to the
    // pattern's origin; after phase 3 the origin moves one cell down and right.
    struct Cell {
        int8_t x;
        int8_t y;
    };
    using GliderPhase = Cell[5];
    const GliderPhase& glider_phase(int phase);

    constexpr int kGliderCell = 4;  // Each cell is drawn as a 4 by 4 pixel block.

    // One glider that is always on screen, crossing diagonally at one generation per
    // step. As it leaves through an edge, the next pass is already entering on a new
    // random lane and diagonal direction by the same amount, in the same phase, so the
    // glider appears to sweep from one lane to the next. Each handover is checked
    // before it is accepted: a lane on which the screen would ever go blank, or the
    // two gliders would overlap, is drawn again. Lanes are uniform over the diagonals
    // that touch the screen, so wear evens out within one long session. Frames use the
    // SSD1306 page layout.
    class Glider {
    public:
        // Places the first glider on screen; the pass sequence derives from the seed.
        void start(uint32_t seed);

        // Advances one generation, beginning the next pass as the glider leaves.
        void step();

        // Clears the whole frame and draws the glider, or both gliders in a handover.
        void render(uint8_t* frame) const;

        // Erases the glider(s), steps, and draws again. Touches only glider pixels.
        // Returns a mask of the 8-pixel-tall pages that may have changed, bit p for
        // page p.
        uint8_t step_in_frame(uint8_t* frame);

        // One pass: pattern origin in pixels in the pass's unmirrored frame, where it
        // moves down and right, plus the mirroring that sets its real direction.
        struct Pass {
            int  ox;
            int  oy;
            bool flip_x;
            bool flip_y;
        };

    private:
        Pass    random_pass(int lead);
        void    begin_next_pass();
        uint8_t draw(uint8_t* frame, bool set) const;

        uint32_t _seed     = 0;
        uint32_t _draws    = 0;  // Hash counter for lane choices
        int      _phase    = 0;
        Pass     _current  = {};
        Pass     _incoming = {};
        bool     _handover = false;  // _incoming is entering while _current leaves
    };

}  // namespace Screensaver
