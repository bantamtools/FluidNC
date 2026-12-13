// Copyright (c) 2026 - Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in
// the LICENSE file.
//
// Bounded, incremental SSD1306 framebuffer flush ( D, design 2026-10-02
// section 5.3). Pure and host-testable: the I2C write is injected.
//
// The Bantam fork of the display library defines OLEDDISPLAY_REDUCE_MEMORY,
// so there is no back buffer (buffer_back) to diff against: before this, every
// flush sent the whole 1 KB frame in one ~13-17 ms transaction. Instead of a
// 1 KB back buffer, the flusher keeps a 32-bit hash of each page as last sent
// (32 B). A page whose hash differs, or that has never been sent, is dirty.
//
// One step() sends at most ONE dirty page: one command transaction (the
// rotating protective command group plus the page window) and one data
// transaction of the whole page. That caps each call at about 140 bytes,
// about 1.6 ms at 800 kHz, so a full frame takes 8 calls instead of one
// ~16 ms burst, and an unchanged page is not sent at all.
//
// Panel level (the screensaver's dimming): contrast (0x81), precharge (0xD9)
// and VCOM deselect (0xDB). setLevel() makes the next step's command
// transaction carry all three in place of that step's protective group; the
// rotation also re-sends them one register per step, so a level a glitch
// knocked out is restored like any other register.
//
// The frame source can change (the screensaver selects its own frame):
// invalidateAll() forgets every sent hash, so the next frame is sent whole.
//
// The refresh request stays pending until no dirty page remains. A failed
// write leaves its page dirty and the request pending; the caller retries on a
// later pass. There is no delay or retry loop inside a step. After
// kMaxFailStreak consecutive failed transactions, counted across calls, step()
// reports Disabled.
//
// request() may be called from any task. step() and needsRefresh() belong to
// the single flushing task (the core-0 poller, or a boot or reboot path that
// runs before it starts or after it is suspended).

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace oledflush {

// Returns >= 0 on success, < 0 on failure (the I2CBus::write convention).
using WriteFn = int (*)(void* ctx, const uint8_t* data, size_t len);

constexpr uint8_t kCommandControl = 0x00;  // Co=0, D/C#=0: a stream of command bytes
constexpr uint8_t kDataControl    = 0x40;  // Co=0, D/C#=1: a stream of GDDRAM bytes
constexpr uint8_t kColumnAddr     = 0x21;
constexpr uint8_t kPageAddr       = 0x22;
constexpr uint8_t kSetContrast    = 0x81;
constexpr uint8_t kSetPrecharge   = 0xD9;
constexpr uint8_t kSetVcomDetect  = 0xDB;

constexpr uint8_t kMaxPages        = 8;
constexpr uint8_t kMaxWidth        = 128;
constexpr size_t  kMaxGroupBytes   = 6;              // a level change; a rotation group is 1-3
constexpr size_t  kMaxCommandBytes = 1 + kMaxGroupBytes + 6;  // control + group + window
constexpr size_t  kMaxDataBytes    = 1 + kMaxWidth;  // control + one page
constexpr uint8_t kMaxFailStreak   = 4;              // 1 try + 3 retries, as sendCommand had
// Protective rotation: 8 addressing/scan groups, then contrast, precharge and
// VCOM deselect, one register per step.
constexpr uint8_t kRotationSteps   = 11;

// Panel brightness registers.
struct Level {
    uint8_t contrast;     // 0x81
    uint8_t precharge;    // 0xD9
    uint8_t vcom_detect;  // 0xDB
};
// The display library's init values for a 128x64 panel.
constexpr Level kDefaultLevel { 0xCF, 0xF1, 0x40 };

// The protective group for rotation step `step` (0..kRotationSteps-1), written
// to out (at least 3 bytes). Returns the number of bytes written.
size_t protectiveGroup(uint8_t step, const Level& level, uint8_t* out);

struct Geometry {
    const uint8_t* front;     // page-major framebuffer the drawers produce
    uint16_t       width;     // columns, at most kMaxWidth
    uint8_t        pages;     // height / 8, at most kMaxPages
    uint8_t        x_offset;  // (128 - width) / 2
};

// FNV-1a over one page's bytes.
uint32_t pageHash(const uint8_t* page, uint16_t width);

enum class Outcome : uint8_t {
    Idle,      // nothing requested: no I2C
    Done,      // the frame is on the panel; the request is cleared
    Partial,   // a page was sent; more dirty pages remain
    Failed,    // a write failed; its page stays dirty and the request pending
    Disabled,  // kMaxFailStreak consecutive failures: stop using the panel
};

class Flusher {
public:
    // A drawer finished a frame (OLEDDisplay::display()). Any task.
    void request() { _requested.store(true); }

    // True while a frame is requested or partly sent. Flushing task only.
    bool needsRefresh() const { return _pending || _requested.load(); }

    // True while a frame is partly sent (the caller skips its frame-rate
    // throttle for the remaining pages). Flushing task only.
    bool midFrame() const { return _mid_frame; }

    // Bit p set: page p differs from what was last sent (or was never sent).
    uint8_t dirtyPages(const Geometry& g) const;

    // Slow heal: marks the next page in rotation as unsent and requests a
    // flush, so one unchanged page is re-sent. The old full-frame flush
    // repainted the whole panel on every redraw, which also repaired any
    // GDDRAM glitch; called once a second, this re-covers the panel every 8 s
    // for about 1.6 ms a second. Flushing task only.
    void refreshOnePage(const Geometry& g) {
        _sent_valid &= static_cast<uint8_t>(~(1u << _heal_page));
        _heal_page = static_cast<uint8_t>((_heal_page + 1) % g.pages);
        request();
    }

    // Forgets what every page last sent was and requests a flush, so the next
    // frame is sent whole. For a change of frame source. Flushing task only.
    void invalidateAll() {
        _sent_valid = 0;
        request();
    }

    // Selects the panel level. A change is sent on the next step (in place of
    // that step's protective group) and requests a flush; the rotation keeps
    // re-sending the current level. Flushing task only.
    void setLevel(const Level& level) {
        if (level.contrast == _level.contrast && level.precharge == _level.precharge &&
            level.vcom_detect == _level.vcom_detect) {
            return;
        }
        _level         = level;
        _level_pending = true;
        request();
    }

    const Level& level() const { return _level; }
    bool         levelPending() const { return _level_pending; }

    // One bounded slice. Flushing task only.
    Outcome step(const Geometry& g, WriteFn write, void* ctx);

    uint8_t failStreak() const { return _fail_streak; }

private:
    Outcome fail();

    std::atomic<bool> _requested { false };
    bool              _pending     = false;
    bool              _mid_frame   = false;
    uint8_t           _reset_step  = 0;  // rotating protective command group
    uint8_t           _next_page   = 0;  // round-robin cursor
    uint8_t           _fail_streak = 0;
    uint8_t           _sent_valid  = 0;  // bit p: _sent_hash[p] is meaningful
    uint8_t           _heal_page   = 0;  // next page refreshOnePage() re-sends
    bool              _level_pending = false;  // _level not yet sent whole
    Level             _level         = kDefaultLevel;
    uint32_t          _sent_hash[kMaxPages] = {};
    uint8_t           _cmd[kMaxCommandBytes];
    uint8_t           _data[kMaxDataBytes];
};

}  // namespace oledflush
