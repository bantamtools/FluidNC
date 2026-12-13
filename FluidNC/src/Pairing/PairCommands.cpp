// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// The USB pairing commands. Every one is marked local-only, so it is refused
// from every channel except USB and UART. The pairing key is written only to
// the requesting channel's own output and never reaches a log call.
#if defined(ESP32) && ESP32

#    include "PairCommands.h"

#    include "FlowBook.h"
#    include "InviteBook.h"
#    include "PairInput.h"
#    include "PairWire.h"
#    include "PairingService.h"
#    include "SecureRandom.h"
#    include "../Channel.h"
#    include "../JobRecord.h"
#    include "../Logging.h"
#    include "../Machine/MachineConfig.h"
#    include "../Settings.h"

#    include <mbedtls/platform_util.h>  // mbedtls_platform_zeroize

#    include <cstring>
#    include <string>

namespace Pairing {
namespace {

    // One line to the requesting channel only; never a log call. False when
    // the channel took less than the whole line.
    bool writeLine(Channel& out, const char* line, size_t len) {
        size_t n = out.write(reinterpret_cast<const uint8_t*>(line), len);
        out.write('\n');
        return n == len;
    }
    void writeLine(Channel& out, const std::string& line) {
        writeLine(out, line.data(), line.size());
    }

    // Maps a failed Tx to a refusal message and an error code.
    Error txError(Tx t, Channel& out) {
        switch (t) {
            case Tx::Ok:
                return Error::Ok;
            case Tx::Refused:
                log_error_to(out, "Pairing changes are only allowed while the machine is idle.");
                return Error::IdleError;
            case Tx::Full:
                log_error_to(out, "Pairing store is full; forget a device first.");
                return Error::Overflow;
            case Tx::NotFound:
                log_error_to(out, "No paired device has that client id.");
                return Error::InvalidValue;
            case Tx::BadInput:
                log_error_to(out, "Pairing input was rejected.");
                return Error::InvalidValue;
            case Tx::StorageError:
            default:
                log_error_to(out, "Pairing storage error; try again.");
                return Error::NvsSetFailed;
        }
    }

    Error pairAdd(const char* value, WebUI::AuthenticationLevel, Channel& out, const JobRec::SlotClaim& claim) {
        std::string name, installId;
        // Checked before any secret is drawn or anything is written. An
        // empty kid means no usable device key: the record could never be
        // used to verify a signed request (11.3), so refuse, as $Pair/Invite does.
        const std::string kid = service().kid();
        switch (checkAdd(value, kid, name, installId)) {
            case AddCheck::Usage:
                log_error_to(out,
                             "Usage: $Pair/Add=<name>,<install_id>; name up to 32 bytes without , [ ], "
                             "install_id 1 to 36 characters of A-Z a-z 0-9 -");
                return Error::InvalidValue;
            case AddCheck::KeyNotReady:
                log_error_to(out, "Device key is not ready; no device was added.");
                return Error::NvsSetFailed;
            case AddCheck::Ok:
                break;
        }
        Record r;
        uint8_t id[8];
        fillSecureRandom(id, sizeof id);
        r.clientId = toHex(id, sizeof id);
        fillSecureRandom(r.key.data(), r.key.size());
        r.name      = name;
        r.installId = installId;

        // The reply line is built in one fixed buffer, appended piece by
        // piece, so the only copy of the key hex can be zeroised below.
        // 11 + 16 + 5 + 64 + 5 + 16 + 2 = 119 plus the terminator.
        char   line[160];
        size_t len = 0;
        auto   put = [&](const char* s, size_t n) {
            memcpy(line + len, s, n);
            len += n;
        };
        static const char hexd[] = "0123456789abcdef";
        put("[PAIR:client_id=", 16);
        put(r.clientId.data(), r.clientId.size());
        put(",key=", 5);
        for (uint8_t b : r.key) {
            char two[2] = { hexd[b >> 4], hexd[b & 15] };
            put(two, 2);
        }
        put(",kid=", 5);
        put(kid.data(), kid.size());
        put("]", 1);

        Tx t = service().add(r, claim);  // add takes its own copy of the record
        mbedtls_platform_zeroize(r.key.data(), r.key.size());
        mbedtls_platform_zeroize(id, sizeof id);
        Error e = txError(t, out);
        if (e == Error::Ok && !writeLine(out, line, len)) {
            log_error_to(out, "Pairing reply was not fully sent; forget this device and pair again.");
        }
        mbedtls_platform_zeroize(line, sizeof line);
        return e;
    }

    // Zeroes a secret buffer on every return path.
    struct Wipe {
        void*  p;
        size_t n;
        ~Wipe() { mbedtls_platform_zeroize(p, n); }
    };

