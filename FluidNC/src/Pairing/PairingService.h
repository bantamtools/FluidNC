// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The device side of pairing: the bt_pair NVS namespace, the X25519 device
// key and its kid, the boot-time load, and the one thread-safe way to read
// and change the paired-device store. Device only (NVS, mbedTLS,
// esp_random); not in the host build. The pure parts it wraps (PairStore,
// bootMode, CounterTable, stageTransaction) are host-tested.
//
// Threads: HTTP, the WebSocket open and the gate run in the wifi task on
// core 0; $Pair/* and the OLED menu run on the protocol/poller task.
//
// Locks (plan Global Constraints, lock order):
//   The order: _writer, then _flows; or _writer, then _state. _flows and
//   _state are never held together. Never take _writer while holding either
//   of the others. Every lock is taken through RAII (std::lock_guard).
//   _writer  serialises transactions, including their NVS write. Only the Tx
//            methods, addFromFlow, clearFlows and cancelCodeWindow take it,
//            so the reads (authenticate, list, status, hasClient) never wait
//            behind a flash write.
//   _state   guards _store, _counters, _listeners, _persistedGen, _kid and
//            _devPriv/_devPub. Held only for short RAM-only
//            work (and the pure HMAC in authenticate).
//   _flows   guards the FlowBook (code flow and invites) and nothing else.
//            Held only for RAM work on the book.
//   No lock is held across X25519, HKDF, NVS or a listener (_writer aside,
//   which is held across the NVS write by design).
//   Every write takes the caller's slot claim (JobRecord.h SlotClaim; the
//   dispatch claim of a $Pair line, the HTTP route's claim, or the menu's)
//   and checks it is held under _writer (GuardedTx.h step 2); the claim is
//   never released here.
// A withBook callback must not call any Service method: read kid() and the
// device public key before the call.
// Ending a reservable item takes _writer first: clearFlows ($Pair/
// CancelInvites, forget all, allow open, factory reset) and cancelCodeWindow
// (the OLED "Cancel pairing"). An add in flight (addFromFlow) holds _writer
// from its precommit to its settle, so none of these can land in between.
// Listeners run after _state is released, still under _writer, so a
// listener must not call a Tx method (std::mutex is not recursive).
#include "FlowBook.h"
#include "GuardedTx.h"
#include "PairCrypto.h"
#include "PairPersist.h"
#include "PairStore.h"
#include "../JobRecord.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace Pairing {

// 64-bit milliseconds since boot (esp_timer_get_time() / 1000); never wraps
// (plan ruling 16). Device only.
uint64_t nowMs() noexcept;

class Service {
public:
    enum class Auth { Ok, UnknownClient, BadMac, StaleCtr };

    struct DeviceInfo {
        std::string clientId, name, installId;  // no K
    };
    struct Status {
        Mode     mode;
        size_t   devices;
        uint32_t gen;
    };

    // Once, at boot, before any network listener starts (Main.cpp, before the
    // Bluetooth and Wi-Fi bring-up). Later calls do nothing.
    void begin();

    // Atomic MAC-then-consume under _state. `mac` computes and compares the
    // MAC given K (pure HMAC, no I/O). The counter is consumed only after the
    // record lookup and the MAC succeed, so the counter map stays bounded by
    // the paired clients. lastCtr is filled for StaleCtr.
    Auth authenticate(const std::string&                                           clientId,
                      uint64_t                                                     ctr,
                      const std::function<bool(const std::array<uint8_t, 32>& K)>& mac,
                      uint64_t*                                                    lastCtr = nullptr);

    // Transactions: copy, mutate, persist, commit. Refused while a job runs;
    // if the primary write fails, RAM and the current flash copy are
    // unchanged (A/B slots, PairPersist.h; a failed write that landed anyway
    // is a complete state). If only the mirror write fails, the change is
    // committed in RAM but StorageError is returned (PROTOCOL.md 11.1). With
    // no usable device key (an empty kid), or after a boot that could not
    // read a slot, nothing is saved (StorageError).
    // Every write takes the caller's slot claim and is refused when it is not held.
    Tx add(Record r, const JobRec::SlotClaim& c);                        // $Pair/Add (caller generates id and K)
    Tx forget(const std::string& clientId, const JobRec::SlotClaim& c);  // also drops its counter
    Tx forgetAll(const JobRec::SlotClaim& c);                            // also clears counters
    Tx allowOpen(const JobRec::SlotClaim& c);
    // The factory reset (OLED menu only; never $RST or $NVX). Draws a new
    // device key (so the kid changes) before touching flash, then saves it
    // to both slots: enforcing, no devices, the new key. Allowed after a boot
    // that could not read a slot (the recovery path). Refused while a job
    // runs; a failed primary write leaves RAM and the old key unchanged
    // (StorageError); a failed mirror leaves the reset in effect in RAM and
    // returns StorageError. Fires the listeners whenever RAM changed. `claim` is the caller's
    // menu claim, taken before the call and kept through the settings
    // reset and the restart (Protocol.cpp); refused when it is not held.
    Tx resetForFactory(const JobRec::SlotClaim& claim);

