// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "Screensaver.h"

#include <algorithm>
#include <cstring>

namespace Screensaver {

    namespace {
        constexpr uint32_t kMinuteMs = 60000;

        struct Entry {
            const char* wire;
            const char* label;
            uint32_t    minutes;  // 0 means disabled
        };

        constexpr Entry kEntries[kTimeoutCount] = {
            { "2min", "2 min", 2 },   { "5min", "5 min", 5 },   { "10min", "10 min", 10 }, { "15min", "15 min", 15 },
            { "30min", "30 min", 30 }, { "60min", "60 min", 60 }, { "Never", "Never", 0 },
        };

        const Entry& entry_for(Timeout t) {
            return kEntries[static_cast<int>(clamp_to_timeout(static_cast<int>(t)))];
        }
    }

    const char* timeout_wire(Timeout t) {
        return entry_for(t).wire;
    }

    const char* timeout_label(Timeout t) {
        return entry_for(t).label;
    }

    Timing timing_for(Timeout t) {
        uint32_t minutes = entry_for(t).minutes;
        if (minutes == 0) {
            return { false, 0, 0, 0 };
        }
        return { true, minutes * kMinuteMs / 2, (minutes - 1) * kMinuteMs, minutes * kMinuteMs };
    }

    Timing dev_timing() {
        return { true, 5000, 10000, 20000 };
    }

    Tier tier_for(State s) {
        switch (s) {
            case State::Idle:
            case State::Alarm:
            case State::Sleep:
                return Tier::Full;
            case State::Hold:
            case State::SafetyDoor:
            case State::ConfigAlarm:
                return Tier::DimOnly;
            default:
                return Tier::None;
        }
    }

    void Controller::request_check() {
        _pending.store(true);
        _next_check_ms.store(0);
    }

    Stage Controller::check(uint32_t now_ms, State state, bool busy, const Timing& timing) {
        // A wrap is a move from the top quarter of the 32-bit range to the bottom
        // quarter. Checks run at least once a second, so a real wrap always lands
        // that way, and a slightly stale time never advances the epoch.
        if (_last_now >= kWrapFromMs && now_ms < kWrapToMs) {
            _epoch += 1ull << 32;
        }
        _last_now = now_ms;
        const uint64_t now64 = _epoch | now_ms;

        // A changed timeout setting counts as an interaction, however it was changed.
        const bool timing_changed = timing.enabled != _last_timing.enabled || timing.soft_ms != _last_timing.soft_ms ||
                                    timing.dim_ms != _last_timing.dim_ms ||
                                    timing.saver_ms != _last_timing.saver_ms;

        bool interaction = _pending.exchange(false);
        if (_first || state != _last_state || busy || (_last_busy && !busy) || timing_changed) {
            interaction = true;
        }
        _first       = false;
        _last_state  = state;
        _last_busy   = busy;
        _last_timing = timing;
        if (interaction) {
            _interaction64 = now64;
        }

        const uint64_t soft_at  = _interaction64 + timing.soft_ms;
        const uint64_t dim_at   = _interaction64 + timing.dim_ms;
        const uint64_t saver_at = _interaction64 + timing.saver_ms;
        const Tier     tier     = tier_for(state);

        Stage stage = Stage::Normal;
        if (timing.enabled && tier != Tier::None) {
            if (tier == Tier::Full && now64 >= saver_at) {
                stage = Stage::Saver;
            } else if (now64 >= dim_at) {
                stage = Stage::Dim;
            } else if (now64 >= soft_at) {
                stage = Stage::SoftDim;
            }
        }
        _stage.store(static_cast<uint8_t>(stage));

        // A threshold within kWrapGuardMs of a rollover is stored as 0 so a check runs
        // on every pass until the clock wraps; a pass landing after the wrap then
        // advances the epoch instead of waiting on a threshold the wrapped clock
        // can no longer reach.
        const uint64_t next64 = now64 + (stage == Stage::Saver ? kStepIntervalMs : kSampleIntervalMs);
        _next_check_ms.store(((next64 + kWrapGuardMs) >> 32) == (now64 >> 32) ? uint32_t(next64) : 0);
        if (_pending.load()) {
            _next_check_ms.store(0);
        }
        return stage;
    }

