// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

#include <cstddef>
#include <cstdint>

// Realtime: act on the byte now.  Data: line content.  Drop: discard (resync
// after a queue loss).  Refused: a refused-frame marker (a NUL popped from a
// queue filled from outside): discard the partial line and deliver an empty
// line that carries error:11.
enum class IngressKind : uint8_t { Realtime, Data, Drop, Refused };

// Classifies incoming serial bytes as realtime, line data, or dropped (spec 4.5).
struct LineIngress {
    enum class Esc : uint8_t { None, Start, Seq };

    bool atLineStart  = true;       // spec 4.5
    bool dropping     = false;      // resynchronising after a queue loss
    bool lostPending  = false;      // one error:11 is owed (taken by the delivery path)
    bool emptyPending = false;      // lost byte was a terminator: deliver an empty error line next
    Esc  esc          = Esc::None;  // inside an escape sequence (ESC, then '[' or 'O', ...)

    // True when a byte for which is_realtime_command() holds would act now:
    // Ctrl-X always; any other only at line start, not while dropping, and not
    // inside an escape sequence.  Only then is the channel's realtimeOkay()
    // consulted, because on a line-editing channel it echoes.
    bool mayAct(uint8_t ch, bool isRealtimeCommand) const {
        return isRealtimeCommand && (ch == 0x18 || (atLineStart && !dropping && esc == Esc::None));
    }

    // Classifies one byte.  realtimeOkay(ch) is called only when mayAct() holds,
    // and may veto (the byte is then line data).  outside: the byte was popped
    // from a queue filled from outside (WebSocket, macros), where a NUL is a
    // refused-frame marker.
    template <class Okay>
    IngressKind classify(uint8_t ch, bool isRealtimeCommand, Okay&& realtimeOkay, bool outside) {
        if (outside && ch == 0) {
            return onRefusalMarker();
        }
        return decide(ch, mayAct(ch, isRealtimeCommand) && realtimeOkay(ch));
    }

    // actsAsRealtime: mayAct() held and realtimeOkay() agreed.
    IngressKind decide(uint8_t ch, bool actsAsRealtime);

    // lostTerminator: the byte whose queueing failed was CR or LF, so the line is
    // already over; no dropping starts, and an empty line owes the error instead.
    void onQueueLoss(bool lostTerminator = false);  // discard decision is the caller's
    bool takeEmptyPending();
    void reset();     // flushRx, end of an XModem transfer
    bool takeLost();  // returns lostPending and clears it

private:
    IngressKind onRefusalMarker();
};

// A WebSocket frame is acceptable when it is at most 512 bytes and holds no NUL.
bool wsFrameAcceptable(const uint8_t* data, size_t len);
// A /command text is acceptable when it is at most 254 bytes and holds no NUL.
bool commandTextAcceptable(const char* data, size_t len);
// An HTTP /command text is an [ESP...] command (run inline by the web server)
// only when, after optional leading spaces or tabs, it starts with "[ESP".
// "[ESP" later in the line ("$H [ESP]") does not count: such a line takes the
// G-code path to the protocol task ( HC-25).
bool isEspCommand(const char* data, size_t len);
