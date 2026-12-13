// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

// The output queue's enqueue policy, kept free of FreeRTOS so the host tests
// run the same code as the firmware (Protocol.cpp enqueue_message is the only
// device caller; OutputQueueTest.cpp drives it against a fake queue).
//
// - A droppable line (every informational line: status reports, [MSG:...]
//   logs, command replies) gets no wait: on a full queue it is dropped.
// - A non-droppable line (the "ok"/"error:N" acks, and lines a caller marks
//   with send_line(..., /*droppable=*/false)) waits up to kAckWaitMs for the
//   drainer, then is dropped.
// - The output task is the sole drainer, so on that task nothing waits.
// - Every drop releases the message (the caller's discard) and is counted, so
//   a lost line is never silent: the count is in [ESP420].

#include <atomic>
#include <cstdint>

namespace OutputQueue {

constexpr uint32_t kAckWaitMs = 250;

inline uint32_t enqueueWaitMs(bool droppable, bool onDrainer) {
    return (droppable || onDrainer) ? 0 : kAckWaitMs;
}

// Port: bool send(const Msg&, uint32_t waitMs) queues the message, waiting up
// to waitMs for space, and returns whether it was queued; void discard(Msg&)
// releases a message that was not queued.
template <class Port, class Msg>
bool enqueue(Port& port, Msg& msg, bool droppable, bool onDrainer, std::atomic<uint32_t>& dropped) {
    if (port.send(msg, enqueueWaitMs(droppable, onDrainer))) {
        return true;
    }
    port.discard(msg);
    dropped.fetch_add(1, std::memory_order_relaxed);
    return false;
}

}  // namespace OutputQueue
