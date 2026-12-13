// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The WebSocket's pure rules while the machine is enforcing: which frames a
// socket may send, how the open URI carries its signature, the open decision
// with authenticate injected, and the PAGEID binding check. Pure and
// host-tested in tests/WsRulesTest.cpp; no Arduino types. The device glue is
// WebUI/WSChannel.cpp, which applies all of these only while enforcing.
#include "Bts1.h"
#include "HttpRules.h"  // MacFn, AuthFn (Service::Auth, the enum only)

#include <cstddef>
#include <cstdint>
#include <string>

namespace Pairing {
namespace WsRules {

    // A frame accepted while enforcing (Global Constraints, as amended):
    //   the status poll '?', alone or followed by "\n" or "\r\n" (Studio
    //   appends '\n' to every WebSocket command; the line ending reaches the
    //   channel as an empty line, which acks "ok" exactly as USB does);
    //   one complete text line "$Report/Interval=<1-6 digits>", an optional
    //   '\r', then a required '\n', at most 32 bytes in all.
    // Every binary frame, empty frame, other byte or line, partial line and
    // embedded NUL is refused.
    bool acceptFrame(bool isBinary, const uint8_t* data, size_t len);

    // acceptFrame for a socket, while enforcing: a socket with no bound client
    // (opened in open mode, before a live switch to enforcing) is refused
    // every frame. Its channel may hold a partial line from open mode, which
    // an accepted "...\n" frame would otherwise complete and run.
    bool acceptFrameFrom(const std::string& boundId, bool isBinary, const uint8_t* data, size_t len);

    // The request path of a signed open, exactly "/?bts1=<client_id>.<ctr>.<mac>"
    // (Bts1::parseWsToken's strict form: 16 and 64 lowercase hex digits, a
    // plain decimal counter). No other argument, no repeat, no percent
    // encoding (every legal token byte is unreserved, so a client has no
    // reason to encode one), no fragment.
    bool parseOpenUri(const std::string& uri, Bts1::Header& out);

    // In open mode the signature is not checked, but an open that has the
    // signed shape is answered like "/" (CURRENT_ID/ACTIVE_ID), so Studio
    // opens the same way whatever the mode.
    bool openModeSendsIds(const std::string& uri);

    // The longest open URI the firmware ever needs: a signed open with a
    // 20-digit counter, "/?bts1=" + 16 + "." + 20 + "." + 64 bytes. Every
    // longer URI is neither "/" nor a signed open, so the device glue checks
    // the length before it copies the URI (finding 9).
    constexpr size_t kMaxOpenUri = 7 + 16 + 1 + 20 + 1 + 64;
    inline bool      openUriFits(size_t len) { return len <= kMaxOpenUri; }

    // Commits an accepted open's channel (finding 9). The steps run in order
    // and each may throw bad_alloc: insert into the socket map, publish to the
    // ID-line list, then register with allChannels, last because the poller
    // is the only other task that sees a channel and it sees it only there.
    // A throw undoes the steps already done, newest first, and propagates; the
    // undo steps must not throw. Until it returns the caller still owns the
    // channel, and frees it on the throw.
    template <class Insert, class Publish, class Register, class Unpublish, class Erase>
    void commitOpen(Insert insert, Publish publish, Register registration, Unpublish unpublish, Erase erase) {
        insert();
        try {
            publish();
            try {
                registration();
            } catch (...) {
                unpublish();
                throw;
            }
        } catch (...) {
            erase();
            throw;
        }
    }

    // What may be logged of an open URI: the path before any '?'. The bts1
    // token is never logged.
    std::string loggablePath(const std::string& uri);

    struct OpenOutcome {
        bool        allow = false;
        std::string clientId;  // when allowed
    };

    // Parse, then authenticate: the MAC over Bts1::wsOpenMessage(kid, bootId,
    // client_id, ctr), compared in constant time, and only then the shared
    // counter (authenticate's order). Refused without calling `auth` when the
    // URI does not parse or kid/bootId is not known yet.
    OpenOutcome decideOpen(const std::string& uri, const std::string& kid, const std::string& bootId, const HttpRules::AuthFn& auth);

    // A signed request may route lines onto a socket only when the socket was
    // opened by the same client. An empty id on either side never matches.
    bool boundTo(const std::string& socketClientId, const std::string& requestClientId);

}  // namespace WsRules
}  // namespace Pairing
