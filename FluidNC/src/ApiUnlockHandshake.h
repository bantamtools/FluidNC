// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The API start's post-cancel unlock (the unlock rule, ledger M50) runs on the
// protocol task (audit 2026-12-13 finding ). The start, on wifi_task, asks
// for it through one request object and waits a bounded time; the protocol
// task acts only on a request whose start is still waiting.
//
//   wifi_task:      open -> post apiUnlockEvent (checked) -> await
//                   (a failed post: withdraw, and the start replies 503)
//   protocol task:  claim -> re-check (shouldUnlock) -> alarm_unlock -> finish
//
// The sequence number and the phase share one atomic word, so every step is a
// compare-and-swap on both: a handler for an older request (abandoned, or
// withdrawn) never claims a newer one. The protocol task acts only after its
// claim (Requested -> Claimed) succeeded; await, on its timeout, moves
// Requested -> Abandoned. Exactly one of the two wins, so the machine never
// unlocks unless the start that asked for it is still waiting. A claim that
// won just before the timeout is waited out (ClaimedLate after a second bound).
//
// Pure: std::atomic only, no FreeRTOS. Host-tested in
// tests/ApiUnlockHandshakeTest.cpp (env:tests).
#include <atomic>
#include <cstdint>

namespace ApiUnlock {

enum class Phase : uint8_t { Idle = 0, Requested = 1, Claimed = 2, Done = 3, Abandoned = 4 };

enum class WaitResult : uint8_t {
    Done,         // the protocol task finished the request (unlocked or declined)
    Abandoned,    // nobody claimed it within the bound: it is withdrawn and can no longer act
    ClaimedLate,  // claimed before the bound, still not finished after the second bound
};

// The poll interval and the bounds of await (milliseconds).
constexpr uint32_t kPollMs    = 10;
constexpr uint32_t kTimeoutMs = 500;
constexpr uint32_t kLateMs    = 500;

// Sequence numbers are 24 bits and never 0.
constexpr uint32_t kSeqMask = 0xFFFFFFu;

class Handshake {
public:
    // wifi_task. A new request for the record `recordSeq` the start decided on (Requested).
    // Returns its sequence number, the event's argument. One request at a time: the caller
    // opens the next only after await or withdraw returned.
    uint32_t open(uint32_t recordSeq);

    // wifi_task, when the post failed: Requested -> Abandoned, so the request can never act.
    void withdraw(uint32_t seq);

    // Protocol task. Requested -> Claimed for exactly `seq`; false (nothing changed) when the
    // request was abandoned, withdrawn, already claimed, or is not the current one. On true,
    // recordSeq is the record the start decided on.
    bool claim(uint32_t seq, uint32_t& recordSeq);

    // Protocol task, after a successful claim: records the result, then Claimed -> Done.
    void finish(uint32_t seq, bool unlocked);

    // wifi_task. Polls every pollMs for Done, at most timeoutMs; sleep(ms) waits. On the bound
    // it moves Requested -> Abandoned (Abandoned). If the protocol task claimed it first, it
    // keeps polling, at most lateMs more, for Done (ClaimedLate if it never comes).
    template <class Sleep>
    WaitResult await(uint32_t seq, Sleep&& sleep, uint32_t pollMs = kPollMs, uint32_t timeoutMs = kTimeoutMs, uint32_t lateMs = kLateMs) {
        for (uint32_t waited = 0;; waited += pollMs) {
            if (phaseOf(seq) == Phase::Done) {
                return WaitResult::Done;
            }
            if (waited >= timeoutMs) {
                break;
            }
            sleep(pollMs);
        }
        uint32_t expect = pack(seq, Phase::Requested);
        if (_word.compare_exchange_strong(expect, pack(seq, Phase::Abandoned), std::memory_order_acq_rel)) {
            return WaitResult::Abandoned;
        }
        for (uint32_t waited = 0;; waited += pollMs) {
            if (phaseOf(seq) == Phase::Done) {
                return WaitResult::Done;
            }
            if (waited >= lateMs) {
                return WaitResult::ClaimedLate;
            }
            sleep(pollMs);
        }
    }

    // The result finish recorded (valid after await returned Done).
    bool unlocked() const { return _unlocked.load(std::memory_order_acquire); }

    // The current request's phase if it is `seq`'s, else Idle.
    Phase phaseOf(uint32_t seq) const;

    // An event run off the protocol task (the event queue is also pumped from other tasks)
    // parks its sequence number here; the protocol task takes it on its next pass.
    void     defer(uint32_t seq) { _deferred.store(seq, std::memory_order_release); }
    uint32_t takeDeferred() { return _deferred.exchange(0, std::memory_order_acq_rel); }

private:
    static uint32_t pack(uint32_t seq, Phase p) { return (seq << 8) | static_cast<uint32_t>(p); }

    std::atomic<uint32_t> _word { 0 };       // seq << 8 | phase
    std::atomic<uint32_t> _recordSeq { 0 };  // written before the word is published
    std::atomic<bool>     _unlocked { false };
    std::atomic<uint32_t> _deferred { 0 };
    uint32_t              _last = 0;  // wifi_task only: the last sequence number issued
};

// The one request object (wifi_task and the protocol task).
Handshake& instance();

// The protocol task's re-check before it unlocks: still in Alarm, and the most recent record is
// still the one the start decided on and still eligible with the unlock armed (snapshotStartRecord,
// read under the job-record lock).
bool shouldUnlock(bool inAlarm, bool haveRecord, bool eligibleArmed, uint32_t recordSeqNow, uint32_t recordSeqAsked);

}  // namespace ApiUnlock
