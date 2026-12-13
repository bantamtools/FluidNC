// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The lock and settle discipline of a pairing Service transaction, kept pure
// so the host tests can drive it (tests/GuardedTxTest.cpp) with a recording
// mutex and a fake body. PairingService.cpp instantiates it with std::mutex
// and its NVS-backed body. No Arduino types.
//
// Lock order (PairingService.h): _writer, then _flows; or _writer, then
// _state. _flows and _state are never held together, and _writer is never
// taken while either is held. Every lock is taken through RAII, so a throw
// never leaves one held.
//
// runGuardedTx is the one body behind transact() and addFromFlow():
//   1. take _writer (held to the end);
//   2. check the caller's slot claim (body.reserve(): a ClaimView of the
//      JobRec::SlotClaim the caller passed in, which it took at dispatch, at
//      the HTTP route's entry or from the menu), then the idle check; when
//      either refuses, body.noteRefused(), settle(Refused) and return. The
//      transaction never takes, converts or releases the claim: the caller
//      holds it through the stage and the commit, and ends it. The idle
//      check runs BEFORE the precommit, so a refused add never reserves
//      anything in the flow book;
//   3. the precommit under _flows; a non-Ok result is settled and returned
//      with nothing written;
//   4. body.prepare() under _state: copy the store and everything the
//      commit needs that can allocate (the listener list), so nothing after
//      a successful write allocates;
//   5. body.stage(): mutate the copy and write NVS, with no lock but
//      _writer; a non-Ok result is settled and returned;
//   6. commitAndSettle, which is noexcept: body.commit() under _state, then
//      settle(committedTx) under _flows (Ok, or StorageError for a change
//      committed in RAM but only partly saved). No throw can come between a successful
//      write and the settle; were one to happen the program terminates
//      rather than unwinding into the route's release guard;
//   7. clear the flow book when the hooks ask for it (forget all, allow
//      open), under _flows. This runs after a committed write, so it must
//      not throw (FlowBook::clearAll: CodeFlow::cancelAll cannot throw, as
//      its only allocation, the outcome name copy in the noexcept endLive, is
//      try-guarded; InviteBook::clear allocates nothing); the same holds
//      for the factory reset's clear in PairingService.cpp;
//   8. the listeners, with no lock but _writer.
// The settle runs exactly once whenever one is given: a throw from the idle
// check, the precommit, prepare or stage settles StorageError on unwind,
// still under _writer and _flows, and the exception then propagates.
#include "FlowBook.h"
#include "PairStore.h"
#include "../JobRecord.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>

namespace Pairing {

// The flow book, its lock, the window mirror and the clock. Mutex is
// std::mutex on the device; the host tests use a recording mutex.
template <class Mutex>
struct FlowLocks {
    Mutex&                 writer;
    Mutex&                 state;
    Mutex&                 flows;
    FlowBook&              book;
    std::atomic<uint64_t>& windowUntil;
    uint64_t (*clock)();
    std::atomic<uint32_t>* keyedSeq = nullptr;  // CodeFlow::keyedSeq, published
};

// Under _flows: publish the window deadline for the lock-free
// pairWindowOpen, and the keyed counter when one is given.
inline void noteWindow(const FlowBook& b, std::atomic<uint64_t>& windowUntil, std::atomic<uint32_t>* keyedSeq = nullptr) noexcept {
    windowUntil.store(b.code.windowUntil());
    if (keyedSeq != nullptr) {
        keyedSeq->store(b.code.keyedSeq());
    }
}

// Optional add hooks. Both empty for a plain transaction.
struct FlowHooks {
    const std::function<Tx(FlowBook&)>*       precommit = nullptr;
    const std::function<void(FlowBook&, Tx)>* settle    = nullptr;
    bool                                      clearOnOk = false;  // forget all, allow open
};

// fn runs under _flows and must not call any Service method.
template <class Mutex, class Fn>
void withBookLocked(FlowLocks<Mutex>& L, Fn&& fn) {
    std::lock_guard<Mutex> flows(L.flows);
    struct Note {
        FlowLocks<Mutex>& L;
        ~Note() { noteWindow(L.book, L.windowUntil, L.keyedSeq); }
    } note { L };
    fn(L.book);
}

// clearFlows' RAM half. Precondition: _writer is held by the caller. Runs
// after committed writes (clearOnOk, the factory reset): keep it
// non-allocating.
template <class Mutex>
void clearBookUnderWriter(FlowLocks<Mutex>& L) {
    std::lock_guard<Mutex> flows(L.flows);
    L.book.clearAll(L.clock());
    noteWindow(L.book, L.windowUntil, L.keyedSeq);
}

// The factory reset's RAM half, under the writer lock the reset holds: as
// clearBookUnderWriter, but every code session is forgotten (FlowBook::
// eraseAll), so a key replay never pairs the new device key with an old
// nonce. Non-allocating, like the clear.
template <class Mutex>
void eraseBookUnderWriter(FlowLocks<Mutex>& L) {
    std::lock_guard<Mutex> flows(L.flows);
    L.book.eraseAll(L.clock());
    noteWindow(L.book, L.windowUntil, L.keyedSeq);
}

// $Pair/CancelInvites, and the RAM half of the revoking operations.
template <class Mutex>
void clearFlowsLocked(FlowLocks<Mutex>& L) {
    std::lock_guard<Mutex> writer(L.writer);
    clearBookUnderWriter(L);
}

// The OLED "Cancel pairing". A reserved session is left to its settle.
template <class Mutex>
void cancelWindowLocked(FlowLocks<Mutex>& L) {
    std::lock_guard<Mutex> writer(L.writer);
    std::lock_guard<Mutex> flows(L.flows);
    L.book.code.closeWindow(L.clock());
    noteWindow(L.book, L.windowUntil, L.keyedSeq);
}

namespace detail {

// Runs the settle exactly once: run() on the normal paths, the destructor
// (StorageError) on unwind. Declared after the writer lock, so it runs while
// _writer is still held.
template <class Mutex>
struct SettleOnce {
    FlowLocks<Mutex>&                         L;
    const std::function<void(FlowBook&, Tx)>* settle;
    bool                                      done = false;

