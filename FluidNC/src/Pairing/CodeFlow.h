// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The pairing code-flow state machine (client pairing design, section 4, and
// the plan's rulings 2-4, 8, 9, 11 and 17): the 120 s window with its quota
// of 4 starts, at most one live session, the per-state deadlines and the 60 s
// retention of terminal sessions. Pure: time is passed in as `now`
// (milliseconds from Pairing::nowMs() on the device), and every method first
// applies each deadline that has passed (a deadline applies when
// now >= deadlineMs). No locking here; the Service holds `_flows` around it.
// Host-tested in tests/CodeFlowTest.cpp. No Arduino types.
#include "PairCrypto.h"
#include "PairWire.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace Pairing {

using PairCrypto::Key32;
using PairCrypto::Nonce16;

constexpr uint64_t kWindowMs = 120000, kStartedMs = 15000, kKeyedMs = 60000, kConfirmedMs = 60000, kRetainMs = 60000;
constexpr int      kQuota     = 4;
constexpr size_t   kRetainMax = 8;

enum class CodeState : uint8_t { Started, Keyed, Confirmed, Stored, Rejected, Expired, Cancelled, Failed };

bool isTerminal(CodeState);

struct CodeSession {
    Nonce16   id;
    CodeState state;
    // For a live session, the state's deadline. For a terminal one, when the
    // session is forgotten.
    uint64_t    deadlineMs;
    std::string clientName, installId;
    Nonce16     devNonce;
    bool        keyed = false;
    Key32       clientPub {};
    Nonce16     clientNonce {};
    Key32       K {};
    std::string sas;
    PairWire::FailReason reason = PairWire::FailReason::None;
    std::string          clientId, kid;
    Key32                deviceProof {};
};

enum class StartResult { Ok, Closed, Busy, Quota };

class CodeFlow {
public:
    CodeFlow() = default;
    ~CodeFlow();
    CodeFlow(const CodeFlow&)            = delete;
    CodeFlow& operator=(const CodeFlow&) = delete;

    // The window. openWindow opens it, or restarts it (deadline and quota)
    // when it is open, and returns true when it was already open. It never
    // touches a live session (ruling 8).
    bool openWindow(uint64_t now);
    // The OLED "Cancel pairing": a live session becomes Cancelled (unless it
    // is reserved, which settles through stored or failed), the window
    // closes, and the outcome is marked as seen.
    void     closeWindow(uint64_t now);
    bool     windowOpen(uint64_t now);
    uint64_t windowUntil() const;  // 0 when closed (as of the last call that took `now`)

    // Checks Closed, then Busy (a live session exists), then Quota. The
    // caller guarantees each id is fresh (16 bytes from fillSecureRandom);
    // the flow does not check it against retained sessions.
    // start's eligibility check alone (Closed, Busy, Quota or Ok), changing
    // nothing but applying deadlines. The start route asks it before it
    // builds its success reply, so a refused start allocates no reply.
    StartResult canStart(uint64_t now);
    StartResult start(uint64_t now, const Nonce16& id, const Nonce16& devNonce, const std::string& name, const std::string& installId);
    // The live session or a retained one; nullptr when unknown. The pointer
    // is valid until the next non-const call.
    const CodeSession* find(uint64_t now, const Nonce16& id);
    // Started to Keyed; false with no change when the session is not the live
    // Started one.
    bool keyed(uint64_t now, const Nonce16& id, const Key32& clientPub, const Nonce16& clientNonce, const Key32& K, const std::string& sas);

    // The machine's buttons, on the live session, only when it is Keyed.
    // The OLED uses the id forms: they act only when the live session is
    // `id`, the one whose code was shown (View::sessionId), so a press on a
    // stale screen can never confirm a session whose code was not shown.
    // The id-less forms remain for the tests.
    bool confirm(uint64_t now, const Nonce16& id);
    bool reject(uint64_t now, const Nonce16& id);
    bool confirm(uint64_t now);
    bool reject(uint64_t now);
    // How many sessions have entered Keyed (wraps). Published lock-free by
    // the Service after every withBook (noteWindow), so the OLED can show a
    // code that arrived while the pair screen was not current.
    uint32_t keyedSeq() const { return _keyedSeq; }
    // The client's cancel: Keyed or Confirmed to Cancelled. Refused (false)
    // while the session is reserved for a commit.
    bool cancel(uint64_t now, const Nonce16& id);

