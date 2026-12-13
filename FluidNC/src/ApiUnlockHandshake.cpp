// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "ApiUnlockHandshake.h"

namespace ApiUnlock {

uint32_t Handshake::open(uint32_t recordSeq) {
    _last = (_last + 1) & kSeqMask;
    if (_last == 0) {
        _last = 1;
    }
    _recordSeq.store(recordSeq, std::memory_order_relaxed);
    _unlocked.store(false, std::memory_order_relaxed);
    _word.store(pack(_last, Phase::Requested), std::memory_order_release);  // publishes the two above
    return _last;
}

void Handshake::withdraw(uint32_t seq) {
    uint32_t expect = pack(seq, Phase::Requested);
    _word.compare_exchange_strong(expect, pack(seq, Phase::Abandoned), std::memory_order_acq_rel);
}

bool Handshake::claim(uint32_t seq, uint32_t& recordSeq) {
    uint32_t expect = pack(seq, Phase::Requested);
    if (seq == 0 || seq > kSeqMask || !_word.compare_exchange_strong(expect, pack(seq, Phase::Claimed), std::memory_order_acq_rel)) {
        return false;
    }
    recordSeq = _recordSeq.load(std::memory_order_relaxed);  // ordered by the acquire above
    return true;
}

void Handshake::finish(uint32_t seq, bool unlocked) {
    if (_word.load(std::memory_order_acquire) != pack(seq, Phase::Claimed)) {
        return;  // not this caller's claim
    }
    _unlocked.store(unlocked, std::memory_order_relaxed);
    _word.store(pack(seq, Phase::Done), std::memory_order_release);  // publishes the result
}

Phase Handshake::phaseOf(uint32_t seq) const {
    const uint32_t w = _word.load(std::memory_order_acquire);
    return (w >> 8) == seq ? static_cast<Phase>(w & 0xFF) : Phase::Idle;
}

Handshake& instance() {
    static Handshake h;
    return h;
}

bool shouldUnlock(bool inAlarm, bool haveRecord, bool eligibleArmed, uint32_t recordSeqNow, uint32_t recordSeqAsked) {
    return inAlarm && haveRecord && eligibleArmed && recordSeqNow == recordSeqAsked;
}

}  // namespace ApiUnlock
