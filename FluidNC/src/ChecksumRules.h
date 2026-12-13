// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The [ESP222] / $SD/Checksum loop's periodic check (every 64 chunks), as a pure
// decision. No FreeRTOS or Arduino dependency: host-tested in
// tests/ChecksumRulesTest.cpp (env:tests).
//
// Over HTTP /command the handler runs on wifi_task. It must not pump realtime
// there: protocol_execute_realtime() runs Stepper::prep_buffer() and the
// suspend loop, which belong to the protocol task .

namespace ChecksumRules {

enum class Step {
    Pump,         // on the protocol task: pump realtime, then decide again with onProtocolTask=false
    Yield,        // carry on hashing after a yield
    StopBusy,     // the machine left Idle/Alarm: reply [CHECKSUM:ERR:BUSY]
    StopAborted,  // sys.abort: reply [CHECKSUM:ERR:ABORTED]
};

// onProtocolTask: protocol_on_protocol_task(), and realtime not yet pumped at this check.
// idleOrAlarm:    the command gate's state notion (!notIdleOrAlarm(): Idle, Alarm, ConfigAlarm).
// abort:          sys.abort.
// Abort wins over busy; both win over pumping.
Step step(bool onProtocolTask, bool idleOrAlarm, bool abort);

}  // namespace ChecksumRules
