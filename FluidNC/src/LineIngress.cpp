// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "LineIngress.h"

#include <cstring>

IngressKind LineIngress::decide(uint8_t ch, bool actsAsRealtime) {
    const bool term = (ch == '\r' || ch == '\n');
    if (actsAsRealtime && ch == 0x18) {
        return IngressKind::Realtime;  // Ctrl-X anywhere, dropping or not
    }
    if (dropping) {
        if (term) {
            // The terminator completes an empty line (the editor was already
            // reset), which carries the owed error:11.
            dropping    = false;
            atLineStart = true;
            esc         = Esc::None;
            return IngressKind::Data;
        }
        return IngressKind::Drop;
    }
    if (esc != Esc::None) {
        // Inside an escape sequence every byte is line data and atLineStart keeps
        // the value it had before the ESC.  ESC '[' or ESC 'O' continue with
        // parameter bytes 0x30-0x3F; any other byte ends the sequence (a final
        // byte 0x40-0x7E, the second byte of a two-byte sequence, or one that
        // does not belong, which is still taken as data rather than acted on).
        if (esc == Esc::Start && (ch == '[' || ch == 'O')) {
            esc = Esc::Seq;
        } else if (!(esc == Esc::Seq && ch >= 0x30 && ch <= 0x3F)) {
            esc = Esc::None;
        }
        return IngressKind::Data;
    }
    if (actsAsRealtime) {
        return IngressKind::Realtime;
    }
    if (ch == 0x1B) {
        esc = Esc::Start;  // atLineStart unchanged
        return IngressKind::Data;
    }
    atLineStart = term;
    return IngressKind::Data;
}

IngressKind LineIngress::onRefusalMarker() {
    // The refused frame's empty line completes here, so the next byte starts a
    // line, unless a queue-loss resync is still waiting for its terminator.
    esc = Esc::None;
    if (!dropping) {
        atLineStart = true;
    }
    return IngressKind::Refused;
}

void LineIngress::onQueueLoss(bool lostTerminator) {
    lostPending = true;
    if (lostTerminator) {
        dropping     = false;
        emptyPending = true;
        atLineStart  = true;
    } else {
        dropping    = true;
        atLineStart = false;
    }
    esc = Esc::None;
}

bool LineIngress::takeEmptyPending() {
    bool r       = emptyPending;
    emptyPending = false;
    return r;
}

void LineIngress::reset() {
    atLineStart  = true;
    dropping     = false;
    lostPending  = false;
    emptyPending = false;
    esc          = Esc::None;
}

bool LineIngress::takeLost() {
    bool r      = lostPending;
    lostPending = false;
    return r;
}

bool wsFrameAcceptable(const uint8_t* data, size_t len) {
    if (len > 512) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        if (data[i] == 0) {
            return false;
        }
    }
    return true;
}

bool commandTextAcceptable(const char* data, size_t len) {
    if (len > 254) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        if (data[i] == '\0') {
            return false;
        }
    }
    return true;
}

bool isEspCommand(const char* data, size_t len) {
    size_t i = 0;
    while (i < len && (data[i] == ' ' || data[i] == '\t')) {
        ++i;
    }
    static const char prefix[] = "[ESP";
    const size_t      n        = sizeof(prefix) - 1;
    return len - i >= n && memcmp(data + i, prefix, n) == 0;
}
