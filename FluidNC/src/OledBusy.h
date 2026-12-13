// Copyright (c) 2026 - Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in
// the LICENSE file.
//
// The OLED busy-overlay state machine ("External command in progress",
// "Under external streaming control", the upload progress page). Pure and
// host-testable: the clock and the machine's Run state are passed in, and the
// drawing stays in OLED.cpp.
//
// Tasks (, design 2026-10-02 sections 5.1 and 5.2):
// - ping() runs on the protocol loop, once per external G-code line.
// - set()/clear() run on the WebServer task (v2 upload) or on the protocol
//   loop (XModem upload, while the poller is paused).
// - evaluate(), consumeCleanup() and redrawDue() run on the core-0 poller,
//   which is the only task that draws or flushes the OLED.
// Every field another task writes is atomic, so the stores in clear() are
// ordered: the count is zeroed before the stage reads Off.

#pragma once

#include <atomic>
#include <cstdint>

enum class BusyReason : uint8_t {
    None = 0,
    FileUpload,      // WiFi WebUI upload or USB xmodem
    GcodeStreaming,  // Auto-detected external gcode commands
};

enum class BusyStage : uint8_t {
    Off = 0,
    Stage1,  // Initial detection: "External Control"
    Stage2,  // Sustained activity confirmed
};

class OledBusy {
public:
    // Streaming detection: an external G-code line arrived (protocol loop).
    void ping(uint32_t now);

    // Explicit busy start and end for uploads (WebServer task or XModem).
    void set(BusyReason reason, uint32_t now);
    void clear(BusyReason reason, uint32_t now);

    // Stage transitions (poller). Returns true when the overlay has just been
    // exited, so the caller restores the normal screen. machine_running is
    // true while the machine reports Run; the streaming overlay does not exit
    // then.
    bool evaluate(uint32_t now, bool machine_running);

    // One-shot after clear(FileUpload) (poller). Returns true once, after
    // which the caller restores the normal screen. Also zeroes the streaming
    // count, so a late or reordered count can never re-arm Stage1.
    // Leaves the reason alone (see OledBusy.cpp).
    bool consumeCleanup();

    // 1 Hz throttle for the overlay's content redraw (poller).
    bool redrawDue(uint32_t now);

    BusyStage  stage() const { return _stage.load(); }
    BusyReason reason() const { return _reason.load(); }
    int        count() const { return _count.load(); }
    bool       busy() const { return _stage.load() != BusyStage::Off; }

    // Test seam: called inside clear(FileUpload) between the count store and
    // the stage store, so a host test can play the poller's evaluate() in the
    // window another core would see.
    void (*between_stores_hook)(OledBusy*, void*) = nullptr;
    void* hook_ctx                                = nullptr;

    // Test seam: forces the streaming count (cleanup belt test).
    void forceCountForTest(int n) { _count.store(n); }

private:
    std::atomic<BusyReason> _reason { BusyReason::None };
    std::atomic<BusyStage>  _stage { BusyStage::Off };
    std::atomic<int>        _count { 0 };
    std::atomic<uint32_t>   _idle_deadline_ms { 0 };
    std::atomic<uint32_t>   _stage_shown_ms { 0 };
    std::atomic<uint32_t>   _start_ms { 0 };        // first command in the current busy cycle
    std::atomic<uint32_t>   _next_redraw_ms { 0 };  // 0 forces an immediate redraw
    std::atomic<bool>       _cleanup_pending { false };
};