    bool Controller::on_user_input() {
        if (_lockout.load()) {
            const uint32_t t = _clock();
            if (t >= _lockout_start.load() && t < _lockout_end.load()) {
                return true;
            }
            _lockout.store(false);
            if (_pending.load()) {
                // No check has consumed the wake yet, so the screen still shows the
                // saver; keep swallowing until one does.
                request_check();
                return true;
            }
        }
        if (stage() == Stage::Saver) {
            const uint32_t t   = _clock();
            const uint32_t end = (t + kWakeLockoutMs >= t) ? t + kWakeLockoutMs : UINT32_MAX;
            _lockout_start.store(t);
            _lockout_end.store(end);
            _lockout.store(true);
            request_check();
            return true;
        }
        request_check();
        return false;
    }

    void Controller::on_wake_event() {
        request_check();
    }

    uint32_t make_seed(uint32_t now_ms, uint32_t session) {
        return fmix32(now_ms ^ fmix32(session + 0x9E3779B9u));
    }

    static const GliderPhase kGliderPhases[4] = {
        { { 1, 0 }, { 2, 1 }, { 0, 2 }, { 1, 2 }, { 2, 2 } },  // .#.  ..#  ###
        { { 0, 1 }, { 2, 1 }, { 1, 2 }, { 2, 2 }, { 1, 3 } },  // #.#  .##  .#.  (one row down)
        { { 2, 1 }, { 0, 2 }, { 2, 2 }, { 1, 3 }, { 2, 3 } },  // ..#  #.#  .##
        { { 1, 1 }, { 2, 2 }, { 3, 2 }, { 1, 3 }, { 2, 3 } },  // #..  .##  ##.  (one column right)
    };

    const GliderPhase& glider_phase(int phase) { return kGliderPhases[phase & 3]; }

    // The pattern stays within a 4 by 4 cell box from its origin.
    static constexpr int kGliderBox = 4 * kGliderCell;

    using Pass = Glider::Pass;

    // Calls f(x, y) with the screen position of the top-left pixel of each on-screen
    // cell of a pass's glider in the given phase. Origins and the screen size are whole
    // cells, so a cell is always either fully on screen or fully off.
    template <typename F>
    static void for_each_cell(const Pass& p, int phase, F f) {
        for (const Cell& c : kGliderPhases[phase]) {
            const int x = p.ox + c.x * kGliderCell;
            const int y = p.oy + c.y * kGliderCell;
            if (x < 0 || x + kGliderCell > kWidth || y < 0 || y + kGliderCell > kHeight) {
                continue;
            }
            f(p.flip_x ? kWidth - kGliderCell - x : x, p.flip_y ? kHeight - kGliderCell - y : y);
        }
    }

    static int visible_cells(const Pass& p, int phase) {
        int n = 0;
        for_each_cell(p, phase, [&](int, int) { n++; });
        return n;
    }

    static bool overlaps(const Pass& a, const Pass& b, int phase) {
        bool hit = false;
        for_each_cell(a, phase, [&](int ax, int ay) {
            for_each_cell(b, phase, [&](int bx, int by) { hit |= ax == bx && ay == by; });
        });
        return hit;
    }

    // The box has begun to cross the far edges, or has fully left past them.
    static bool leaving(const Pass& p) { return p.ox + kGliderBox > kWidth || p.oy + kGliderBox > kHeight; }
    static bool gone(const Pass& p) { return p.ox >= kWidth || p.oy >= kHeight; }
    static bool fully_inside(const Pass& p) { return p.ox >= 0 && p.oy >= 0 && !leaving(p); }

    static void advance(Pass& p) {
        p.ox += kGliderCell;
        p.oy += kGliderCell;
    }

