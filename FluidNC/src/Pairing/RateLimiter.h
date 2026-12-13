// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The pairing route rate limiter (client pairing design, section 4; plan
// ruling 15): token buckets. Per peer (keyed by IPv4 address): a burst of 4,
// one token per 250 ms, over a table of 8 peers with the least recently
// admitted or refused evicted. Global: a burst of 8, one token per 125 ms.
// A new peer starts full. admit() consumes from both buckets only when both
// hold a token, so a refusal consumes nothing. Pure: time is injected
// (Pairing::nowMs()). No locking. Host-tested in tests/RateLimiterTest.cpp.
#include <array>
#include <cstddef>
#include <cstdint>

namespace Pairing {

constexpr uint32_t kPeerBurst = 4, kGlobalBurst = 8;
constexpr uint64_t kPeerRefillMs = 250, kGlobalRefillMs = 125;
constexpr size_t   kRatePeers = 8;

class RateLimiter {
public:
    bool admit(uint32_t peer, uint64_t now);

private:
    struct Bucket {
        uint32_t tokens = 0;
        uint64_t lastMs = 0;  // the refill reference; advances in whole periods
        void     refill(uint64_t now, uint32_t burst, uint64_t periodMs);
    };
    struct Peer {
        bool     used = false;
        uint32_t addr = 0;
        uint64_t seq    = 0;
        Bucket   b;
    };
    Bucket                       _global {kGlobalBurst, 0};
    bool                         _globalInit = false;
    uint64_t                     _seq        = 0;
    std::array<Peer, kRatePeers> _peers {};
};

}  // namespace Pairing
