// Copyright (c) 2026 - Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in
// the LICENSE file.

#include "OledBusy.h"

#include "TimeReached.h"

void OledBusy::ping(uint32_t now) {
    // Hot path: Stage2 steady state.
    if (_stage.load() == BusyStage::Stage2) {
        _count.fetch_add(1);
        _idle_deadline_ms.store(now + 3000);  // keep alive
        return;
    }

    if (_stage.load() == BusyStage::Off) {
        if (_count.load() == 0) {
            _start_ms.store(now);
        }
        _count.fetch_add(1);
        _idle_deadline_ms.store(now + 1500);
        return;
    }

    // Stage1: record activity.
    _count.fetch_add(1);
    _idle_deadline_ms.store(now + 1500);
}

void OledBusy::set(BusyReason reason, uint32_t now) {
    // Flag-only: the poller picks this up and draws.
    _reason.store(reason);
    _count.store(1);
    _stage_shown_ms.store(now);
    _start_ms.store(now);
    _idle_deadline_ms.store(now + 3000);
    _next_redraw_ms.store(0);  // force an immediate redraw
    _stage.store(BusyStage::Stage2);  // stage last: the poller acts on it
}

void OledBusy::clear(BusyReason reason, uint32_t now) {
    if (_stage.load() == BusyStage::Off) {
        return;
    }
    if (_reason.load() != reason) {
        return;
    }

    if (reason == BusyReason::FileUpload) {
        //  F1: the count is the streaming ping counter. set() leaves it at
        // 1, and a count still above 0 when the stage reads Off makes the
        // poller's evaluate() enter Stage1 / GcodeStreaming, which cannot exit
        // while the machine is in Run: a job started right after the upload
        // ran under the overlay. Zero it BEFORE the stage store (both atomic,
        // so the poller never sees Off with the stale count).
        _count.store(0);
        if (between_stores_hook) {
            between_stores_hook(this, hook_ctx);
        }
        // Dedicated cleanup flag (not _reason) avoids a race with set(),
        // which also writes _reason.
        _cleanup_pending.store(true);
        _stage.store(BusyStage::Off);
    } else {
        // Streaming: use the idle timeout for a graceful exit.
        uint32_t min_end = _stage_shown_ms.load() + 2000;
        _idle_deadline_ms.store(time_reached(now, min_end) ? now : min_end);
        _count.store(0);
    }
}

bool OledBusy::evaluate(uint32_t now, bool machine_running) {
    if (_stage.load() == BusyStage::Off) {
        // Enter Stage1 immediately on any external command.
        if (_count.load() > 0) {
            _reason.store(BusyReason::GcodeStreaming);
            _stage_shown_ms.store(now);
            _next_redraw_ms.store(0);  // force an immediate redraw
            _stage.store(BusyStage::Stage1);
        }
        return false;
    }

    // Stage1 -> Stage2 promotion.
    if (_stage.load() == BusyStage::Stage1) {
        uint32_t elapsed = now - _start_ms.load();
        if (elapsed >= 5000 && _count.load() > 1) {
            _stage_shown_ms.store(now);
            _stage.store(BusyStage::Stage2);
        }
    }

    // File uploads don't use the idle timeout; only clear() ends them.
    // Don't exit while the machine is still in Run: that avoids a garbled
    // display when show_all() renders with Run before the Idle report arrives.
    if (_reason.load() != BusyReason::FileUpload && !machine_running && time_reached(now, _idle_deadline_ms.load()) &&
        time_reached(now, _stage_shown_ms.load() + 1000)) {
        _count.store(0);
        _reason.store(BusyReason::None);
        _stage.store(BusyStage::Off);
        return true;
    }
    return false;
}

bool OledBusy::consumeCleanup() {
    if (!_cleanup_pending.load()) {
        return false;
    }
    _cleanup_pending.store(false);
    //  F1 belt: even if a reordered or late count store slipped past
    // clear(), it cannot re-arm Stage1 after the upload screen is gone.
    _count.store(0);
    // _reason is deliberately left alone. It means nothing while the stage is
    // Off (clear() returns early, and evaluate() sets it on Off -> Stage1),
    // and a new upload's set() can land between the poller's !busy() check
    // and this call: storing None here would then orphan that upload's
    // overlay (its clear(FileUpload) no longer matches, and the idle timeout
    // ends the overlay mid-upload).
    return true;
}

bool OledBusy::redrawDue(uint32_t now) {
    // 0 is the "redraw now" request from set() and the Stage1 entry. Test it
    // explicitly: a signed difference reads 0 as in the future once the clock
    // is past 2^31.
    const uint32_t next = _next_redraw_ms.load();
    if (next != 0 && !time_reached(now, next)) {
        return false;
    }
    const uint32_t following = now + 1000;
    _next_redraw_ms.store(following != 0 ? following : 1);  // never the force value
    return true;
}
