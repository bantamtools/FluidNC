// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

// The output queue's enqueue policy, kept free of FreeRTOS so the host tests
// run the same code as the firmware (Protocol.cpp enqueue_message is the only
// device caller; OutputQueueTest.cpp drives it against a fake queue).
//
// - A droppable line (every informational line: status reports, [MSG:...]
//   logs, command replies outside a reply hold) gets no wait: on a full
//   queue it is dropped.
// - A non-droppable line (the "ok"/"error:N" acks, and lines a caller marks
//   with send_line(..., /*droppable=*/false)) waits up to kAckWaitMs for the
//   drainer, then is dropped.
// - The output task is the sole drainer, so on that task nothing waits.
// - Every drop releases the message (the caller's discard) and is counted, so
//   a lost line is never silent: the count is in [ESP420].
// - A reply hold (ReplyHold, set on the requesting channel by a command whose
//   reply a host parses, e.g. $SD/ListMenu) makes that channel's lines wait
//   like an ack instead of dropping, so a burst longer than the queue is paced
//   by the drainer rather than cut. The first line that still cannot be queued
//   ends the hold for the rest of that reply (it is already incomplete), so a
//   host that stops reading costs one bounded wait per reply, not one per line.
//   Lines to other channels (broadcasts, logs, status to allChannels), and
//   lines another task sends to the held channel (the poller's status
//   reports), are unaffected and stay droppable.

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

// A command reply in progress on one channel (Channel::replyHold()), held for
// the length of the handler with ReplyHold::Scope. Only lines that the task
// running the handler sends are held: another task's line to the same channel
// (the poller's status report or auto-report) stays droppable, so a slow host
// can never make the poller wait. Read by every task that sends to the
// channel, hence atomic. `owner` is an opaque task token (Protocol.cpp: the
// FreeRTOS task handle; tests: any distinct pointer); nullptr means no hold
// (replyHoldOwner: the machine is not Idle or Alarm).
//
// One task owns the hold at a time: a Scope opened by another task while the
// channel is held is a no-op (it takes nothing over and keeps nothing alive).
// The same task may nest Scopes; the hold ends with its outermost one.
class ReplyHold {
public:
    // Lines that `sender` sends to the channel are held (non-droppable) now.
    bool holding(const void* sender) const {
        return sender && !_gaveUp.load(std::memory_order_acquire) && _owner.load(std::memory_order_acquire) == sender;
    }
    // A held line could not be queued within its wait during this reply.
    bool gaveUp() const { return _gaveUp.load(std::memory_order_acquire); }
    void giveUp() { _gaveUp.store(true, std::memory_order_release); }

    class Scope {
    public:
        Scope(ReplyHold& h, const void* owner) : _h(h) {
            if (!owner) {
                return;  // no hold
            }
            const void* expected = nullptr;
            if (_h._owner.compare_exchange_strong(expected, owner, std::memory_order_acq_rel)) {
                // A new reply: only the owner reads these until it releases.
                _h._gaveUp.store(false, std::memory_order_release);  // a new reply starts whole
                _h._depth.store(1, std::memory_order_release);
                _active = true;
            } else if (expected == owner) {
                _h._depth.fetch_add(1, std::memory_order_acq_rel);  // nested, same task
                _active = true;
            }
            // else: another task holds this channel; this Scope does nothing.
        }
        ~Scope() {
            if (_active && _h._depth.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                _h._owner.store(nullptr, std::memory_order_release);
            }
        }
        // This reply's held line could not be queued (false for a no-op Scope).
        bool gaveUp() const { return _active && _h.gaveUp(); }
        Scope(const Scope&)            = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        ReplyHold& _h;
        bool       _active = false;
    };

private:
    std::atomic<uint32_t>    _depth { 0 };  // the owner's nesting; touched only by the owner
    std::atomic<bool>        _gaveUp { false };
    std::atomic<const void*> _owner { nullptr };
};

// The owner a handler passes to its Scope: its own task token while the
// machine is Idle or Alarm, else nullptr (no hold).
inline const void* replyHoldOwner(bool idleOrAlarm, const void* sender) {
    return idleOrAlarm ? sender : nullptr;
}

// How long a held $SD/ListMenu reply may run: under the host's 10 s listing
// timeout, so the firmware's error:90 reaches the host first.
constexpr uint32_t kHeldReplyBudgetMs = 7000;

// The reply that started at `startedMs` has used up its budget at `nowMs`.
inline bool replyOverBudget(uint32_t startedMs, uint32_t nowMs) {
    return nowMs - startedMs > kHeldReplyBudgetMs;  // unsigned: survives millis() wrap
}

// enqueue() for a line addressed to a channel that may hold a reply. `hold`
// is that channel's ReplyHold, or nullptr when the caller chose the
// droppability itself; `sender` is the sending task's token.
template <class Port, class Msg>
bool enqueueLine(Port&                  port,
                 Msg&                   msg,
                 bool                   droppable,
                 ReplyHold*             hold,
                 const void*            sender,
                 bool                   onDrainer,
                 std::atomic<uint32_t>& dropped) {
    const bool held = hold && hold->holding(sender);
    const bool sent = enqueue(port, msg, droppable && !held, onDrainer, dropped);
    if (held && !sent) {
        hold->giveUp();  // the reply is already incomplete: do not wait again for it
    }
    return sent;
}

}  // namespace OutputQueue
