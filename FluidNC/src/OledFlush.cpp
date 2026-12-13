// Copyright (c) 2026 - Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in
// the LICENSE file.

#include "OledFlush.h"

#include <cstring>

namespace oledflush {

// The protective command groups, one per step, cycled to undo any register
// corruption on the panel (formerly sent one 2-byte transaction per command).
// Returns the number of bytes written to out.
size_t protectiveGroup(uint8_t step, const Level& level, uint8_t* out) {
    switch (step) {
        case 0:
            out[0] = 0x40;  // display start line = 0
            return 1;
        case 1:
            out[0] = 0x20;  // memory addressing mode...
            out[1] = 0x00;  // ...horizontal (required for the windowed writes)
            return 2;
        case 2:
            out[0] = 0x2E;  // deactivate scroll
            return 1;
        case 3:
            out[0] = 0xA1;  // segment remap = flipped (matches flipScreenVertically)
            return 1;
        case 4:
            out[0] = 0xC8;  // COM scan direction = flipped
            return 1;
        case 5:
            out[0] = 0xD3;  // display offset...
            out[1] = 0x00;  // ...= 0
            return 2;
        case 6:
            out[0] = kColumnAddr;  // full column range (overridden by the window that follows)
            out[1] = 0x00;
            out[2] = 0x7F;
            return 3;
        case 7:
            out[0] = kPageAddr;  // full page range (overridden by the window that follows)
            out[1] = 0x00;
            out[2] = 0x07;
            return 3;
        case 8:
            out[0] = kSetContrast;  // panel level, one register per step
            out[1] = level.contrast;
            return 2;
        case 9:
            out[0] = kSetPrecharge;
            out[1] = level.precharge;
            return 2;
        case 10:
        default:
            out[0] = kSetVcomDetect;
            out[1] = level.vcom_detect;
            return 2;
    }
}

namespace {

// The whole level, for a level change. Returns the number of bytes written.
size_t levelGroup(const Level& level, uint8_t* out) {
    out[0] = kSetContrast;
    out[1] = level.contrast;
    out[2] = kSetPrecharge;
    out[3] = level.precharge;
    out[4] = kSetVcomDetect;
    out[5] = level.vcom_detect;
    return 6;
}

}  // namespace

uint32_t pageHash(const uint8_t* page, uint16_t width) {
    uint32_t h = 2166136261u;
    for (uint16_t x = 0; x < width; ++x) {
        h ^= page[x];
        h *= 16777619u;
    }
    return h;
}

uint8_t Flusher::dirtyPages(const Geometry& g) const {
    uint8_t mask = 0;
    for (uint8_t p = 0; p < g.pages; ++p) {
        uint8_t bit = static_cast<uint8_t>(1u << p);
        if (!(_sent_valid & bit) || pageHash(g.front + p * g.width, g.width) != _sent_hash[p]) {
            mask |= bit;
        }
    }
    return mask;
}

Outcome Flusher::fail() {
    _mid_frame = false;
    if (++_fail_streak >= kMaxFailStreak) {
        _pending = false;
        return Outcome::Disabled;
    }
    return Outcome::Failed;  // _pending stays set; the page stays dirty
}

Outcome Flusher::step(const Geometry& g, WriteFn write, void* ctx) {
    // Consume new draw requests into the flusher-owned pending flag, so a
    // display() that lands during this step is never lost.
    if (_requested.exchange(false)) {
        _pending = true;
    }
    if (!_pending) {
        return Outcome::Idle;
    }

    uint8_t dirty = dirtyPages(g);

    // Command transaction: the protective group (or, after setLevel(), the
    // whole new level in its place), then the window if a page is dirty. One
    // transaction instead of up to nine 2-byte ones.
    size_t     n          = 0;
    const bool send_level = _level_pending;
    _cmd[n++]             = kCommandControl;
    n += send_level ? levelGroup(_level, &_cmd[n]) : protectiveGroup(_reset_step, _level, &_cmd[n]);

    // After a successful command transaction: the level is on the panel, or
    // the rotation moves on.
    auto commandSent = [&] {
        if (send_level) {
            _level_pending = false;
        } else {
            _reset_step = static_cast<uint8_t>((_reset_step + 1) % kRotationSteps);
        }
    };

    if (dirty == 0) {
        if (write(ctx, _cmd, n) < 0) {
            return fail();
        }
        commandSent();
        _fail_streak = 0;
        _pending     = false;
        _mid_frame   = false;
        return Outcome::Done;
    }

    // Round-robin from the cursor, so a page that changes every frame cannot
    // starve the others.
    uint8_t page = _next_page % g.pages;
    while (!(dirty & (1u << page))) {
        page = (page + 1) % g.pages;
    }

    _cmd[n++] = kColumnAddr;
    _cmd[n++] = g.x_offset;
    _cmd[n++] = static_cast<uint8_t>(g.x_offset + g.width - 1);
    _cmd[n++] = kPageAddr;
    _cmd[n++] = page;
    _cmd[n++] = page;
    if (write(ctx, _cmd, n) < 0) {
        return fail();
    }
    commandSent();

    // Data transaction: the whole page. Snapshot the bytes and hash the
    // snapshot, so the recorded hash is exactly what was sent even if a
    // drawer touches the framebuffer meanwhile.
    _data[0] = kDataControl;
    memcpy(&_data[1], g.front + static_cast<size_t>(page) * g.width, g.width);
    if (write(ctx, _data, static_cast<size_t>(g.width) + 1) < 0) {
        return fail();
    }
    _sent_hash[page] = pageHash(&_data[1], g.width);
    _sent_valid |= static_cast<uint8_t>(1u << page);

    _fail_streak = 0;
    _next_page   = (page + 1) % g.pages;
    if ((dirty & ~(1u << page)) == 0) {
        _pending   = false;
        _mid_frame = false;
        return Outcome::Done;
    }
    _mid_frame = true;
    return Outcome::Partial;
}

}  // namespace oledflush