    std::vector<DeviceInfo> list() const;  // snapshot for $Pair/List and the OLED
    Status                  status() const;
    bool                    enforcing() const { return _modeMirror.load() == Mode::Enforcing; }  // lock-free
    // A copy taken under _state: the kid changes once, in resetForFactory().
    // Callers on wifi_task (HTTP gate, WebSocket open) get a stable string
    // even if the OLED menu resets the machine at the same moment.
    std::string kid() const;
    // The 16 lowercase hex digits of JobRec's boot_id (drawn and logged in
    // JobRecordEsp.cpp), not a second draw. Empty until JobRec::boot() has
    // run, which is before the polling task serves any request.
    std::string bootIdHex() const;
    bool        hasClient(const std::string& clientId) const;  // socket revocation checks

    // Runs after every committed transaction that moved the generation.
    // Register before start_polling.
    void onAuthChange(std::function<void()> fn);

    // The flow book (code flow and invites). fn runs under _flows and must
    // not call any Service method; afterwards, still under _flows, the
    // window deadline is published for pairWindowOpen.
    void withBook(const std::function<void(FlowBook&)>& fn);
    // The guarded add, with the contract of PairRoutes::Ports::addFromFlow.
    // Order: _writer; the caller's claim and the idle check (either
    // refused: settle(Refused), nothing else, so a refused add never reserves); the precommit under _flows (a
    // non-Ok result is settled and returned, nothing written); _flows
    // released; the NVS write; the RAM commit under _state; the settle under
    // _flows; the listeners. The settle runs exactly once, also with
    // StorageError when a step before the write throws. From the write to
    // the settle nothing can throw (GuardedTx.h). `r` is moved into the
    // store; the caller wipes its own copy, and every store copy made here
    // is wiped.
    Tx addFromFlow(Record&& r, const std::function<Tx(FlowBook&)>& precommit, const std::function<void(FlowBook&, Tx)>& settle, const JobRec::SlotClaim& c);
    // $Pair/CancelInvites: _writer, then _flows; ends every invite and code
    // session (a reserved session is left to its settle). Writes nothing.
    void clearFlows();
    // The OLED "Cancel pairing": _writer, then _flows, then closeWindow.
    void cancelCodeWindow();
    // Lock-free: the window deadline as last published under _flows.
    bool pairWindowOpen(uint64_t now) const { return now < _windowUntil.load(); }
    // Lock-free: CodeFlow::keyedSeq as last published under _flows. A change
    // means a session entered Keyed; the OLED then shows the pair screen.
    uint32_t keyedSeq() const { return _keyedSeq.load(); }
    // X25519 of the device key with clientPub. False on any error (mbedTLS
    // also rejects the low-order points), with no device key, or for an
    // all-zero result. No lock is held across the multiplication.
    bool              deviceShared(const PairCrypto::Key32& clientPub, PairCrypto::Key32& shared) const;
    PairCrypto::Key32 devicePublic() const;  // under _state

    // The state and planner half of the flash-write rule (UploadRefusalRules::pairingWriteAllowed); the slot claim is the rest.
    bool writeAllowedNow() const;

private:
    PairStore&    store() { return _store; }
    CounterTable& counters() { return _counters; }
    struct TxBody;  // the NVS-backed body runGuardedTx drives
    // Saves `s` with the device key `priv` to both bt_pair slots
    // (Persist::save: primary, then mirror; _slots moves with each write).
    // Called under _writer, never under _state. Refused when the boot could not read a slot
    // (_slots.readOnly), unless `force` (the factory reset). Partial: the
    // change is saved but only one slot holds it.
    Persist::Saved persistStore(const PairStore& s, const std::array<uint8_t, 32>& priv, bool force);
    // The one transaction body (runGuardedTx in GuardedTx.h) behind every Tx
    // method and addFromFlow. The hooks are empty for a plain transaction.
    Tx transact(const std::function<Tx(PairStore&)>& mutate, const FlowHooks& hooks, const JobRec::SlotClaim& c);
    FlowLocks<std::mutex> flowLocks();

    mutable std::mutex _writer;
    mutable std::mutex _state;
    mutable std::mutex _flows;

    FlowBook              _book;
    std::atomic<uint64_t> _windowUntil { 0 };
    std::atomic<uint32_t> _keyedSeq { 0 };

    PairStore                          _store;
    CounterTable                       _counters;
    std::vector<std::function<void()>> _listeners;
    std::atomic<Mode>                  _modeMirror { Mode::Enforcing };

    bool _begun = false;
    // Stays resident in RAM for the life of the boot: the later on-screen
    // pairing flow needs it for ECDH. Never logged.
    std::array<uint8_t, 32> _devPriv {};
    std::array<uint8_t, 32> _devPub {};
    std::string             _kid;  // written by begin() and resetForFactory() under _state
    uint32_t                _persistedGen = 0;
    Persist::Slots          _slots;  // which bt_pair slot is current; begin() and under _writer
    bool                    _mirrorStale = false;  // the last save was Partial; under _writer
};

Service& service();

}  // namespace Pairing
