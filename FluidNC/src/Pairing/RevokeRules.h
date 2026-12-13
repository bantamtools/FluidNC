// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// What an authorization change revokes (spec 4.7), as pure decisions.
// Host-tested in tests/RevokeRulesTest.cpp; no Arduino types. The device
// glue is WebUI/WSChannel.cpp (WSChannels::dropUnauthorized, run on the wifi
// task after a Service::onAuthChange listener raised its flag) and the issuer
// check ApiV2.cpp installs for queued API controls (ApiV2Rules::setIssuerCheck).
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Pairing {
namespace RevokeRules {

    struct Socket {
        uint8_t     num;       // the WebSocket server's client number
        std::string clientId;  // the client that signed its open; empty when opened in open mode
    };

    // The sockets to close, in the order given:
    //   while enforcing, every socket with no bound client (opened while the
    //   machine was open; it still receives broadcasts until closed);
    //   in either mode, every socket whose bound client is no longer paired
    //   (a forgotten device's sockets are closed, spec 4.7).
    // hasClient is never asked about an empty id.
    std::vector<uint8_t> socketsToClose(bool enforcing, const std::vector<Socket>& sockets,
                                        const std::function<bool(const std::string&)>& hasClient);

    // The open-mode PAGEID-less fallback socket after an auth change, given
    // the sockets left once socketsToClose's were closed. sweepCompleted is
    // false until every socket to close has been closed: the sweep allocates,
    // and at the heap floor it can throw part way (wifi_task retries it),
    // leaving a socket it meant to close still registered. In open mode, once
    // the sweep completed, the current fallback stays while its socket
    // survives, so an already-connected Studio keeps routing. Otherwise, and
    // always while enforcing, there is none: the caller of a PAGEID-less
    // request cannot be matched to a socket, so none is guessed, and the
    // client reconnects or names a PAGEID.
    std::optional<uint8_t> fallbackAfterChange(bool enforcing, bool sweepCompleted, std::optional<uint8_t> currentFallback,
                                               const std::vector<Socket>& surviving);

    // The pageid routeCommand takes, from a request's PAGEID argument:
    // `data` and `len` are the Arduino String's buffer and length (a decoded
    // NUL is part of the value; the buffer is null when the String's copy
    // failed to allocate). Absent: -1. While enforcing, all `len` bytes must
    // be 1 to 3 decimal digits naming 0-255; anything else, a NUL or a null
    // buffer gives kBadPageid, which routeCommand refuses (so "abc" or "1\0x"
    // never reads as a socket). In open mode the value reads as the core's
    // String::toInt() always read it: atol of the buffer, 0 when null.
    constexpr int kBadPageid = -2;
    int           pageidOf(bool present, const char* data, size_t len, bool enforcing);

    // Where a /command G-code or $ line goes (WSChannels::getWSChannel).
    // pageid is -1 when the request has no PAGEID. requestClientId is the
    // client that signed the request, empty when unsigned. boundIdOf(n) is
    // the bound client id of live socket n, or nullptr when there is none.
    //   While enforcing: only an explicit PAGEID in 0-255 naming a live
    //   socket bound to the signer; a refusal returns the fallback passed in
    //   (the caller passes none for a fallback no longer registered, so a
    //   stale one is dropped).
    //   In open mode: an explicit PAGEID names a socket (its low byte, as the
    //   map lookup always took it); with none, the fallback while live. The
    //   result, found or not, becomes the fallback.
    struct Route {
        std::optional<uint8_t> socket;    // the socket to use; nullopt is "no such channel"
        std::optional<uint8_t> fallback;  // the fallback afterwards
    };
    Route routeCommand(bool enforcing, int pageid, const std::string& requestClientId, std::optional<uint8_t> fallback,
                       const std::function<const std::string*(uint8_t)>& boundIdOf);

    // Whether a queued API control still runs at dequeue. admittedGen is the
    // auth generation read before the request's gate ran, so a transaction
    // that lands after that read always shows as a change. Unchanged: it
    // runs. Changed: it runs only while its issuer is still paired. The
    // caller passes issuerPresent false for an unsigned control (an empty
    // issuer, admitted in open mode).
    bool queuedControlMayRun(uint32_t admittedGen, uint32_t currentGen, bool issuerPresent);

    // Whether input a channel already holds may still run. A channel with no
    // bound client (telnet, or a WebSocket opened in open mode) stops running
    // its input, realtime bytes included, the moment the machine enforces:
    // the wifi task closes it later, and that pass can be delayed by a slow
    // request. boundClientId is empty for every telnet client.
    bool inputMayRun(bool enforcing, const std::string& boundClientId);

}  // namespace RevokeRules
}  // namespace Pairing
