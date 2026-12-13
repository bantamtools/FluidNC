// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// execute(handle) (spec 5.1, 5.5): open an admitted job's InputFile, only for
// the current admission and only before J3, an SD file under the media lock
// (spec 2.7 step 4, 9.6). Pure and header-only, so the stale-launch,
// reset-before-open and card-swap rules are host-tested (tests/JobLaunchTest.cpp);
// the firmware launchers supply the lock, check, sameCard, open and discard.
#include "JobRecord.h"

#include <cstdint>
#include <exception>  // std::uncaught_exceptions
#include <mutex>      // std::unique_lock: the media lock across the open

namespace JobLaunch {

enum class Result : int8_t { Opened, Stale, OpenFailed };

// PD11, F13: the gate on every JobRec call in InputFile.cpp. A job instance
// carries the admission execute opened it for; a display-only instance (the
// [ESP221] file view) carries Admission{} and so produces no job events.
inline bool mayEmit(const JobRec::Admission& a) {
    return a.gen != 0;
}

// The ExecCheck of a stat bracketed by two reads of the media generation (PR 4
// gate, R3): `gen_before` read before the filesystem work, `gen_after` after it.
// Unchanged: the stat as measured. Changed: the card may have been swapped while
// the size was read, so the size may be another file's; the result carries
// kNoMediaGen, which no API admission records (MediaGen::current() starts at 1),
// so beginExecute reports Mismatch, and no size.
inline JobRec::ExecCheck execCheckAcross(uint32_t gen_before, uint32_t gen_after, bool size_known, uint32_t size) {
    if (gen_before != gen_after) {
        return JobRec::ExecCheck { JobRec::kNoMediaGen, false, 0 };
    }
    return JobRec::ExecCheck { gen_before, size_known, size };
}

// An SD launch's check, read under the media lock (spec 2.7 step 4, 9.6). `mounted`: the
// caller holds its own SD reference across the locked section (protocol_execute_job_file's
// sdRef). Without one the card is not mounted, and a mount made later under the lock could
// leave a FluidPath as the last reference destroyed inside it (its destructor takes the SD
// arena lock), so no stat or open may run: kNoMediaGen, a Mismatch. Blind before or after
// the stat: kNoMediaGen, as no admission records it. Otherwise execCheckAcross.
inline JobRec::ExecCheck sdCheck(bool mounted, bool blind_before, bool blind_after, uint32_t gen_before, uint32_t gen_after,
                                 bool size_known, uint32_t size) {
    if (!mounted || blind_before || blind_after) {
        return JobRec::ExecCheck { JobRec::kNoMediaGen, false, 0 };
    }
    return execCheckAcross(gen_before, gen_after, size_known, size);
}

// The re-read after an SD open, still under the lock: the card is the admitted one (`gen`)
// and the card detect is not blind.
inline bool cardUnchanged(uint32_t current, bool blind, uint32_t gen) {
    return current == gen && !blind;
}

// The open under the media lock (spec 2.7 step 4, 9.6). SD-ness is the admission's own:
// one fingerprint read (has_media is true for every SD admission) decides the lock, the
// check and the re-read after the open. A stale handle is Stale with no lock taken.
//
// SD (has_media): `lock` (MediaLock::mutex() in firmware) is held from check() through
// open() and sameCard(), so no card change, unmount or mount lands between them; it is
// released before execute returns, so the caller's startJob() and registration run
// outside it. The callers keep a FluidPath reference alive across the call
// (protocol_execute_job_file's sdRef), so no reference dropped inside the lock is the last
// one (~FluidPath's print_current_menu takes the SD arena lock). Lock order: never called
// inside with_poller_suspended, or with the record lock held (the record lock, taken by
// the Machine calls below, is innermost).
// LocalFS (no has_media): no lock, no sameCard. check() is called only for an API start
// (has_size), outside any lock, and compares no SD generation; a Menu or Legacy LocalFS
// launch makes no pre-open check.
//
// check(needSize): JobRec::ExecCheck. SD: sdCheck (the generation; kNoMediaGen while
//              blind or with no card mounted). `needSize` (has_size: an API start): also
//              the size of the file open() will open; otherwise no stat is made. Called at
//              most once, before beginExecute. Must not throw.
// sameCard(g): bool, called after a successful open() and before onFileOpened, under the
//              lock: cardUnchanged(MediaGen::current(), MediaGen::blind(), g), `g` being
//              the admitted generation. Must not throw.
// open():      bool, true when the InputFile was constructed. Called only when
//              beginExecute passes. The firmware starts and registers the file only after
//              Opened (protocol_execute_job_file), so discard never races the poller.
// discard():   destroys the InputFile open() just constructed, producing no job
//              lifecycle events. Called only when open() returned true and then sameCard
//              found the card changed, or J3 refused the open (F11): a reset, a later
//              admission or an API cancel landed between beginExecute and onFileOpened.
//
// Stale: the handle is not current, or the record is no longer Accepted or Homing;
// nothing is opened (or the opened file was discarded) and the record is not touched.
// Also Stale when open() returned false, or sameCard was false, after a reset or a later
// admission retired the handle: a newer job is never ended. OpenFailed: for the current
// handle, open() returned false, or sameCard was false (the file was discarded before it
// was registered); J5 (after_homing) or J4 ends the record. Also OpenFailed when
// beginExecute found a media generation mismatch (every SD start, spec 2.7) or a size
// mismatch (an API start, spec 8.4); beginExecute ended the record itself, and open() and
// discard() are not called.
template <class Lock, class Check, class SameCard, class Open, class Discard>
Result execute(JobRec::Machine& m, const JobRec::Admission& a, bool after_homing, Lock& lock, Check check, SameCard sameCard,
               Open open, Discard discard) {
    JobRec::Fingerprint fp;
    if (!m.fingerprint(a, fp)) {
        return Result::Stale;
    }
    std::unique_lock<Lock> g(lock, std::defer_lock);
    if (fp.has_media) {
        g.lock();
    }
    const JobRec::ExecCheck now = (fp.has_media || fp.has_size) ? check(fp.has_size) : JobRec::ExecCheck {};
    switch (m.beginExecute(a, now)) {
        case JobRec::ExecResult::Stale:
            return Result::Stale;
        case JobRec::ExecResult::Mismatch:
            return Result::OpenFailed;
        case JobRec::ExecResult::Ok:
            break;
    }
    // Identity-checked (spec 5.5): if a reset or a later admission retired `a` while
    // open() ran, the failure belongs to no current job and ends nothing.
    auto openFailed = [&] {
        const bool current = after_homing ? m.onOpenAfterHomingFailed(a) : m.onImmediateOpenFailed(a);
        return current ? Result::OpenFailed : Result::Stale;
    };
    if (!open()) {
        return openFailed();
    }
    if (fp.has_media && !sameCard(fp.media_gen)) {
        // Spec 9.6, 11 item 3: the card changed during the open. The file may be another
        // card's: discard it before it is registered, and end the record as a failed open.
        discard();
        return openFailed();
    }
    if (!m.onFileOpened(a)) {
        discard();
        return Result::Stale;
    }
    return Result::Opened;
}

// Final review, I1. Between taking a launch and its file's open the protocol loop can
// unwind by an exception (bad_alloc from a log line or a popup). Left alone, the record
// would stay Accepted or Homing, its path pinned, and its launch waiting for homing,
// refusing every launch and upload until a reset or an API cancel, and a later bare $H
// would run the file. Declared right after the launch is taken (protocol_launch_ready, and
// the post-homing launch), the guard acts in its destructor only when an exception that
// began after the guard was made is unwinding through it (std::uncaught_exceptions rose),
// so no exit path has to dismiss it. It then drops the launch of this admission, in any
// phase (`clearPending`: the firmware passes Machine::dropLaunch; may be null), and ends the
// admission through the existing open-failure hooks, J4 from Accepted and J5 from Homing,
// only while `a` is current: an opened file (Running and later) or a newer job is left
// alone. Nothing here allocates or throws: each call is one JobRec critical section, and
// `clearPending` must be noexcept.
using ClearPending = void (*)(const JobRec::Admission&) noexcept;

inline void abandonUnopened(JobRec::Machine& m, const JobRec::Admission& a, ClearPending clearPending) noexcept {
    if (clearPending != nullptr) {
        clearPending(a);
    }
    switch (m.admittedState(a)) {
        case JobRec::State::Accepted:
            m.onImmediateOpenFailed(a);  // J4
            break;
        case JobRec::State::Homing:
            m.onOpenAfterHomingFailed(a);  // J5
            break;
        default:
            break;  // opened, ended, or no longer current: not this guard's
    }
}

class UnwindGuard {
public:
    UnwindGuard(JobRec::Machine& m, const JobRec::Admission& a, ClearPending clearPending) noexcept :
        _m(m), _a(a), _clear(clearPending), _unwinding(std::uncaught_exceptions()) {}
    ~UnwindGuard() {
        if (std::uncaught_exceptions() > _unwinding) {
            abandonUnopened(_m, _a, _clear);
        }
    }
    UnwindGuard(const UnwindGuard&)            = delete;
    UnwindGuard& operator=(const UnwindGuard&) = delete;

private:
    JobRec::Machine&        _m;
    const JobRec::Admission _a;
    const ClearPending      _clear;
    const int               _unwinding;
};

}  // namespace JobLaunch