    // The add. True while `id` is the live Confirmed session (reserved or
    // not). A read-only check; the add path uses reserve.
    bool stillConfirmed(uint64_t now, const Nonce16& id);
    // The add path's precommit call, under `_writer` and `_flows`. Succeeds
    // only for the live, Confirmed, not yet reserved session `id`, and marks
    // it as committing. While it is committing nothing else ends it: its
    // deadline does not expire it, the client's cancel is refused, and
    // closeWindow and cancelAll leave it alone (they still close the window).
    // The caller MUST always settle a successful reserve with exactly one
    // stored or failed, whatever the NVS write did; an unsettled reservation
    // stays pinned (live, Busy for new starts) forever. reserve also sizes
    // the strings the settle writes (client id, kid, the outcome name), so it
    // is reserve, not the settle, that fails (false) when the heap is short.
    bool reserve(uint64_t now, const Nonce16& id);
    // Settle a reservation. Each returns true when it settled the reserved
    // session `id`, and false with no change when nothing is reserved for
    // that id. Both settle unconditionally, even past the Confirmed deadline,
    // and the session is retained for kRetainMs from `now`. Neither throws:
    // a reservation is always unpinned. Should storing the results still fail
    // to allocate, stored settles the session as Failed (Storage) instead.
    // Reserved to Stored with its results; also closes the window (one
    // device per window).
    bool stored(uint64_t now, const Nonce16& id, const std::string& clientId, const std::string& kid, const Key32& deviceProof) noexcept;
    // Reserved to Failed with its reason.
    bool failed(uint64_t now, const Nonce16& id, PairWire::FailReason r) noexcept;

    // clearFlows: a live session becomes Cancelled (unless it is reserved,
    // which settles through stored or failed), the window closes and the
    // quota resets.
    void cancelAll(uint64_t now);

    // The factory reset (fix round 1): forgets every session, live and
    // retained, keyed or not, with its K wiped, so no key or finish replay
    // outlives the device key it answered with; the routes then answer
    // pair_unknown_session. Closes the window, resets the quota and drops
    // the pending outcome. A reserved session is left to its settle (none
    // can exist: the reset holds the writer lock that every reservation is
    // taken and settled under). Allocates nothing.
    void eraseAll(uint64_t now) noexcept;

    struct View {
        bool        windowOpen;
        uint32_t    windowLeftS;  // rounded up
        bool        live;
        CodeState   state;
        std::string sas, clientName;
        uint32_t    stateLeftS;  // rounded up; 0 with no live session or a reserved one past its deadline
        Nonce16     sessionId;   // the live session's id; all zero with none
    };
    View view(uint64_t now);
    // The most recent session's terminal result, reported once; not reported
    // after closeWindow. For the OLED only: routes read find(). It does not
    // apply deadlines, so the caller calls view(now) first.
    bool takeOutcome(CodeState& state, PairWire::FailReason& reason, std::string& clientName);

    // The key replay check: the session has an accepted key body and it is
    // byte-for-byte this one (constant time).
    static bool sameKeyBody(const CodeSession& s, const Key32& clientPub, const Nonce16& clientNonce);

private:
    struct Slot {
        bool        used     = false;
        bool        reserved = false;  // committing: see reserve()
        CodeSession s {};
    };

    void  tick(uint64_t now) noexcept;
    void  dropStale(uint64_t now) noexcept;
    Slot* liveFor(const Nonce16& id) noexcept;
    // Ends the live session in `state` at time `at`, retaining it until
    // at + kRetainMs, and records it as the pending outcome. Moves the
    // session into the retained array; allocates nothing that can fail
    // (the outcome name copy is contained).
    void endLive(uint64_t at, CodeState state) noexcept;
    void retain(CodeSession&& s) noexcept;
    static void forget(Slot& slot) noexcept;

    uint64_t _windowUntil = 0;
    int      _started     = 0;  // starts in this window
    uint32_t _keyedSeq    = 0;  // see keyedSeq()
    Slot     _live;
    std::array<Slot, kRetainMax> _retained;

    bool                 _outcomePending = false;
    CodeState            _outcomeState   = CodeState::Started;
    PairWire::FailReason _outcomeReason  = PairWire::FailReason::None;
    std::string          _outcomeName;
};

}  // namespace Pairing
