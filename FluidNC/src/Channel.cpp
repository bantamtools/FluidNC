// Copyright (c) 2021 -	Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Channel.h"
#include "Report.h"                 // report_gcode_modes
#include "Machine/MachineConfig.h"  // config
#include "Serial.h"                 // execute_realtime_command
#include "Limits.h"

void Channel::flushRx() {
    // The line being collected goes too, in the line editor as well on the
    // channels that have one (USB, UART, Bluetooth): a partial line must not
    // survive a reset (Ctrl-X) and prefix the next one.
    discardPartialLine();
    _ingress.reset();
    takeLineOverflow();  // the flag belongs to input this flush discards
    lockInput();  // ( Stage 2 / M4) no-op except WSChannel (wifi_task push vs this drain)
    while (_queue.size()) {
        _queue.pop();
    }
    unlockInput();
}

bool Channel::lineComplete(char* line, char ch) {
    // The objective here is to treat any of CR, LF, or CR-LF
    // as a single line ending.  When we see CR, we immediately
    // complete the line, setting a flag to say that the last
    // character was CR.  When we see LF, if the last character
    // was CR, we ignore the LF because the line has already
    // been completed, otherwise we complete the line.
    if (ch == '\n') {
        if (_lastWasCR) {
            _lastWasCR = false;
            return false;
        }
        // Return the complete line
        _line[_linelen] = '\0';
        strcpy(line, _line);
        _linelen = 0;
        if (_lineOverflowing) {
            _lineOverflow.store(true);
            _lineOverflowing = false;
        }
        return true;
    }
    _lastWasCR = ch == '\r';
    if (_lastWasCR) {
        // Return the complete line
        _line[_linelen] = '\0';
        strcpy(line, _line);
        _linelen = 0;
        if (_lineOverflowing) {
            _lineOverflow.store(true);
            _lineOverflowing = false;
        }
        return true;
    }
    if (ch == '\b') {
        // Simple editing for interactive input - backspace erases
        if (_linelen) {
            --_linelen;
        }
        return false;
    }
    if (_linelen < (Channel::maxLine - 1)) {
        _line[_linelen++] = ch;
    } else {
        // Drop the byte and remember; the line is refused whole at its terminator.
        _lineOverflowing = true;
    }
    return false;
}

uint32_t Channel::setReportInterval(uint32_t ms) {
    uint32_t actual = ms;
    if (actual) {
        actual = std::max(actual, uint32_t(250));
    }
    _reportInterval = actual;
    _nextReportTime = int32_t(xTaskGetTickCount());
    _lastTool       = 255;  // Force GCodeState report
    return actual;
}
static bool motionState() {
    return sys.state == State::Cycle || sys.state == State::Homing || sys.state == State::Jog;
}

void Channel::autoReportGCodeState() {
    // When moving, we suppress $G reports in which the only change is the motion mode
    // (e.g. G0/G1/G2/G3 changes) because rapid-fire motion mode changes are fairly common.
    // We would rather not issue a $G report after every GCode line.
    // Similarly, F and S values can change rapidly, especially in laser programs.
    // F and S values are also reported in ? status reports, so they will show up
    // at the chosen periodic rate there.
    if (motionState()) {
        // Force the compare to succeed if the only change is the motion mode
        _lastModal.motion = gc_state.modal.motion;
    }
    if (memcmp(&_lastModal, &gc_state.modal, sizeof(_lastModal)) || _lastTool != gc_state.tool ||
        (!motionState() && (_lastSpindleSpeed != gc_state.spindle_speed || _lastFeedRate != gc_state.feed_rate))) {
        report_gcode_modes(*this);
        memcpy(&_lastModal, &gc_state.modal, sizeof(_lastModal));
        _lastTool         = gc_state.tool;
        _lastSpindleSpeed = gc_state.spindle_speed;
        _lastFeedRate     = gc_state.feed_rate;
    }
/*    if (strncmp(_lastComment, gc_comment, maxLine)) {
        //log_info("Debug copying GCode Comment in Channel..." << gc_comment);
        report_gcode_comment(*this);
        strncpy(_lastComment, gc_comment, maxLine);
    } */
}
void Channel::autoReport() {
    if (_reportInterval) {
        auto limitState = limits_get_state();
        auto probeState = config->_probe->get_state();
        if (_reportWco || sys.state != _lastState || limitState != _lastLimits || probeState != _lastProbe ||
            (motionState() && (int32_t(xTaskGetTickCount()) - _nextReportTime) >= 0)) {
            if (_reportWco) {
                report_wco_counter = 0;
            }
            _reportWco  = false;
            _lastState  = sys.state;
            _lastLimits = limitState;
            _lastProbe  = probeState;

            _nextReportTime = xTaskGetTickCount() + _reportInterval;
            report_realtime_status(*this);
        }
        if (_reportNgc != CoordIndex::End) {
            report_ngc_coord(_reportNgc, *this);
            _reportNgc = CoordIndex::End;
        }
        autoReportGCodeState();
    }
}

