// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// A start's step 2 (spec 2.7) and the completion-mark resolution and rollback (spec 9.4), as a
// pure unit over ports: the firmware's ports (StartFw) mount, read the media generation, test,
// rename and stat files; host tests fake them (tests/StartPrepTest.cpp).
//
// SD order (K3), all under the media lock: mount, the generation (and the caller's expected one),
// the mark resolution, the strip, the stat, the generation again. The menu sync for a rename and
// the install run after the lock is released (spec 9.6: no menu sync, no SD arena lock under
// it). LocalFS takes no lock and has no generation and no strip.
//
// Nothing here allocates: every path lives in the caller's Work, a static scratch in firmware
// (Global Constraints: never a local on wifi_task or the protocol task).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <type_traits>

#include "Error.h"
#include "JobRecord.h"
#include "MarkKind.h"
#include "MediaGuard.h"

namespace StartPrep {

enum class Resolve : uint8_t { OpenAsIs, StripMarked, RefuseSibling };
struct Resolution {
    Resolve  action;
    MarkKind strip;  // StripMarked: the copy renamed to the bare name; None otherwise
};
// Spec 9.4. Marking off: OpenAsIs. Bare request: bare exists -> OpenAsIs; else Done copy ->
// StripMarked/Done; else Skipped copy -> StripMarked/Skipped; else OpenAsIs. Marked request (kind
// K): its file missing -> OpenAsIs (its open says so); bare exists -> RefuseSibling (never
// clobbered); else StripMarked/K. The flag of a copy not looked up is passed false.
Resolution decide(bool marking, MarkKind request, bool bareExists, bool doneExists, bool skippedExists);

// Pure path transforms on the basename (after the last '/' or backslash: FatFs reads both as a
// separator); the directory part is unchanged. `out` never aliases `path`.
bool     markedName(const char* path, MarkKind kind, char* out, size_t cap);  // false for None, an empty basename, or no room
bool     unmarkedName(const char* path, char* out, size_t cap);  // strips ✓ or ✗; false for an empty basename after the strip, or no room; an unmarked basename is copied as is
MarkKind basenameMark(const char* path);                         // the mark after the last '/'; None for null
bool     basenameMarked(const char* path);                       // basenameMark != None

// A card-relative path (the SD table's form, "/dir/x.nc") qualified with the literal "/sd" mount:
// "/sd" + rel (a '/' is inserted when rel has none), backslashes as '/'. Never canonicalPath, so a
// card directory named localfs, spiffs, littlefs or sd stays on the card (codex-verify #3). Null or
// empty rel writes "" (the start refuses it as Invalid). False when it does not fit `cap`.
bool cardPath(const char* rel, char* out, size_t cap);
// Every backslash in `path` becomes '/', in place (FatFs reads both as a separator). Null: nothing.
void normaliseSeparators(char* path);

enum class Stat : uint8_t { Found, Missing, NoCard, Error };

struct Ports {
    void*    ctx;
    bool     (*mount)(void* ctx);  // SD, under the lock: mount if needed; false = no card
    uint32_t (*gen)(void* ctx);
    bool     (*blind)(void* ctx);
    bool     (*marking)(void* ctx);
    bool     (*exists)(void* ctx, const char* canonical);             // under the lock; POSIX ::stat on the fixed buffer; an error is "absent"
    bool     (*rename)(void* ctx, const char* from, const char* to);  // under the lock; never replaces `to`; no menu sync
    // POSIX ::stat: Found only for S_ISREG; ENOENT or a directory: Missing; any other error: Error.
    // On Found, when `size` is not null, *size is the file's size (capped at UINT32_MAX); else untouched.
    Stat     (*stat)(void* ctx, const char* canonical, uint32_t* size);
    void     (*renamed)(void* ctx, const char* from, const char* to);  // after the lock: the menu sync
    bool     (*remove)(void* ctx, const char* canonical);   // under the lock: a regular file only; no menu sync (ruling 8)
    void     (*removed)(void* ctx, const char* canonical);  // after the lock: the menu sync for a removal
};

struct Work {  // a static scratch in firmware (Global Constraints)
    JobRec::LaunchSpec spec;
    char               record[JobRec::kLaunchPathMax + 1];     // the record's path: the request without its mark (ruling 16)
    char               canonical[JobRec::kLaunchPathMax + 1];  // the request in canonical form (StartFw::canonical writes it here, never a stack local)
    // The marked sibling (or, for a marked request, the bare one); a bare request builds its ✗ name
    // here once the ✓ copy is known absent (ruling 12: Work gains no buffer). applyMark's
    // destination.
    char other[JobRec::kLaunchPathMax + 4];
    // Set by start when a put-back of the mark it removed was attempted and did not rename:
    // skipped for a card change or a blind period, or refused by an existing marked sibling
    // (ruling 2: the caller logs it). Cleared at the start of every start that holds its claim.
    bool putBackFailed;
};

enum class Outcome : uint8_t { Installed, InstallRefused, Busy, NoCard, Missing, TooLong, StripRefused, StripFailed, Invalid };

// Replies (Global Constraints): the line's error and text (nullptr: no text line), and the OLED
// popup of a menu start. Stat::Error maps to Missing (error:66), finding 6.
Error       lineError(Outcome o);
const char* lineText(Outcome o);
const char* menuPopup(Outcome o);

namespace detail {
bool    isSd(const char* canonical);  // begins "/sd/"
Outcome statOutcome(Stat s);          // NoCard: NoCard; anything else but Found: Missing
// The step before the lock: clears putBackFailed, writes the request's record path and the
// spec's path and fields. Installed when it may go on; else the outcome (Invalid, TooLong).
// A request over kLaunchPathMax whose canonical form fits is also TooLong: its record path
// (w.record) does not fit.
Outcome begin(const char* request, const char* canonical, Work& w);
// What step 2 did under the lock, for the menu sync after it.
struct Locked {
    bool     stripped;  // a mark was removed
    MarkKind kind;      // which one (w.spec.removed is cleared by an in-lock put-back)
    bool     putBack;      // and put back under this same hold (every failure after the strip tries, spec 9.4)
    bool     cardChanged;  // the generation moved or detection went blind after the strip: no menu sync
};
// Step 2 for SD, the media lock held. Installed: go on. Sets w.putBackFailed when its put-back
// did not rename. `size`: the final stat's size when that stat is Found (the bare file's, after
// any strip), else 0.
Outcome sdUnderLock(const char* canonical, uint32_t expectGen, const Ports& p, Work& w, Locked& done, uint32_t& size);
// After the lock: the menu sync for the strip and its put-back, in order; none after a card
// change (the card-change rescan owns the menu then).
void syncAfter(const Ports& p, Work& w, const Locked& done);
}  // namespace detail

enum class Overwrite : uint8_t {
    Never,           // an existing destination refuses (C5): the put-back, the strip, the hold-skip
    SupersededDone,  // the finish's ✓ only (ruling 8): an older regular-file ✓ copy is replaced
};
enum class MarkStep : uint8_t {
    Renamed,       // w.spec.path is now w.other
    Replaced,      // an older ✓ copy was removed, then renamed over (SupersededDone)
    OlderRemoved,  // the older ✓ copy was removed, then the rename failed: the file stays bare
    CardChanged,   // another generation, or detection blind: nothing touched
    Refused,       // the rename or the removal failed (or SupersededDone found no regular-file pair)
    Exists,        // Overwrite::Never (or a kind other than Done): the destination is a regular file; never a clobber
    NoName,        // nothing to do, no port called: LocalFs, kind None, a marked basename, no room
};

namespace detail {
// applyMark without ruling 9's already-marked check, inside the same lock and generation section.
// Only putBack calls it directly: restoring a mark the start removed may put it in front of
// another (a request "✗✓a.nc" is stripped to "✓a.nc" and put back to "✗✓a.nc", codex-verify #7).
template <class Lock>
MarkStep applyMarkUnchecked(Work& w, MarkKind kind, Overwrite ow, Lock& lock, const Ports& p) {
    if (w.spec.fs != JobRec::LaunchFs::Sd || kind == MarkKind::None) {
        return MarkStep::NoName;
    }
    if (!markedName(w.spec.path, kind, w.other, sizeof w.other)) {
        return MarkStep::NoName;
    }
    MarkStep step = MarkStep::CardChanged;
    MediaGuard::underSameCard(
        lock, w.spec.media_gen, [&] { return p.gen(p.ctx); }, [&] { return p.blind(p.ctx); },
        [&] {
            if (p.rename(p.ctx, w.spec.path, w.other)) {
                step = MarkStep::Renamed;
                return;
            }
            step                = MarkStep::Refused;
            const Stat dest     = p.stat(p.ctx, w.other, nullptr);
            const bool replaces = ow == Overwrite::SupersededDone && kind == MarkKind::Done;
            if (!replaces) {
                if (dest == Stat::Found) {
                    step = MarkStep::Exists;  // never a clobber but the finish's ✓ (ruling 8)
                }
                return;
            }
            if (dest != Stat::Found) {
                return;  // only an older regular-file ✓ copy is replaced (ruling 8)
            }
            if (p.stat(p.ctx, w.spec.path, nullptr) != Stat::Found) {
                return;  // the source is gone (the rename failed for that): keep the older copy, never neither file
            }
            if (!p.remove(p.ctx, w.other)) {
                return;
            }
            step = p.rename(p.ctx, w.spec.path, w.other) ? MarkStep::Replaced : MarkStep::OlderRemoved;
        });
    switch (step) {
        case MarkStep::Renamed:
        case MarkStep::Replaced:
            p.renamed(p.ctx, w.spec.path, w.other);
            break;
        case MarkStep::OlderRemoved:
            p.removed(p.ctx, w.other);
            break;
        default:
            break;
    }
    return step;
}
}  // namespace detail

// The one guarded mark rename (spec 9.4-9.5, Codex C5): rename w.spec.path to its `kind` name
// (built into w.other), under `lock`, only if the generation is still w.spec.media_gen and
// detection is not blind (MediaGuard::underSameCard, one check for the whole section). A refused
// rename stats the destination under the same hold: a regular file there is Exists for
// Overwrite::Never (and for any kind but Done), never a clobber; SupersededDone (kind Done only),
// stat(dest) Found and stat(source) Found -> remove(dest), then rename: Replaced, or OlderRemoved
// when that rename fails (Refused when the removal fails, or when the source is gone: the older
// copy is then kept, never neither file). Any other refusal is Refused. After the lock:
// renamed(from, to) for Renamed and Replaced (the arena's twin collapse drops the old entry);
// removed(to) for OlderRemoved. NoName, touching nothing: LocalFs, kind None, a path whose basename
// already carries a mark (ruling 9: no ✓✓, a new mark only), or a name that does not fit.
// Allocates nothing; w.spec is not changed.
template <class Lock>
MarkStep applyMark(Work& w, MarkKind kind, Overwrite ow, Lock& lock, const Ports& p) {
    if (basenameMarked(w.spec.path)) {
        return MarkStep::NoName;
    }
    return detail::applyMarkUnchecked(w, kind, ow, lock, p);
}

// Spec 9.4: rename w.spec.path back to the name it had (w.spec.removed), with Overwrite::Never
// (ruling 2: an existing marked sibling refuses). Not ruling 9's guard: the mark restored may sit
// in front of another (codex-verify #7). True when renamed (w.spec.removed is then None); the
// caller logs a failure.
template <class Lock>
bool putBack(Work& w, Lock& lock, const Ports& p) {
    if (detail::applyMarkUnchecked(w, w.spec.removed, Overwrite::Never, lock, p) != MarkStep::Renamed) {
        return false;
    }
    w.spec.removed = MarkKind::None;
    return true;
}

// Step 2 then step 3. `canonical` is the request in canonical form (normally w.canonical); SD
// when it begins "/sd/". expectGen: kNoMediaGen, or the generation the caller's proof was taken
// under (API, ruling 7). install(const JobRec::LaunchSpec&, const char* recordPath) -> bool runs
// with `lock` released; an install that also takes a uint32_t is called with the stat's size
// (ruling 12: a local, so Work does not grow). Every failure after a strip, and a refused install,
// puts the mark back; w.putBackFailed reports a put-back that did not rename.
//
// First thing: !claim.held() -> Busy, before the lock, any port or any write to `w` (spec 2.7
// step 1: nothing touched; a Start line from a job's own file dispatches with SlotClaim::none,
// ProcessSettings.cpp).
template <class Lock, class Install>
Outcome start(const JobRec::SlotClaim& claim,
              const char*              request,
              const char*              canonical,
              uint32_t                 expectGen,
              Lock&                    lock,
              const Ports&             p,
              Work&                    w,
              Install&&                install) {
    if (!claim.held()) {
        return Outcome::Busy;
    }
    Outcome out = detail::begin(request, canonical, w);
    if (out != Outcome::Installed) {
        return out;
    }
    uint32_t size      = 0;  // the stat's, on Found
    auto     doInstall = [&]() -> bool {
        const JobRec::LaunchSpec& spec   = w.spec;
        const char*               record = w.record;
        if constexpr (std::is_invocable_v<Install&, const JobRec::LaunchSpec&, const char*, uint32_t>) {
            return install(spec, record, size);
        } else {
            return install(spec, record);
        }
    };
    if (!detail::isSd(canonical)) {
        Stat s = p.stat(p.ctx, w.spec.path, &size);
        if (s != Stat::Found) {
            return detail::statOutcome(s);
        }
        return doInstall() ? Outcome::Installed : Outcome::InstallRefused;
    }
    detail::Locked done {};
    {
        std::lock_guard<Lock> guard(lock);
        out = detail::sdUnderLock(canonical, expectGen, p, w, done, size);
    }
    detail::syncAfter(p, w, done);
    if (out != Outcome::Installed) {
        return out;
    }
    if (!doInstall()) {
        if (w.spec.removed != MarkKind::None && !putBack(w, lock, p)) {
            w.putBackFailed = true;
        }
        return Outcome::InstallRefused;
    }
    return Outcome::Installed;
}

}  // namespace StartPrep
