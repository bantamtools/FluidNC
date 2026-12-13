// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "CodeFlow.h"

#include "Bts1.h"

#include <utility>

namespace Pairing {

bool isTerminal(CodeState s) {
    switch (s) {
        case CodeState::Started:
        case CodeState::Keyed:
        case CodeState::Confirmed:
            return false;
        default:
            return true;
    }
}

namespace {
// The client id and kid: 16 hex characters each.
constexpr size_t kSettleIdLen = 16;

uint32_t secondsUp(uint64_t ms) {
    return static_cast<uint32_t>((ms + 999) / 1000);
}
}  // namespace

CodeFlow::~CodeFlow() {
    forget(_live);
    for (auto& r : _retained) {
        forget(r);
    }
}

void CodeFlow::forget(Slot& slot) noexcept {
    PairCrypto::secureZero(slot.s.K.data(), slot.s.K.size());
    slot.used     = false;
    slot.reserved = false;
}

void CodeFlow::dropStale(uint64_t now) noexcept {
    for (auto& r : _retained) {
        if (r.used && now >= r.s.deadlineMs) {
            forget(r);
        }
    }
}

// Applies every deadline that has passed: the window, then each retained
// session's forget time (so a stale one, not a fresh one, frees a slot),
// then the live session's state deadline (which expires it, retained from
// the deadline itself; a reserved session is exempt), then the forget times
// again for a live session that expired more than kRetainMs ago.
void CodeFlow::tick(uint64_t now) noexcept {
    if (_windowUntil != 0 && now >= _windowUntil) {
        _windowUntil = 0;
    }
    dropStale(now);
    if (_live.used && !_live.reserved && now >= _live.s.deadlineMs) {
        endLive(_live.s.deadlineMs, CodeState::Expired);
        dropStale(now);
    }
}

CodeFlow::Slot* CodeFlow::liveFor(const Nonce16& id) noexcept {
    return (_live.used && _live.s.id == id) ? &_live : nullptr;
}

void CodeFlow::retain(CodeSession&& s) noexcept {
    Slot* dst = nullptr;
    for (auto& r : _retained) {
        if (!r.used) {
            dst = &r;
            break;
        }
    }
    if (dst == nullptr) {
        // Full (ruling 17): drop the one closest to being forgotten.
        dst = &_retained[0];
        for (auto& r : _retained) {
            if (r.s.deadlineMs < dst->s.deadlineMs) {
                dst = &r;
            }
        }
        forget(*dst);
    }
    dst->s    = std::move(s);  // no allocation
    dst->used = true;
}

void CodeFlow::endLive(uint64_t at, CodeState state) noexcept {
    _live.s.state      = state;
    _live.s.deadlineMs = at + kRetainMs;
    _outcomePending    = true;
    _outcomeState      = state;
    _outcomeReason     = _live.s.reason;
    try {
        _outcomeName = _live.s.clientName;  // fits the capacity reserve() set for a reserved session
    } catch (...) {
        _outcomeName.clear();  // the OLED shows the outcome without the name
    }
    retain(std::move(_live.s));
    forget(_live);
}

bool CodeFlow::openWindow(uint64_t now) {
    tick(now);
    const bool wasOpen = _windowUntil != 0;
    _windowUntil       = now + kWindowMs;
    _started           = 0;
    return wasOpen;
}

void CodeFlow::closeWindow(uint64_t now) {
    tick(now);
    if (_live.used && !_live.reserved) {
        endLive(now, CodeState::Cancelled);
    }
    _windowUntil    = 0;
    _outcomePending = false;  // the OLED pressed it: nothing to report
}

bool CodeFlow::windowOpen(uint64_t now) {
    tick(now);
    return _windowUntil != 0;
}

uint64_t CodeFlow::windowUntil() const {
    return _windowUntil;
}

StartResult CodeFlow::canStart(uint64_t now) {
    tick(now);
    if (_windowUntil == 0) {
        return StartResult::Closed;
    }
    if (_live.used) {
        return StartResult::Busy;
    }
    if (_started >= kQuota) {
        return StartResult::Quota;
    }
    return StartResult::Ok;
}

StartResult CodeFlow::start(uint64_t now, const Nonce16& id, const Nonce16& devNonce, const std::string& name, const std::string& installId) {
    const StartResult can = canStart(now);
    if (can != StartResult::Ok) {
        return can;
    }
    // Staged first: the copies of the strings are the only allocations, so
    // a bad_alloc leaves the quota unspent and no session published (review
    // finding 14). The moves below do not allocate.
    CodeSession s;
    s.id         = id;
    s.state      = CodeState::Started;
    s.deadlineMs = now + kStartedMs;
    s.clientName = name;
    s.installId  = installId;
    s.devNonce   = devNonce;
    ++_started;
    _live.s    = std::move(s);
    _live.used = true;
    _outcomePending    = false;  // a new session supersedes the last result
    return StartResult::Ok;
}

const CodeSession* CodeFlow::find(uint64_t now, const Nonce16& id) {
    tick(now);
    if (Slot* l = liveFor(id)) {
        return &l->s;
    }
    for (auto& r : _retained) {
        if (r.used && r.s.id == id) {
            return &r.s;
        }
    }
    return nullptr;
}

bool CodeFlow::keyed(uint64_t now, const Nonce16& id, const Key32& clientPub, const Nonce16& clientNonce, const Key32& K, const std::string& sas) {
    tick(now);
    Slot* l = liveFor(id);
    if (l == nullptr || l->s.state != CodeState::Started) {
        return false;
    }
    l->s.keyed       = true;
    l->s.clientPub   = clientPub;
    l->s.clientNonce = clientNonce;
    l->s.K           = K;
    l->s.sas         = sas;
    l->s.state       = CodeState::Keyed;
    l->s.deadlineMs  = now + kKeyedMs;
    ++_keyedSeq;
    return true;
}

bool CodeFlow::confirm(uint64_t now, const Nonce16& id) {
    tick(now);
    return liveFor(id) != nullptr && confirm(now);
}

bool CodeFlow::reject(uint64_t now, const Nonce16& id) {
    tick(now);
    return liveFor(id) != nullptr && reject(now);
}

bool CodeFlow::confirm(uint64_t now) {
    tick(now);
    if (!_live.used || _live.s.state != CodeState::Keyed) {
        return false;
    }
    _live.s.state      = CodeState::Confirmed;
    _live.s.deadlineMs = now + kConfirmedMs;
    return true;
}

bool CodeFlow::reject(uint64_t now) {
    tick(now);
    if (!_live.used || _live.s.state != CodeState::Keyed) {
        return false;
    }
    endLive(now, CodeState::Rejected);
    return true;
}

bool CodeFlow::cancel(uint64_t now, const Nonce16& id) {
    tick(now);
    Slot* l = liveFor(id);
    if (l == nullptr || l->reserved || (l->s.state != CodeState::Keyed && l->s.state != CodeState::Confirmed)) {
        return false;
    }
    endLive(now, CodeState::Cancelled);
    return true;
}

bool CodeFlow::stillConfirmed(uint64_t now, const Nonce16& id) {
    tick(now);
    Slot* l = liveFor(id);
    return l != nullptr && l->s.state == CodeState::Confirmed;
}

bool CodeFlow::reserve(uint64_t now, const Nonce16& id) {
    tick(now);
    Slot* l = liveFor(id);
    if (l == nullptr || l->reserved || l->s.state != CodeState::Confirmed) {
        return false;
    }
    // Size what the settle writes now, while failing is still clean.
    try {
        l->s.clientId.reserve(kSettleIdLen);
        l->s.kid.reserve(kSettleIdLen);
        _outcomeName.reserve(l->s.clientName.size());
    } catch (...) {
        return false;
    }
    l->reserved = true;
    return true;
}

bool CodeFlow::stored(uint64_t now, const Nonce16& id, const std::string& clientId, const std::string& kid, const Key32& deviceProof) noexcept {
    tick(now);
    Slot* l = liveFor(id);
    if (l == nullptr || !l->reserved) {
        return false;
    }
    try {
        // Within the capacity reserve() set, so these do not allocate.
        l->s.clientId = clientId;
        l->s.kid      = kid;
    } catch (...) {
        // Unpin without allocating: settle as Failed (Storage).
        l->s.clientId.clear();
        l->s.kid.clear();
        l->s.reason = PairWire::FailReason::Storage;
        endLive(now, CodeState::Failed);
        return true;
    }
    l->s.deviceProof = deviceProof;
    endLive(now, CodeState::Stored);
    _windowUntil = 0;  // one device per window (ruling 8)
    return true;
}

bool CodeFlow::failed(uint64_t now, const Nonce16& id, PairWire::FailReason r) noexcept {
    tick(now);
    Slot* l = liveFor(id);
    if (l == nullptr || !l->reserved) {
        return false;
    }
    l->s.reason = r;
    endLive(now, CodeState::Failed);
    return true;
}

void CodeFlow::cancelAll(uint64_t now) {
    tick(now);
    if (_live.used && !_live.reserved) {
        endLive(now, CodeState::Cancelled);
    }
    _windowUntil = 0;
    _started     = 0;
}

void CodeFlow::eraseAll(uint64_t now) noexcept {
    tick(now);
    if (_live.used && !_live.reserved) {
        forget(_live);
    }
    for (auto& r : _retained) {
        if (r.used) {
            forget(r);
        }
    }
    _windowUntil    = 0;
    _started        = 0;
    _outcomePending = false;
    _outcomeName.clear();
}

CodeFlow::View CodeFlow::view(uint64_t now) {
    tick(now);
    View v {};
    v.windowOpen  = _windowUntil != 0;
    v.windowLeftS = v.windowOpen ? secondsUp(_windowUntil - now) : 0;
    v.live        = _live.used;
    v.state       = _live.used ? _live.s.state : CodeState::Started;
    if (_live.used) {
        v.sas        = _live.s.sas;
        v.clientName = _live.s.clientName;
        v.sessionId  = _live.s.id;
        // A reserved session can be past its deadline.
        v.stateLeftS = now < _live.s.deadlineMs ? secondsUp(_live.s.deadlineMs - now) : 0;
    }
    return v;
}

bool CodeFlow::takeOutcome(CodeState& state, PairWire::FailReason& reason, std::string& clientName) {
    if (!_outcomePending) {
        return false;
    }
    _outcomePending = false;
    state           = _outcomeState;
    reason          = _outcomeReason;
    clientName      = _outcomeName;
    return true;
}

bool CodeFlow::sameKeyBody(const CodeSession& s, const Key32& clientPub, const Nonce16& clientNonce) {
    // Both comparisons always run (no early exit between them).
    const bool pub   = Bts1::equalConstantTime(s.clientPub.data(), clientPub.data(), clientPub.size());
    const bool nonce = Bts1::equalConstantTime(s.clientNonce.data(), clientNonce.data(), clientNonce.size());
    return s.keyed & pub & nonce;
}

}  // namespace Pairing
