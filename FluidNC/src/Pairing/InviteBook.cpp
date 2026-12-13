// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "InviteBook.h"

#include "Bts1.h"
#include "PairCrypto.h"

namespace Pairing {

InviteBook::~InviteBook() {
    clear();
}

void InviteBook::forget(Slot& s) {
    PairCrypto::secureZero(s.token.data(), s.token.size());
    s.used     = false;
    s.reserved = false;
    s.hasBad   = false;
}

void InviteBook::prune(uint64_t now) {
    for (auto& s : _slots) {
        if (s.used && now >= s.expiresMs) {
            forget(s);
        }
    }
}

InviteBook::Slot* InviteBook::find(const InviteId& id) {
    for (auto& s : _slots) {
        if (s.used && Bts1::equalConstantTime(s.id.data(), id.data(), id.size())) {
            return &s;
        }
    }
    return nullptr;
}

InviteBook::Issue InviteBook::issue(uint64_t now, const InviteId& id, const Token& token) {
    prune(now);
    if (find(id)) {
        return Issue::Duplicate;
    }
    for (auto& s : _slots) {
        if (!s.used) {
            s           = Slot {};
            s.used      = true;
            s.id        = id;
            s.token     = token;
            s.expiresMs = now + kInviteMs;
            return Issue::Ok;
        }
    }
    return Issue::Full;
}

InviteBook::Lookup InviteBook::lookup(uint64_t now, const InviteId& id) {
    prune(now);
    Lookup r;
    Slot*  s = find(id);
    if (!s || s->reserved) {
        return r;
    }
    r.found        = true;
    r.token        = s->token;
    r.badMacRecent = s->hasBad && now >= s->badMs && now - s->badMs < kBadMacGapMs;
    return r;
}

void InviteBook::noteBadMac(uint64_t now, const InviteId& id) {
    prune(now);
    if (Slot* s = find(id)) {
        s->hasBad = true;
        s->badMs  = now;
    }
}

bool InviteBook::reserve(uint64_t now, const InviteId& id) {
    prune(now);
    Slot* s = find(id);
    if (!s || s->reserved) {
        return false;
    }
    s->reserved = true;
    return true;
}

bool InviteBook::stillReserved(uint64_t now, const InviteId& id) {
    prune(now);
    Slot* s = find(id);
    return s && s->reserved;
}

void InviteBook::consume(const InviteId& id) {
    if (Slot* s = find(id)) {
        forget(*s);
    }
}

void InviteBook::release(const InviteId& id) {
    if (Slot* s = find(id)) {
        s->reserved = false;
    }
}

void InviteBook::clear() {
    for (auto& s : _slots) {
        forget(s);
    }
}

size_t InviteBook::outstanding(uint64_t now) {
    prune(now);
    size_t n = 0;
    for (auto& s : _slots) {
        n += s.used ? 1 : 0;
    }
    return n;
}

}  // namespace Pairing
