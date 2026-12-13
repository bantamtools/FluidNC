// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#include "PairRoutes.h"

#include "Bts1.h"
#include "PairWire.h"

#include <utility>

#ifndef ARDUINO
#    include <cassert>
#endif

namespace Pairing {
namespace PairRoutes {

using PairWire::errorBody;
using PairWire::FailReason;
using PairWire::failedBody;

namespace {

// A settle that returns false after a successful reserve is a logic error:
// the reservation would stay pinned. Host builds stop on it.
inline void mustSettle(bool settled) {
#ifndef ARDUINO
    assert(settled);
#endif
    (void)settled;
}

// Zeroes a secret on every return path.
struct Wipe {
    void*  p;
    size_t n;
    ~Wipe() { PairCrypto::secureZero(p, n); }
};

// Releases a reserved invite on every exit unless disarmed (by the settle).
struct ReleaseGuard {
    Ports&          ports;
    const InviteId& id;
    bool            armed = true;
    ~ReleaseGuard() {
        if (!armed) {
            return;
        }
        try {
            ports.withBook([this](FlowBook& b) { b.invites.release(id); });
        } catch (...) {
            // Nothing more can be done here; the invite expires on its own.
        }
    }
};

// Fails a reserved code session (Storage) on every exit once armed (by a
// successful reserve) unless disarmed (by the settle), so a throw from the
// port between the two never leaves the session pinned.
struct SettleGuard {
    Ports&         ports;
    const Nonce16& id;
    bool           armed = false;
    ~SettleGuard() {
        if (!armed) {
            return;
        }
        try {
            const uint64_t at = ports.nowMs();
            ports.withBook([this, at](FlowBook& b) { b.code.failed(at, id, FailReason::Storage); });
        } catch (...) {
            // Nothing more can be done here.
        }
    }
};

Reply err(int status, const char* code) {
    return { status, errorBody(code) };
}
Reply badRequest() {
    return err(400, "bad_request");
}

std::string hexOf(const uint8_t* p, size_t n) {
    return Bts1::toHex(p, n);
}

bool sameKey(const Key32& a, const Key32& b) {
    return Bts1::equalConstantTime(a.data(), b.data(), a.size());
}

// A reason for every non-Ok Tx: the unexpected ones are Storage.
FailReason reasonFor(Tx t) {
    FailReason r = PairWire::failReasonOf(t);
    return r == FailReason::None ? FailReason::Storage : r;
}

// A copy of what the routes need from a code session, taken under the lock.
struct Snapshot {
    bool        found = false;
    CodeState   state = CodeState::Started;
    bool        keyed = false;
    Key32       K {};
    std::string name, installId;
    FailReason  reason = FailReason::None;
    std::string clientId, kid;
    Key32       deviceProof {};
};

// Copies into `v` in place, so the caller's wipe of v.K stays valid.
void snapshot(const CodeSession* s, Snapshot& v) {
    v.found = s != nullptr;
    if (s == nullptr) {
        return;
    }
    v.state       = s->state;
    v.keyed       = s->keyed;
    v.K           = s->K;
    v.name        = s->clientName;
    v.installId   = s->installId;
    v.reason      = s->reason;
    v.clientId    = s->clientId;
    v.kid         = s->kid;
    v.deviceProof = s->deviceProof;
}

// What finish answers for a session once its proof, if it has a K, is good.
Reply stateReply(const Snapshot& v) {
    switch (v.state) {
        case CodeState::Stored:
            return { 200, PairWire::finishReply(v.clientId, v.kid, v.deviceProof) };
        case CodeState::Rejected:
            return err(409, "pair_rejected");
        case CodeState::Expired:
            return err(409, "pair_expired");
        case CodeState::Cancelled:
            return err(409, "pair_cancelled");
        case CodeState::Failed:
            return { 409, failedBody(v.reason) };
        default:
            return err(409, "pair_unconfirmed");  // Started, Keyed, Confirmed: keep polling
    }
}

Reply start(const PairWire::StartReq& q, Ports& ports) {
    // Eligibility first (Closed, Busy, Quota), before the nonces, the
    // commitment or the success reply, so a refused start allocates nothing
    // but its 409 (fix round 2). Then the reply is built before the session
    // is published and the quota spent, so an allocation failure there
    // leaves neither (review finding 14); answering it afterwards only moves
    // it. start() checks eligibility again when it publishes. The quota is
    // charged when the session is published, not when the reply is
    // delivered (11.15).
    uint64_t    now = ports.nowMs();
    StartResult r   = StartResult::Closed;
    ports.withBook([&](FlowBook& b) { r = b.code.canStart(now); });
    if (r == StartResult::Ok) {
        Nonce16 session, devNonce;
        ports.random(session.data(), session.size());
        ports.random(devNonce.data(), devNonce.size());
        const Key32 commit = PairCrypto::commit(ports.devPub(), devNonce);
        Reply       ok { 200, PairWire::startReply(session, commit) };
        now = ports.nowMs();
        ports.withBook([&](FlowBook& b) { r = b.code.start(now, session, devNonce, q.clientName, q.installId); });
        if (r == StartResult::Ok) {
            return ok;
        }
    }
    switch (r) {
        case StartResult::Busy:
            return err(409, "pair_busy");
        case StartResult::Quota:
            return err(409, "pair_quota");
        default:
            return err(409, "pair_closed");
    }
}

Reply key(const PairWire::KeyReq& q, Ports& ports) {
    const Key32 devPub = ports.devPub();

    enum class Step { Unknown, Replay, Sequence, Go } step = Step::Unknown;
    Nonce16     devNonce {};
    std::string name, installId;
    uint64_t    now = ports.nowMs();
    ports.withBook([&](FlowBook& b) {
        const CodeSession* s = b.code.find(now, q.session);
        if (s == nullptr) {
            step = Step::Unknown;
        } else if (CodeFlow::sameKeyBody(*s, q.clientPub, q.clientNonce)) {
            step     = Step::Replay;  // the stored reply, no crypto (ruling 2)
            devNonce = s->devNonce;
        } else if (s->state != CodeState::Started) {
            step = Step::Sequence;
        } else {
            step      = Step::Go;
            devNonce  = s->devNonce;
            name      = s->clientName;
            installId = s->installId;
        }
    });
    switch (step) {
        case Step::Unknown:
            return err(404, "pair_unknown_session");
        case Step::Replay:
            return { 200, PairWire::keyReply(devPub, devNonce) };
        case Step::Sequence:
            return err(409, "pair_sequence");
        case Step::Go:
            break;
    }

    // Outside the flow lock: X25519, T, the SAS and K.
    Key32 shared {};
    Wipe  wipeShared { shared.data(), shared.size() };
    if (!ports.ecdh(q.clientPub, shared) || PairCrypto::isAllZero(shared)) {
        return badRequest();  // ruling 5: the session stays Started
    }
    const auto        T   = PairCrypto::transcript("code", q.session, name, installId, q.clientPub, q.clientNonce, devPub, devNonce);
    const std::string sas = PairCrypto::sas(T);
    Key32             K   = PairCrypto::deriveK(shared, nullptr, 0, T);
    Wipe              wipeK { K.data(), K.size() };

    bool keyed = false, replay = false;
    now        = ports.nowMs();
    ports.withBook([&](FlowBook& b) {
        keyed = b.code.keyed(now, q.session, q.clientPub, q.clientNonce, K, sas);
        if (!keyed) {
            // An identical body accepted meanwhile still replays.
            const CodeSession* s = b.code.find(now, q.session);
            replay               = s != nullptr && CodeFlow::sameKeyBody(*s, q.clientPub, q.clientNonce);
        }
    });
    if (!keyed && !replay) {
        return err(409, "pair_sequence");
    }
    return { 200, PairWire::keyReply(devPub, devNonce) };
}

Reply finish(const PairWire::ProofReq& q, Ports& ports) {
    Snapshot v;
    Wipe     wipeK { v.K.data(), v.K.size() };
    uint64_t now = ports.nowMs();
    ports.withBook([&](FlowBook& b) { snapshot(b.code.find(now, q.session), v); });
    if (!v.found) {
        return err(404, "pair_unknown_session");
    }
    if (!v.keyed) {
        return stateReply(v);  // Started: pair_unconfirmed; otherwise the terminal code
    }

    // Outside the lock: the proof first, whatever the state (ruling 3).
    const std::string sessionHex = hexOf(q.session.data(), q.session.size());
    Key32             expected   = PairCrypto::finishProof(v.K, sessionHex);
    Wipe              wipeExpected { expected.data(), expected.size() };
    if (!sameKey(expected, q.proof)) {
        return err(401, "pair_bad_proof");
    }
    if (v.state != CodeState::Confirmed) {
        return stateReply(v);
    }

    // The add.
    std::array<uint8_t, 8> idBytes;
    ports.random(idBytes.data(), idBytes.size());
    const std::string clientId = hexOf(idBytes.data(), idBytes.size());
    const std::string kid      = ports.kid();
    const Key32       dp       = PairCrypto::deviceProof(v.K, sessionHex, clientId, kid);

    Record r;
    Wipe   wipeRecord { r.key.data(), r.key.size() };
    r.clientId  = clientId;
    r.key       = v.K;
    r.name      = v.name;
    r.installId = v.installId;

    bool        reserved = false;
    SettleGuard guard { ports, q.session };
    const Tx    t = ports.addFromFlow(
        std::move(r),
        [&](FlowBook& b) {
            // The precommit pins the live Confirmed session, so neither its
            // deadline nor a cancel can end it before the settle.
            reserved    = b.code.reserve(ports.nowMs(), q.session);
            guard.armed = reserved;
            return reserved ? Tx::Ok : Tx::NotFound;
        },
        [&](FlowBook& b, Tx result) {
            guard.armed       = false;  // settled here
            const uint64_t at = ports.nowMs();
            if (reserved) {
                // Settle on every outcome.
                if (result == Tx::Ok) {
                    mustSettle(b.code.stored(at, q.session, clientId, kid, dp));
                } else {
                    mustSettle(b.code.failed(at, q.session, reasonFor(result)));
                }
            } else if (result == Tx::Ok) {
                mustSettle(false);  // an Ok write never comes without the precommit
            } else if (result != Tx::NotFound) {
                // Refused before the precommit ran (not idle): fail the
                // session if it is still the live, unreserved Confirmed one.
                if (b.code.reserve(at, q.session)) {
                    mustSettle(b.code.failed(at, q.session, reasonFor(result)));
                }
            }
            // NotFound from the precommit: nothing was reserved.
        });
    (void)t;  // the session's state, settled above, says what happened

    // Reply from the session's state afterwards.
    now = ports.nowMs();
    ports.withBook([&](FlowBook& b) { snapshot(b.code.find(now, q.session), v); });
    if (!v.found) {
        return err(404, "pair_unknown_session");
    }
    return stateReply(v);
}

Reply cancel(const PairWire::ProofReq& q, Ports& ports) {
    enum class Step { Unknown, Done, Sequence, Check } step = Step::Unknown;
    Key32    K {};
    Wipe     wipeK { K.data(), K.size() };
    uint64_t now = ports.nowMs();
    ports.withBook([&](FlowBook& b) {
        const CodeSession* s = b.code.find(now, q.session);
        if (s == nullptr) {
            step = Step::Unknown;
        } else if (!s->keyed) {
            step = Step::Sequence;  // ruling 4: no K
        } else if (s->state == CodeState::Cancelled) {
            step = Step::Done;  // every time, without a proof check
        } else if (isTerminal(s->state)) {
            step = Step::Sequence;  // ended other than as Cancelled
        } else {
            step = Step::Check;
            K    = s->K;
        }
    });
    switch (step) {
        case Step::Unknown:
            return err(404, "pair_unknown_session");
        case Step::Done:
            return { 200, PairWire::emptyBody() };
        case Step::Sequence:
            return err(409, "pair_sequence");
        case Step::Check:
            break;
    }

    Key32 expected = PairCrypto::cancelProof(K, hexOf(q.session.data(), q.session.size()));
    Wipe  wipeExpected { expected.data(), expected.size() };
    if (!sameKey(expected, q.proof)) {
        return err(401, "pair_bad_proof");
    }

    bool done = false;
    now       = ports.nowMs();
    ports.withBook([&](FlowBook& b) {
        if (b.code.cancel(now, q.session)) {
            done = true;
        } else {
            // Cancelled meanwhile still answers 200. Reserved for a commit,
            // or ended otherwise, is pair_sequence.
            const CodeSession* s = b.code.find(now, q.session);
            done                 = s != nullptr && s->state == CodeState::Cancelled;
        }
    });
    if (!done) {
        return err(409, "pair_sequence");
    }
    return { 200, PairWire::emptyBody() };
}

Reply redeem(const PairWire::RedeemReq& q, Ports& ports) {
    const Key32       devPub = ports.devPub();
    const std::string kid    = ports.kid();

    // lookup() returns a copy of the token; it is zeroed on every path.
    InviteBook::Lookup lk;
    Wipe               wipeToken { lk.token.data(), lk.token.size() };
    uint64_t           now = ports.nowMs();
    ports.withBook([&](FlowBook& b) {
        auto found      = b.invites.lookup(now, q.inviteId);
        lk.found        = found.found;
        lk.token        = found.token;
        lk.badMacRecent = found.badMacRecent;
        PairCrypto::secureZero(found.token.data(), found.token.size());
    });
    if (!lk.found) {
        return err(404, "invite_unknown");
    }

    // Outside the lock: the mac.
    const auto tClient = PairCrypto::transcriptClient("invite", q.session, q.clientName, q.installId, q.clientPub, q.clientNonce);
    Key32      mac     = PairCrypto::inviteMac(lk.token.data(), tClient);
    Wipe       wipeMac { mac.data(), mac.size() };
    if (!sameKey(mac, q.mac)) {
        PairCrypto::secureZero(lk.token.data(), lk.token.size());
        now = ports.nowMs();
        ports.withBook([&](FlowBook& b) { b.invites.noteBadMac(now, q.inviteId); });
        return lk.badMacRecent ? err(429, "pair_rate") : err(401, "invite_bad_mac");
    }

    bool reserved = false;
    now           = ports.nowMs();
    ports.withBook([&](FlowBook& b) { reserved = b.invites.reserve(now, q.inviteId); });
    if (!reserved) {
        return err(404, "invite_unknown");
    }
    // From here until the add settles, any exit (a return or an exception)
    // releases the reservation, so the invite never stays reserved.
    ReleaseGuard guard { ports, q.inviteId };

    // Outside the lock: dev_nonce, T, X25519, K, client_id, device_proof.
    Nonce16 devNonce;
    ports.random(devNonce.data(), devNonce.size());
    const auto T = PairCrypto::transcript("invite", q.session, q.clientName, q.installId, q.clientPub, q.clientNonce, devPub, devNonce);
    Key32      shared {};
    Wipe       wipeShared { shared.data(), shared.size() };
    if (!ports.ecdh(q.clientPub, shared) || PairCrypto::isAllZero(shared)) {
        return badRequest();  // ruling 5: the guard releases the invite
    }
    Key32 K = PairCrypto::deriveK(shared, lk.token.data(), lk.token.size(), T);
    Wipe  wipeK { K.data(), K.size() };
    PairCrypto::secureZero(shared.data(), shared.size());
    PairCrypto::secureZero(lk.token.data(), lk.token.size());

    std::array<uint8_t, 8> idBytes;
    ports.random(idBytes.data(), idBytes.size());
    const std::string clientId = hexOf(idBytes.data(), idBytes.size());
    const Key32       dp       = PairCrypto::deviceProof(K, hexOf(q.session.data(), q.session.size()), clientId, kid);

    Record r;
    Wipe   wipeRecord { r.key.data(), r.key.size() };
    r.clientId  = clientId;
    r.key       = K;
    r.name      = q.clientName;
    r.installId = q.installId;

    const Tx t = ports.addFromFlow(
        std::move(r),
        [&](FlowBook& b) { return b.invites.stillReserved(ports.nowMs(), q.inviteId) ? Tx::Ok : Tx::NotFound; },
        [&](FlowBook& b, Tx result) {
            guard.armed = false;  // the settle consumes or releases
            if (result == Tx::Ok) {
                b.invites.consume(q.inviteId);
            } else {
                b.invites.release(q.inviteId);
            }
        });
    switch (t) {
        case Tx::Ok:
            return { 200, PairWire::redeemReply(devPub, devNonce, clientId, kid, dp) };
        case Tx::NotFound:
            return err(404, "invite_unknown");
        default:
            return { 409, failedBody(reasonFor(t)) };  // BadInput and any other: storage
    }
}

}  // namespace

bool admit(bool apiHeader, uint32_t peer, Ports& ports, RateLimiter& rate, Reply& out) {
    // The CSRF header first: pure, O(1), no flow state. A request without it
    // never reaches the limiter, so a header-less flood (a web page, which
    // cannot send the header) consumes no tokens and cannot lock out a
    // compliant client behind the same address.
    if (!apiHeader) {
        out = badRequest();
        return false;
    }
    if (!rate.admit(peer, ports.nowMs())) {
        out = err(429, "pair_rate");
        return false;
    }
    return true;
}

Reply handle(const Request& req, Ports& ports, RateLimiter& rate) {
    Reply out { 0, "" };
    if (!admit(req.apiHeader, req.peer, ports, rate, out)) {
        return out;
    }
    return route(req, ports);
}

Reply route(const Request& req, Ports& ports) {
    if (!req.isPost || !req.plainBody || req.contentLength < 0 || req.contentLength > (long)PairWire::kMaxBody ||
        req.bodyLen != (size_t)req.contentLength || (req.body == nullptr && req.bodyLen != 0)) {
        return badRequest();
    }
    const char* body = req.body == nullptr ? "" : req.body;
    switch (req.route) {
        case Route::Start: {
            PairWire::StartReq q;
            return PairWire::decodeStart(body, req.bodyLen, q) ? start(q, ports) : badRequest();
        }
        case Route::Key: {
            PairWire::KeyReq q;
            return PairWire::decodeKey(body, req.bodyLen, q) ? key(q, ports) : badRequest();
        }
        case Route::Finish: {
            PairWire::ProofReq q;
            return PairWire::decodeProof(body, req.bodyLen, q) ? finish(q, ports) : badRequest();
        }
        case Route::Cancel: {
            PairWire::ProofReq q;
            return PairWire::decodeProof(body, req.bodyLen, q) ? cancel(q, ports) : badRequest();
        }
        case Route::Redeem: {
            PairWire::RedeemReq q;
            return PairWire::decodeRedeem(body, req.bodyLen, q) ? redeem(q, ports) : badRequest();
        }
    }
    return badRequest();
}

}  // namespace PairRoutes
}  // namespace Pairing