    // Simulates forward from the given state until the incoming glider (or the only
    // glider, when there is no outgoing one) is fully on screen or itself starts to
    // leave. Returns false if any frame would be blank or the two gliders would overlap.
    static bool handover_ok(Pass out, bool has_out, Pass in, int phase) {
        for (int guard = 0; guard < 4 * (kWidth + kHeight); guard++) {
            if (has_out && gone(out)) {
                has_out = false;
            }
            const int lit = visible_cells(in, phase) + (has_out ? visible_cells(out, phase) : 0);
            if (lit == 0 || (has_out && overlaps(out, in, phase))) {
                return false;
            }
            if (!has_out && (fully_inside(in) || leaving(in))) {
                return true;
            }
            if (++phase == 4) {
                phase = 0;
                advance(in);
                if (has_out) {
                    advance(out);
                }
            }
        }
        return false;
    }

    // A pass on a random lane and diagonal direction, its box already `lead` pixels
    // short of entering (a negative lead means already partly in). Lanes are whole
    // cells, so every block sits on the cell grid and the screen edges, a whole number
    // of cells from the origin, never clip a cell to part of a block.
    Pass Glider::random_pass(int lead) {
        const uint32_t h     = fmix32(_seed ^ fmix32(++_draws + 0x7F4A7C15u));
        const int      lanes = (kWidth + kHeight) / kGliderCell + 2 * (kGliderBox / kGliderCell) - 1;
        const int d = (static_cast<int>((h >> 2) % static_cast<uint32_t>(lanes)) - ((kHeight + kGliderBox) / kGliderCell - 1)) *
                      kGliderCell;
        Pass p;
        p.flip_x = h & 1;
        p.flip_y = (h >> 1) & 1;
        if (d >= 0) {
            p.oy = -lead;
            p.ox = p.oy + d;
        } else {
            p.ox = -lead;
            p.oy = p.ox - d;
        }
        return p;
    }

    static constexpr int kMaxLaneDraws = 32;

    void Glider::start(uint32_t seed) {
        _seed     = seed;
        _draws    = 0;
        _phase    = 0;
        _handover = false;
        // The first glider starts just inside its entry edge.
        for (int i = 0; i < kMaxLaneDraws; i++) {
            _current = random_pass(0);
            if (handover_ok(_current, false, _current, _phase)) {
                break;
            }
        }
    }

    void Glider::begin_next_pass() {
        // Enter by as much as the current glider has left, so cells sweep across.
        const int out  = std::max(_current.ox + kGliderBox - kWidth, _current.oy + kGliderBox - kHeight);
        const int lead = kGliderBox - out;
        for (int i = 0; i < kMaxLaneDraws; i++) {
            _incoming = random_pass(lead);
            if (handover_ok(_current, true, _incoming, _phase)) {
                break;
            }
        }
        _handover = true;
    }

    void Glider::step() {
        if (++_phase == 4) {
            _phase = 0;
            advance(_current);
            if (_handover) {
                advance(_incoming);
            }
        }
        if (_handover && gone(_current)) {
            _current  = _incoming;
            _handover = false;
        }
        if (!_handover && leaving(_current)) {
            begin_next_pass();
        }
    }

    uint8_t Glider::draw(uint8_t* frame, bool set) const {
        uint8_t pages = 0;
        auto    put   = [&](int cx, int cy) {
            for (int y = cy; y < cy + kGliderCell; y++) {
                for (int x = cx; x < cx + kGliderCell; x++) {
                    uint8_t&      byte = frame[x + (y / 8) * kWidth];
                    const uint8_t bit  = static_cast<uint8_t>(1u << (y % 8));
                    byte               = set ? (byte | bit) : (byte & static_cast<uint8_t>(~bit));
                    pages |= static_cast<uint8_t>(1u << (y / 8));
                }
            }
        };
        for_each_cell(_current, _phase, put);
        if (_handover) {
            for_each_cell(_incoming, _phase, put);
        }
        return pages;
    }

    void Glider::render(uint8_t* frame) const {
        std::memset(frame, 0, kFrameBytes);
        draw(frame, true);
    }

    uint8_t Glider::step_in_frame(uint8_t* frame) {
        uint8_t pages = draw(frame, false);
        step();
        pages |= draw(frame, true);
        return pages;
    }

}  // namespace Screensaver
