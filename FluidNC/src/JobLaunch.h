// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// execute(handle) (spec 5.1, 5.5): open an admitted job's InputFile, only for
// the current admission and only before J3. Pure and header-only, so the
// stale-launch and reset-before-open rules are host-tested
// (tests/JobLaunchTest.cpp); the firmware launchers supply open and discard.
#include "JobRecord.h"

#include <cstdint>
#include <exception>  // std::uncaught_exceptions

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

// stat():    JobRec::ExecCheck, read immediately before the open and outside
//            the critical section: MediaGen::current() and the size of the file
//            open() will open. Called at most once, before beginExecute, and only
//            when the admission carries a check (needsExecCheck: an API start).
//            A Menu or Legacy launch makes no pre-open file access (spec 6.2).
//            Must not throw.
// open():    bool, true when the InputFile was constructed. Called only when
//            beginExecute passes. The firmware starts and registers the file
//            only after Opened (protocol_execute_job_file), so discard never
//            races the poller.
// discard(): destroys the InputFile open() just constructed, producing no job
//            lifecycle events. Called only when open() returned true and J3 then
//            refused the open (F11): a reset, a later admission or an API cancel
//            landed between beginExecute and onFileOpened.
//
// Stale: the handle is not current, or the record is no longer Accepted or
// Homing; nothing is opened (or the opened file was discarded) and the record
// is not touched. Also Stale when open() returned false after a reset or a later
// admission retired the handle: a newer job is never ended. OpenFailed: open()
// returned false for the current handle; J5 (after_homing) or J4 ends the record.
// Also OpenFailed when beginExecute found a media generation or size mismatch
// (spec 8.4), which only an API start can have: media_gen protects the upload
// cache, not file handles (spec 6.2), so a Menu or Legacy job is checked for
// currency only and never fails on a rescan or a card-detect edge. beginExecute
// ended the record itself, and open() and discard() are not called.
template <class Stat, class Open, class Discard>
Result execute(JobRec::Machine& m, const JobRec::Admission& a, bool after_homing, Stat stat, Open open, Discard discard) {
    const JobRec::ExecCheck now = m.needsExecCheck(a) ? stat() : JobRec::ExecCheck {};
    switch (m.beginExecute(a, now)) {
        case JobRec::ExecResult::Stale:
            return Result::Stale;
        case JobRec::ExecResult::Mismatch:
            return Result::OpenFailed;
        case JobRec::ExecResult::Ok:
            break;
    }
    if (!open()) {
        // Identity-checked (spec 5.5): if a reset or a later admission retired `a`
        // while open() ran, the failure belongs to no current job and ends nothing.
        bool current = after_homing ? m.onOpenAfterHomingFailed(a) : m.onImmediateOpenFailed(a);
        return current ? Result::OpenFailed : Result::Stale;
    }
    if (!m.onFileOpened(a)) {
        discard();
        return Result::Stale;
    }
    return Result::Opened;
}

// Final review, I1. Between an admission and its file's open a launch can unwind by
// an exception (bad_alloc from a log line, the pending-run path, a reply). Left alone,
// the record would stay Accepted or Homing, its path pinned, and a post-homing run
// armed, refusing every launch and upload until a reset or an API cancel, and a later
// bare $H would run the file. Declared right after the admission (and in the post-homing
// launch), the guard acts in its destructor only when an exception that began after the
// guard was made is unwinding through it (std::uncaught_exceptions rose), so no exit path
// has to dismiss it. It then clears the post-homing run armed for this admission
// (`clearPending`, may be null) and ends the admission through the existing open-failure
// hooks, J4 from Accepted and J5 from Homing, only while `a` is current: an opened file
// (Running and later) or a newer job is left alone. Nothing here allocates or throws: each
// call is one JobRec critical section, and `clearPending` must be noexcept.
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
