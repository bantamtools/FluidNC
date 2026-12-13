// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "RateLimiter.h"

namespace Pairing {

void RateLimiter::Bucket::refill(uint64_t now, uint32_t burst, uint64_t periodMs) {
    if (now <= lastMs) {
        return;  // no time has passed (or the clock stepped back)
    }
    uint64_t add = (now - lastMs) / periodMs;
    if (tokens + add >= burst) {
        tokens = burst;
        lastMs = now;
    } else {
        tokens += static_cast<uint32_t>(add);
        lastMs += add * periodMs;
    }
}

bool RateLimiter::admit(uint32_t peer, uint64_t now) {
    if (!_globalInit) {
        _global.tokens = kGlobalBurst;
        _global.lastMs = now;
        _globalInit    = true;
    }
    Peer* p = nullptr;
    for (auto& e : _peers) {
        if (e.used && e.addr == peer) {
            p = &e;
            break;
        }
    }
    if (!p) {
        for (auto& e : _peers) {
            if (!e.used) {
                p = &e;
                break;
            }
            if (!p || e.seq < p->seq) {
                p = &e;
            }
        }
        // p is a free slot, or the least recently admitted or refused peer.
        p->used     = true;
        p->addr     = peer;
        p->b.tokens = kPeerBurst;
        p->b.lastMs = now;
    }
    p->seq = ++_seq;

    p->b.refill(now, kPeerBurst, kPeerRefillMs);
    _global.refill(now, kGlobalBurst, kGlobalRefillMs);
    if (p->b.tokens == 0 || _global.tokens == 0) {
        return false;
    }
    --p->b.tokens;
    --_global.tokens;
    return true;
}

}  // namespace Pairing