Channel* Channel::pollLine(char* line) {
    handle();
    if (line && _ingress.takeEmptyPending()) {
        // A queue loss swallowed a terminator: refuse the line with an empty one.
        line[0] = '\0';
        _ingress.takeLost();
        _lineOverflow.store(true);
        return this;
    }
    while (1) {
        int ch;
        // ( Stage 2 / M4) size()+front()+pop() must be ONE critical section vs a
        // concurrent WSChannel::push on the wifi_task (deque realloc race). lockInput()
        // is a no-op for non-WS channels. Released before realtime/lineComplete below.
        bool got = false;
        lockInput();
        if (line && _queue.size()) {
            ch  = _queue.front();
            _queue.pop();
            got = true;
        }
        unlockInput();
        if (!got) {
            ch = read();
        }

        // ch will only be negative if read() was called and returned -1
        // The _queue path will return only nonnegative character values
        if (ch < 0) {
            break;
        }
        // A byte from read(), or from a queue filled by another task, has not been
        // classified yet.  Realtime bytes act only at line start (Ctrl-X always).
        // realtimeOkay() is asked only about a byte that would act: on a line
        // editing channel it echoes ("[Feedhold]" and the like).
        if (!got || _queueFromOutside) {
            IngressKind kind = _ingress.classify(
                uint8_t(ch), is_realtime_command(uint8_t(ch)), [this](uint8_t c) { return realtimeOkay(char(c)); }, got);
            if (kind == IngressKind::Realtime) {
                execute_realtime_command(static_cast<Cmd>(ch), *this);
                continue;
            }
            if (kind == IngressKind::Drop) {
                continue;
            }
            if (kind == IngressKind::Refused) {
                // A refused WebSocket frame's marker (WSChannel::push): drop the
                // partial line and refuse an empty one, one error:11 per frame,
                // in order.  Only popped when line is non-null.
                discardPartialLine();
                line[0] = '\0';
                _lineOverflow.store(true);
                return this;
            }
        }
        if (!line) {
            // If we are not able to handle a line we save the character
            // until later. ( Stage 2 / M4) lock vs a concurrent wifi_task push.
            // (review F1) never let a _queue.push() bad_alloc escape portENTER_CRITICAL
            // (would leak the spinlock with core-0 IRQs off -> hard hang).
            bool lost = false;
            lockInput();
            try {
                _queue.push(uint8_t(ch));
            } catch (...) {
                lost = true;
                try {
                    while (_queue.size()) {
                        _queue.pop();
                    }
                } catch (...) {}
            }
            unlockInput();
            if (lost) {
                // Bytes were lost: discard the partial line.  The rest of it is
                // dropped up to its terminator, which completes an empty line that
                // carries the one error:11.  If the lost byte was itself the
                // terminator, that empty line is delivered by the next pollLine.
                discardPartialLine();
                _ingress.onQueueLoss(ch == '\r' || ch == '\n');
            }
            continue;
        }
        if (lineComplete(line, ch)) {
            if (_ingress.takeLost()) {
                _lineOverflow.store(true);
            }
            return this;
        }
    }
    autoReport();
    return nullptr;
}

void Channel::ack(Error status) {
    if (status == Error::Ok) {
        log_to(*this, "ok");
        return;
    }
    // With verbose errors, the message text is displayed instead of the number.
    // Grbl 0.9 used to display the text, while Grbl 1.1 switched to the number.
    // Many senders support both formats.
    LogStream msg(*this, "error:");
    if (config->_verboseErrors) {
        msg << errorString(status);
    } else {
        msg << static_cast<int>(status);
    }
}
