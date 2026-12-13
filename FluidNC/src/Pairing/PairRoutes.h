// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The pairing route logic (client pairing design, sections 4 and 5; plan
// rulings 2-6, 10 and 15) over injected ports: it turns one request into flow
// transitions and at most one pairing record. Cheap checks run first (rate,
// method, body shape, decode, session or invite lookup, sequence); X25519,
// HKDF and the proofs run outside the flow lock; the record is added through
// the guarded addFromFlow. Pure and host-tested in tests/PairRoutesTest.cpp
// with a fake Ports. No Arduino types.
#include "FlowBook.h"
#include "PairCrypto.h"
#include "PairStore.h"
#include "RateLimiter.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace Pairing {
namespace PairRoutes {

using PairCrypto::Key32;
using PairCrypto::Nonce16;

class Ports {
public:
    virtual ~Ports() = default;
    virtual uint64_t nowMs()                      = 0;
    virtual void     random(uint8_t* p, size_t n) = 0;
    // X25519 with the device key; false on any error or an all-zero result.
    // (The routes check for an all-zero result again.)
    virtual bool        ecdh(const Key32& clientPub, Key32& shared) = 0;
    virtual Key32       devPub()                                    = 0;
    virtual std::string kid()                                       = 0;
    // fn runs under the flow lock; it must not call any other port.
    virtual void withBook(const std::function<void(FlowBook&)>& fn) = 0;
    // The guarded add. The precommit runs before any write and its non-Ok
    // result aborts with that Tx. The settle always runs exactly once, with
    // the final Tx (Refused when not idle, the precommit's Tx, Full,
    // StorageError, or Ok). Both run under the flow lock while the writer
    // lock is held across them. The precommit and settle may call nowMs().
    // `r` is the caller's record, passed by reference so no unwiped copy of
    // its key is left in a parameter: the caller wipes `r` after the call,
    // and the port must wipe any copy of the key it makes and does not keep
    // in the store.
    // The settle given Ok must neither throw nor allocate: on the device it
    // runs inside GuardedTx's noexcept commit-and-settle span, where a throw
    // calls std::terminate (an ESP32 reboot). The settles in PairRoutes.cpp
    // keep to noexcept CodeFlow::stored/failed and InviteBook::consume, and
    // nowMs(), which the settle calls, must therefore be noexcept in the
    // device Ports (Task 7: Pairing::nowMs is esp_timer_get_time() / 1000).
    virtual Tx addFromFlow(Record&& r, const std::function<Tx(FlowBook&)>& precommit, const std::function<void(FlowBook&, Tx)>& settle) = 0;
};

enum class Route { Start, Key, Finish, Cancel, Redeem };

struct Request {
    Route       route;
    // X-Bantam-Api is exactly "2" (ApiV2Rules::apiHeaderOk, the v2a mutation
    // rule): a custom header forces a browser CORS preflight, which the
    // firmware never answers, so a web page cannot send these requests.
    bool        apiHeader;
    bool        isPost;
    bool        plainBody;      // HttpRules::BodyKind::Plain
    long        contentLength;  // as declared by the client
    uint32_t    peer;           // IPv4 address
    const char* body;
    size_t      bodyLen;  // as received
};

struct Reply {
    int         status;
    std::string body;
};

// PROTOCOL 11.17 steps 1 and 2: the CSRF header, then the rate limit. True
// when the request may go on; otherwise `out` holds the reply (400 or 429).
// The device adapter calls it before it reads the body or any other header.
bool admit(bool apiHeader, uint32_t peer, Ports& ports, RateLimiter& rate, Reply& out);

// Steps 3 and 4 (shape, body) and the route, for a request admit() let
// through. Takes no limiter.
Reply route(const Request& req, Ports& ports);

// admit(req.apiHeader, req.peer, ...), then route().
Reply handle(const Request& req, Ports& ports, RateLimiter& rate);

}  // namespace PairRoutes
}  // namespace Pairing
