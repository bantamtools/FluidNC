// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The RAM-only invite book (client pairing design, section 5; plan rulings
// 10 and 11): at most 2 outstanding invites, each good for 600 s and one
// redeem. Pure: time is passed in as `now` (Pairing::nowMs()), and every
// call first prunes the invites that have expired (an invite expires when
// now >= its deadline) and zeroes their tokens. No locking here; the Service
// holds `_flows` around it. Host-tested in tests/InviteBookTest.cpp.
//
// Redeem protocol. reserve() takes an invite out of lookup() while the add
// runs outside `_flows`. The add path, under `_writer` and `_flows`, then
// calls stillReserved() (false once expired, cleared or never reserved) and,
// only if it is true and the NVS write succeeds, consume(). On any failure it
// calls release(). `_flows` is not held across the NVS write, so a concurrent
// prune during the write may remove an expired invite first; consume() is then
// a harmless no-op. `_writer` is held throughout, so clearFlows cannot land
// between the check and the consume: an invite is never reusable after a
// successful add, and the add itself is already stored.
#include <array>
#include <cstddef>
#include <cstdint>

namespace Pairing {

constexpr uint64_t kInviteMs = 600000, kBadMacGapMs = 1000;
constexpr size_t   kMaxInvites = 2;

using InviteId = std::array<uint8_t, 4>;
using Token    = std::array<uint8_t, 16>;

class InviteBook {
public:
    InviteBook() = default;
    ~InviteBook();
    InviteBook(const InviteBook&)            = delete;
    InviteBook& operator=(const InviteBook&) = delete;

    enum class Issue { Ok, Full, Duplicate };
    // An outstanding invite is unexpired, reserved or not.
    Issue issue(uint64_t now, const InviteId& id, const Token& token);

    struct Lookup {
        bool  found = false;  // false when unknown, expired or reserved
        Token token {};
        bool  badMacRecent = false;  // a bad mac was noted less than kBadMacGapMs ago
    };
    Lookup lookup(uint64_t now, const InviteId& id);

    // Bad macs never remove an invite; this only records the time. A steady
    // stream of bad macs therefore keeps that invite at 429 (lookup reports
    // badMacRecent), and a valid mac is never throttled (ruling 10).
    void noteBadMac(uint64_t now, const InviteId& id);

    // True only for an unexpired, unreserved invite.
    bool reserve(uint64_t now, const InviteId& id);
    // True while `id` is reserved and unexpired.
    bool stillReserved(uint64_t now, const InviteId& id);
    // Removes the invite (zeroing its token). release() un-reserves a
    // reserved invite and does nothing otherwise.
    void consume(const InviteId& id);
    void release(const InviteId& id);

    void   clear();
    size_t outstanding(uint64_t now);

private:
    struct Slot {
        bool     used     = false;
        bool     reserved = false;
        bool     hasBad   = false;
        InviteId id {};
        Token    token {};
        uint64_t expiresMs = 0;
        uint64_t badMs     = 0;
    };
    void  prune(uint64_t now);
    Slot* find(const InviteId& id);
    static void forget(Slot&);

    std::array<Slot, kMaxInvites> _slots {};
};

}  // namespace Pairing