    // $Pair/Invite: a one-use invite for Studio's QR code. The token and the
    // line holding it go to the requesting channel only, never a log call, and
    // are zeroised on every path.
    Error pairInvite(const char*, WebUI::AuthenticationLevel, Channel& out) {
        // A line read from a job's own file runs without a claim of its own: refuse while a job
        // owns the slot.
        if (!service().writeAllowedNow() || JobRec::instance().slotInfo().owner == JobRec::SlotOwner::Job) {
            log_error_to(out, "Pairing changes are only allowed while the machine is idle.");
            return Error::IdleError;
        }
        // kid() before withBook: a callback must not call a Service method.
        // An empty kid means no usable device key: the invite could never be
        // redeemed, so refuse before any secret is drawn.
        const std::string kid = service().kid();
        if (kid.empty()) {
            log_error_to(out, "Device key is not ready; no invite was issued.");
            return Error::NvsSetFailed;
        }
        InviteId id {};
        Token    token {};
        Wipe     wipeId { id.data(), id.size() };
        Wipe     wipeToken { token.data(), token.size() };

        InviteBook::Issue result = InviteBook::Issue::Duplicate;
        for (int attempt = 0; attempt < 3 && result == InviteBook::Issue::Duplicate; ++attempt) {
            fillSecureRandom(id.data(), id.size());
            fillSecureRandom(token.data(), token.size());  // a fresh token per draw
            service().withBook([&](FlowBook& b) { result = b.invites.issue(nowMs(), id, token); });
        }
        if (result == InviteBook::Issue::Full) {
            log_error_to(out, "Too many invites; wait or cancel one.");
            return Error::Overflow;
        }
        if (result != InviteBook::Issue::Ok) {
            log_error_to(out, "Could not issue an invite; try again.");
            return Error::Overflow;
        }
        std::string line = PairWire::inviteLine(id, token, kid);
        Wipe        wipeLine { &line[0], line.size() };
        if (!writeLine(out, line.data(), line.size())) {
            log_error_to(out, "Invite reply was not fully sent; cancel invites and try again.");
        }
        return Error::Ok;
    }

    Error pairCancelInvites(const char*, WebUI::AuthenticationLevel, Channel&) {
        service().clearFlows();
        return Error::Ok;
    }

    Error pairList(const char*, WebUI::AuthenticationLevel, Channel& out) {
        for (const auto& d : service().list()) {
            writeLine(out, "[PAIRED:" + d.clientId + "," + d.name + "]");
        }
        return Error::Ok;
    }

    Error pairStatus(const char*, WebUI::AuthenticationLevel, Channel& out) {
        auto        s   = service().status();
        std::string kid = service().kid();
        size_t      invites = 0;
        service().withBook([&](FlowBook& b) { invites = b.invites.outstanding(nowMs()); });
        // An empty kid (device key not ready) prints as "kid=".
        writeLine(out,
                  std::string("[PAIRING:mode=") + (s.mode == Mode::Open ? "open" : "enforcing") + ",devices=" + std::to_string(s.devices) +
                      ",kid=" + kid + ",invites=" + std::to_string(invites) + "]");
        return Error::Ok;
    }

    Error pairForget(const char* value, WebUI::AuthenticationLevel, Channel& out, const JobRec::SlotClaim& claim) {
        std::string id = value ? value : "";
        if (!validClientId(id)) {
            log_error_to(out, "Usage: $Pair/Forget=<client_id> (16 lowercase hex characters)");
            return Error::InvalidValue;
        }
        return txError(service().forget(id, claim), out);
    }

    Error pairForgetAll(const char*, WebUI::AuthenticationLevel, Channel& out, const JobRec::SlotClaim& claim) {
        return txError(service().forgetAll(claim), out);
    }

    Error pairAllowOpen(const char*, WebUI::AuthenticationLevel, Channel& out, const JobRec::SlotClaim& claim) {
        return txError(service().allowOpen(claim), out);
    }

}  // namespace

void registerCommands() {
    // anyState for the reads. The writes do not gate on state here: they run
    // under the dispatch claim, and the Service refuses them itself while a job
    // runs (Tx::Refused).
    (new UserCommand(nullptr, "Pair/Add", pairAdd, anyState))->setLocalOnly();
    (new UserCommand(nullptr, "Pair/List", pairList, anyState))->setLocalOnly();
    (new UserCommand(nullptr, "Pair/Forget", pairForget, anyState))->setLocalOnly();
    (new UserCommand(nullptr, "Pair/ForgetAll", pairForgetAll, anyState))->setLocalOnly();
    (new UserCommand(nullptr, "Pair/AllowOpen", pairAllowOpen, anyState))->setLocalOnly();
    (new UserCommand(nullptr, "Pair/Invite", pairInvite, anyState))->setLocalOnly();
    (new UserCommand(nullptr, "Pair/CancelInvites", pairCancelInvites, anyState))->setLocalOnly();
    (new UserCommand(nullptr, "Pair/Status", pairStatus, anyState))->setLocalOnly();
}

}  // namespace Pairing

#endif
