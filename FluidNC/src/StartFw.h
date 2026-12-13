// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// The firmware side of a start (spec 2.7 steps 1-3) and of the rollback at release (spec 9.4):
// the device ports StartPrep runs over, the one static start scratch, and the canonical path.
// Firmware only: no host build filter lists StartFw.cpp (StartPrep itself is host-tested).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>

#include "FluidPath.h"
#include "JobRecord.h"
#include "MediaLock.h"
#include "StartPrep.h"

namespace StartFw {

// The one start scratch (Global Constraints: never a local on wifi_task or the protocol task).
// Only the holder of a prep claim uses it; the operation slot makes that holder unique.
StartPrep::Work& scratch();

// The one protocol-task scratch (Global Constraints): the rollback put-back at release, the
// finish's `✓` and the hold-skip's `✗` all run on the protocol task and never nest, so they share
// it. Distinct from scratch(), which a start on wifi_task may hold meanwhile.
StartPrep::Work& loopWork();

// The device ports, with ctx null: a caller copies them and points ctx at its own PortCtx.
//   mount:    emplaces ctx->sdRef ("/sd"), the throwing FluidPath form inside a try; false (no
//             card) when that failed. The reference outlives the media lock (PortCtx below).
//   gen, blind: MediaGen's.            marking: completion_marking_enabled().
//   exists, stat: POSIX ::stat on the caller's fixed buffers (no allocation); stat is Found only
//             for S_ISREG, Missing for ENOENT or a non-regular file, Error for another failure.
//   rename:   CompletionMark::rename_no_clobber (no menu sync: it runs under the lock).
//   renamed:  CompletionMark::sync_menu_after_rename, after the lock.
//   remove:   CompletionMark::remove_no_sync (a regular file only; no menu sync: under the lock).
//   removed:  CompletionMark::sync_menu_after_remove, after the lock.
// Nothing in a port throws.
const StartPrep::Ports& ports();

// Declared by the caller before the media lock is taken, so the SD reference the mount port takes
// is dropped after the lock is released: the last FluidPath's destructor redraws the menu
// (print_current_menu takes the SD arena lock), which nothing under MediaLock may do (spec 9.6).
struct PortCtx {
    std::optional<FluidPath> sdRef;
};

// canonicalPath(request with a leading '/', fsName) into `out`; an SD result ("/sd/...") has its
// backslashes written as '/' (FatFs reads both as a separator, codex-verify #1), so the record,
// the menu sync and the log agree. TooLong only when the canonical form does not fit `cap`
// (error:66, "Path too long to run"); NoMemory when building it ran out of memory (retryable: the
// start answers Busy). An empty or null request writes "" and is Ok (StartPrep refuses it as
// Invalid). Never throws. Never for a path from the SD table: that is card-relative (startMenu).
enum class Canon : uint8_t { Ok, TooLong, NoMemory };
Canon canonical(const char* fsName, const char* request, char* out, size_t cap) noexcept;

// Ruling 2: "CompletionMark: could not restore the mark on <path>" (the SD-relative path), for a
// put-back that did not rename, at a start (w.putBackFailed) or at release. Never throws.
void logPutBackFailed(const JobRec::LaunchSpec& spec) noexcept;

// The one guarded mark rename for a firmware caller (spec 9.4-9.5, Codex C5):
// StartPrep::applyMark(w, kind, ow, MediaLock::mutex(), ports()) with a PortCtx declared before the
// lock. Overwrite::SupersededDone is the finish's only (ruling 8). Never throws (anything thrown is
// answered Refused). Protocol task only, never inside a poller suspension (spec 9.6).
StartPrep::MarkStep mark(StartPrep::Work& w, MarkKind kind, StartPrep::Overwrite ow = StartPrep::Overwrite::Never) noexcept;

// Logs a mark's step, SD-relative: "CompletionMark: could not mark <path>: the card changed"
// (CardChanged), ": the rename failed" (Refused), ": <marked path> already exists" (Exists), ": the
// older marked copy was removed but the rename failed" (OlderRemoved); "CompletionMark: replaced
// the older <marked path>" (Replaced, info). Nothing for NoName or Renamed. `spec` is the work's
// (applyMark leaves it unchanged); `produced` the marked name the mark built (the work's `other`),
// named by Exists and Replaced. Never throws.
void logMarkStep(const JobRec::LaunchSpec& spec, const char* produced, StartPrep::MarkStep step) noexcept;

namespace detail {
// StartPrep::start with scratch() whose canonical form is already in w.canonical, under
// MediaLock::mutex() with this frame's PortCtx; a put-back that did not rename is logged here.
template <class Install>
StartPrep::Outcome startPrepared(const JobRec::SlotClaim& claim, const char* request, uint32_t expectGen, Install&& install) {
    StartPrep::Work& w = scratch();
    PortCtx          ctx;  // before the lock (taken inside StartPrep::start): the mount's reference outlives it
    StartPrep::Ports p = ports();
    p.ctx              = &ctx;
    const StartPrep::Outcome o =
        StartPrep::start(claim, request, w.canonical, expectGen, MediaLock::mutex(), p, w, std::forward<Install>(install));
    if (w.putBackFailed) {
        logPutBackFailed(w.spec);
    }
    return o;
}
}  // namespace detail

// The start: the claim first (finding 1: a Start line from a job's own file, SlotClaim::none,
// touches nothing, not even the scratch), then the canonical form into scratch().canonical,
// then StartPrep::start under MediaLock::mutex() with this frame's PortCtx. `install` is
// StartPrep::start's. A canonical form that does not fit is TooLong; out of memory building it
// is Busy (retryable, nothing touched). A put-back that did not rename is logged here.
template <class Install>
StartPrep::Outcome start(const JobRec::SlotClaim& claim, const char* fsName, const char* request, uint32_t expectGen, Install&& install) {
    if (!claim.held()) {
        return StartPrep::Outcome::Busy;
    }
    StartPrep::Work& w = scratch();
    switch (canonical(fsName, request, w.canonical, sizeof w.canonical)) {
        case Canon::Ok:
            break;
        case Canon::TooLong:
            return StartPrep::Outcome::TooLong;
        case Canon::NoMemory:
            return StartPrep::Outcome::Busy;
    }
    return detail::startPrepared(claim, request, expectGen, std::forward<Install>(install));
}

// The form of a menu start's path (codex-verify #3).
enum class MenuPath : uint8_t {
    Card,       // card-relative, the SD table's form ("/dir/x.nc"): the browser, Run Latest, Run Next
    Canonical,  // already canonical ("/sd/dir/x.nc", or a LocalFS path): Run Again's remembered file
};

// A menu start (spec 5.1): as start, but the path is never read through canonicalPath, so a card
// directory named localfs, spiffs, littlefs or sd is never taken for a file system. Card:
// StartPrep::cardPath qualifies it with the literal "/sd" mount, and the record shows it as is.
// Canonical: copied as is; an SD one is shown SD-relative in the record ("/sd/x" -> "/x").
template <class Install>
StartPrep::Outcome startMenu(const JobRec::SlotClaim& claim, const char* path, MenuPath form, uint32_t expectGen, Install&& install) {
    if (!claim.held()) {
        return StartPrep::Outcome::Busy;
    }
    StartPrep::Work& w       = scratch();
    const char*      request = path != nullptr ? path : "";
    if (form == MenuPath::Card) {
        if (!StartPrep::cardPath(path, w.canonical, sizeof w.canonical)) {
            return StartPrep::Outcome::TooLong;
        }
    } else {
        const size_t n = std::strlen(request);
        if (n + 1 > sizeof w.canonical) {
            return StartPrep::Outcome::TooLong;
        }
        std::memcpy(w.canonical, request, n + 1);
        if (StartPrep::detail::isSd(request)) {
            request += 3;  // "/sd/x" -> "/x": the record's SD-relative form
        }
    }
    return detail::startPrepared(claim, request, expectGen, std::forward<Install>(install));
}

}  // namespace StartFw