    void run(Tx t) {
        if (done || settle == nullptr || !*settle) {
            done = true;
            return;
        }
        done = true;  // before the call: a throwing settle is never run twice
        std::lock_guard<Mutex> flows(L.flows);
        (*settle)(L.book, t);
        noteWindow(L.book, L.windowUntil, L.keyedSeq);
    }
    ~SettleOnce() {
        if (done) {
            return;
        }
        try {
            run(Tx::StorageError);
        } catch (...) {
            // Unwinding already; the route's own guard is the last resort.
        }
    }
};

// The result a committed transaction reports: the body's committedTx()
// when it has one (StorageError when the change is live in RAM but only
// partly saved), else Ok.
template <class Body>
auto committedTx(Body& body, int) noexcept -> decltype(body.committedTx()) {
    static_assert(noexcept(body.committedTx()), "committedTx must not throw");
    return body.committedTx();
}
template <class Body>
Tx committedTx(Body&, long) noexcept {
    return Tx::Ok;
}

// Step 6. noexcept: from a successful write to the settle nothing unwinds.
// `result` is what the transaction reports (committedTx).
template <class Mutex, class Body>
bool commitAndSettle(FlowLocks<Mutex>& L, Body& body, SettleOnce<Mutex>& pending, Tx& result) noexcept {
    static_assert(noexcept(body.commit()), "the commit must not throw");
    bool moved;
    {
        std::lock_guard<Mutex> state(L.state);
        moved = body.commit();
    }
    result = committedTx(body, 0);
    pending.run(result);
    return moved;
}

}  // namespace detail

// The view of the caller's claim a transaction body hands back from
// reserve(): held() asks the slot, release() does nothing (the caller owns
// the claim and ends it).
struct ClaimView {
    const JobRec::SlotClaim& c;
    bool                     held() const { return c.held(); }
    void                     release() {}
};

// Body (duck-typed):
//   R    reserve();                // under _writer: a view of the caller's claim with held() and release()
//   bool writeAllowed();           // under _writer and the reservation
//   void noteRefused();            // under _writer: the reservation or the idle check refused
//   void prepare();                // under _writer and _state
//   Tx   stage();                  // under _writer only: mutate and persist
//   bool commit() noexcept;        // under _writer and _state; true when the generation moved
//   void runListeners();           // under _writer only
//   Tx   committedTx() noexcept;   // optional: the result of a committed change
//                                  // (default Ok); the settle and the caller get it
template <class Mutex, class Body>
Tx runGuardedTx(FlowLocks<Mutex>& L, Body& body, const FlowHooks& hooks) {
    std::lock_guard<Mutex>    writer(L.writer);
    auto                      reserved = body.reserve();  // destroyed after the settle on unwind
    detail::SettleOnce<Mutex> pending { L, hooks.settle };

    if (!reserved.held() || !body.writeAllowed()) {
        body.noteRefused();
        pending.run(Tx::Refused);
        return Tx::Refused;
    }
    if (hooks.precommit != nullptr && *hooks.precommit) {
        Tx p;
        {
            std::lock_guard<Mutex> flows(L.flows);
            p = (*hooks.precommit)(L.book);
            noteWindow(L.book, L.windowUntil, L.keyedSeq);
        }
        if (p != Tx::Ok) {
            pending.run(p);
            return p;
        }
    }
    {
        std::lock_guard<Mutex> state(L.state);
        body.prepare();
    }
    const Tx r = body.stage();
    if (r != Tx::Ok) {
        pending.run(r);
        return r;
    }
    Tx         result = Tx::Ok;
    const bool moved  = detail::commitAndSettle(L, body, pending, result);
    reserved.release();  // written and committed (a no-op for a ClaimView)
    if (hooks.clearOnOk) {
        clearBookUnderWriter(L);  // RAM changed, whatever `result` reports
    }
    if (moved) {
        body.runListeners();
    }
    return result;
}

}  // namespace Pairing
