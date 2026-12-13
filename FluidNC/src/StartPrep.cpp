// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// The non-template helpers of StartPrep.h: names, resolution, the SD step under the lock, and
// the reply mapping. No allocation, no logging.
#include "StartPrep.h"

#include <type_traits>

#include "MarkKind.h"

static_assert(std::is_same<JobRec::RemovedMark, MarkKind>::value, "ruling 2: the removed mark is the one mark kind");

namespace StartPrep {

namespace {

// After the last '/' or backslash: FatFs reads a backslash as a separator, exactly like '/'
// (codex-verify #1), so a mark is never put on a directory component.
const char* basenameOf(const char* path) {
    const char* slash = strrchr(path, '/');
    const char* back  = strrchr(path, '\\');
    if (back != nullptr && (slash == nullptr || back > slash)) {
        slash = back;
    }
    return slash ? slash + 1 : path;
}

// Copies `in` (n bytes, no NUL needed) plus a NUL into out; false if it does not fit.
bool copyN(char* out, size_t cap, const char* in, size_t n) {
    if (n + 1 > cap) {
        return false;
    }
    memmove(out, in, n);
    out[n] = '\0';
    return true;
}

}  // namespace

Resolution decide(bool marking, MarkKind request, bool bareExists, bool doneExists, bool skippedExists) {
    if (!marking) {
        return { Resolve::OpenAsIs, MarkKind::None };
    }
    if (request == MarkKind::None) {
        if (bareExists) {
            return { Resolve::OpenAsIs, MarkKind::None };
        }
        if (doneExists) {
            return { Resolve::StripMarked, MarkKind::Done };
        }
        if (skippedExists) {
            return { Resolve::StripMarked, MarkKind::Skipped };
        }
        return { Resolve::OpenAsIs, MarkKind::None };
    }
    const bool requestExists = request == MarkKind::Done ? doneExists : skippedExists;
    if (!requestExists) {
        return { Resolve::OpenAsIs, MarkKind::None };  // strict: the marked file is missing, and its open says so
    }
    return bareExists ? Resolution { Resolve::RefuseSibling, MarkKind::None } : Resolution { Resolve::StripMarked, request };
}

MarkKind basenameMark(const char* path) {
    return path == nullptr ? MarkKind::None : markOf(basenameOf(path));
}

bool basenameMarked(const char* path) {
    return basenameMark(path) != MarkKind::None;
}

bool markedName(const char* path, MarkKind kind, char* out, size_t cap) {
    if (path == nullptr || out == nullptr || kind == MarkKind::None) {
        return false;
    }
    const char*  base    = basenameOf(path);
    const size_t dirLen  = static_cast<size_t>(base - path);
    const size_t baseLen = strlen(base);
    if (baseLen == 0 || dirLen + kMarkLen + baseLen + 1 > cap) {
        return false;
    }
    memcpy(out, path, dirLen);
    memcpy(out + dirLen, markPrefix(kind), kMarkLen);
    memcpy(out + dirLen + kMarkLen, base, baseLen + 1);
    return true;
}

bool unmarkedName(const char* path, char* out, size_t cap) {
    if (path == nullptr || out == nullptr) {
        return false;
    }
    if (!basenameMarked(path)) {
        return copyN(out, cap, path, strlen(path));
    }
    const char*  base    = basenameOf(path);
    const size_t dirLen  = static_cast<size_t>(base - path);
    const char*  rest    = base + kMarkLen;
    const size_t restLen = strlen(rest);
    if (restLen == 0 || dirLen + restLen + 1 > cap) {
        return false;
    }
    memcpy(out, path, dirLen);
    memcpy(out + dirLen, rest, restLen + 1);
    return true;
}

void normaliseSeparators(char* path) {
    if (path == nullptr) {
        return;
    }
    for (char* c = path; *c != '\0'; ++c) {
        if (*c == '\\') {
            *c = '/';
        }
    }
}

bool cardPath(const char* rel, char* out, size_t cap) {
    if (out == nullptr || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (rel == nullptr || rel[0] == '\0') {
        return true;  // the start refuses an empty request as Invalid
    }
    static const char kMount[] = "/sd";
    const size_t      mountLen = sizeof kMount - 1;
    const size_t      slash    = rel[0] == '/' ? 0 : 1;
    const size_t      relLen   = strlen(rel);
    if (mountLen + slash + relLen + 1 > cap) {
        return false;
    }
    memcpy(out, kMount, mountLen);
    if (slash != 0) {
        out[mountLen] = '/';
    }
    memcpy(out + mountLen + slash, rel, relLen + 1);
    normaliseSeparators(out);
    return true;
}

Error lineError(Outcome o) {
    switch (o) {
        case Outcome::Installed:
            return Error::Ok;
        case Outcome::InstallRefused:
        case Outcome::Busy:
            return Error::IdleError;
        case Outcome::NoCard:
            return Error::FsFailedMount;
        case Outcome::Missing:
        case Outcome::TooLong:
            return Error::FsFailedOpenFile;
        case Outcome::StripRefused:
        case Outcome::StripFailed:
            return Error::FsFailedRenameFile;
        case Outcome::Invalid:
            return Error::InvalidValue;
    }
    return Error::IdleError;
}

const char* lineText(Outcome o) {
    switch (o) {
        case Outcome::InstallRefused:
        case Outcome::Busy:
            return "Busy";
        case Outcome::NoCard:
            return "SD card not present or failed to mount";
        case Outcome::StripRefused:
        case Outcome::StripFailed:
            return "Cannot prepare file to run";
        case Outcome::Invalid:
            return "Missing file name!";
        case Outcome::Installed:
        case Outcome::Missing:
        case Outcome::TooLong:
            return nullptr;
    }
    return nullptr;
}

const char* menuPopup(Outcome o) {
    switch (o) {
        case Outcome::InstallRefused:
        case Outcome::Busy:
            return "Machine busy";
        case Outcome::NoCard:
            return "microSD card not\ndetected";
        case Outcome::Missing:
            return "Cannot open\nSD file";
        case Outcome::TooLong:
            return "Path too long to run";
        case Outcome::StripRefused:
        case Outcome::StripFailed:
            return "Cannot prepare\nfile to run";
        case Outcome::Invalid:
            return "Previously run file not found";
        case Outcome::Installed:
            return nullptr;
    }
    return nullptr;
}

namespace detail {

bool isSd(const char* canonical) {
    return canonical != nullptr && strncmp(canonical, "/sd/", 4) == 0;
}

Outcome statOutcome(Stat s) {
    return s == Stat::NoCard ? Outcome::NoCard : Outcome::Missing;
}

Outcome begin(const char* request, const char* canonical, Work& w) {
    w.putBackFailed = false;
    if (request == nullptr || request[0] == '\0' || canonical == nullptr || canonical[0] == '\0') {
        return Outcome::Invalid;
    }
    const size_t n = strnlen(canonical, JobRec::kLaunchPathMax + 1);
    if (n > JobRec::kLaunchPathMax) {
        return Outcome::TooLong;  // ruling 6
    }
    // Ruling 16: the record shows the request without its mark. "/sd/✓" has no unmarked name;
    // it is copied as is (an SD start with marking on then refuses it as Invalid).
    if (!(basenameMarked(request) && unmarkedName(request, w.record, sizeof w.record)) &&
        !copyN(w.record, sizeof w.record, request, strnlen(request, sizeof w.record))) {
        return Outcome::TooLong;
    }
    copyN(w.spec.path, sizeof w.spec.path, canonical, n);  // memmove: canonical may be any buffer
    w.spec.removed   = MarkKind::None;
    w.spec.media_gen = JobRec::kNoMediaGen;
    w.spec.fs        = isSd(canonical) ? JobRec::LaunchFs::Sd : JobRec::LaunchFs::LocalFs;
    return Outcome::Installed;
}

namespace {

enum class PutBack : uint8_t { Renamed, CardChanged, Refused };

// The lock held: put the removed mark (w.spec.removed) back when the card is unchanged
// (MediaGuard's rule, inline because the start's own hold is reused). Never a clobber.
PutBack putBackLocked(const Ports& p, Work& w) {
    if (!markedName(w.spec.path, w.spec.removed, w.other, sizeof w.other)) {
        return PutBack::Refused;
    }
    if (p.blind(p.ctx) || p.gen(p.ctx) != w.spec.media_gen) {
        return PutBack::CardChanged;
    }
    if (!p.rename(p.ctx, w.spec.path, w.other)) {
        return PutBack::Refused;  // never a clobber: an existing marked sibling (ruling 2)
    }
    w.spec.removed = MarkKind::None;
    return PutBack::Renamed;
}

}  // namespace

Outcome sdUnderLock(const char* canonical, uint32_t expectGen, const Ports& p, Work& w, Locked& done, uint32_t& size) {
    done = Locked {};
    size = 0;
    if (!p.mount(p.ctx)) {
        return Outcome::NoCard;
    }
    if (p.blind(p.ctx)) {
        return Outcome::Busy;
    }
    const uint32_t g = p.gen(p.ctx);  // after the mount: the first mount is not a change (K3)
    if (expectGen != JobRec::kNoMediaGen && g != expectGen) {
        return Outcome::Busy;  // ruling 7
    }
    w.spec.media_gen = g;

    if (p.marking(p.ctx)) {
        const MarkKind request = basenameMark(canonical);
        bool           bareExists = false, doneExists = false, skippedExists = false;
        if (request != MarkKind::None) {
            // A marked request is strict: its own file, then the bare sibling into w.other.
            if (!unmarkedName(canonical, w.other, sizeof w.other)) {
                return Outcome::Invalid;
            }
            const bool requestExists = p.exists(p.ctx, canonical);
            bareExists               = p.exists(p.ctx, w.other);
            doneExists               = request == MarkKind::Done && requestExists;
            skippedExists            = request == MarkKind::Skipped && requestExists;
        } else {
            // Bare > ✓ > ✗: the bare file and its ✓ copy as before; the ✗ copy lazily (ruling 12),
            // its name built into the same w.other only once both are known absent.
            if (!markedName(canonical, MarkKind::Done, w.other, sizeof w.other)) {
                return Outcome::Invalid;  // an empty basename; cannot happen for a <= kLaunchPathMax path otherwise
            }
            bareExists = p.exists(p.ctx, canonical);
            doneExists = p.exists(p.ctx, w.other);
            if (!bareExists && !doneExists) {
                if (!markedName(canonical, MarkKind::Skipped, w.other, sizeof w.other)) {
                    return Outcome::Invalid;
                }
                skippedExists = p.exists(p.ctx, w.other);
            }
        }
        const Resolution r = decide(true, request, bareExists, doneExists, skippedExists);
        switch (r.action) {
            case Resolve::RefuseSibling:
                return Outcome::StripRefused;
            case Resolve::StripMarked: {
                // w.other holds the chosen copy for a bare request (the last name built is the one
                // found), the bare name for a marked one.
                const char* from = request != MarkKind::None ? canonical : w.other;
                const char* to   = request != MarkKind::None ? w.other : canonical;
                if (!p.rename(p.ctx, from, to)) {
                    return Outcome::StripFailed;
                }
                copyN(w.spec.path, sizeof w.spec.path, to, strlen(to));  // the bare name: never longer than canonical
                w.spec.removed = r.strip;
                done.stripped  = true;
                done.kind      = r.strip;
                break;
            }
            case Resolve::OpenAsIs:
                break;
        }
    }

    Outcome out = Outcome::Installed;
    const Stat s = p.stat(p.ctx, w.spec.path, &size);  // F4: a missing file is refused before admission
    if (s != Stat::Found) {
        out = statOutcome(s);
    } else if (p.gen(p.ctx) != w.spec.media_gen || p.blind(p.ctx)) {
        out              = Outcome::Busy;  // K3: a swap between the strip and the stat
        done.cardChanged = true;
    }
    if (out != Outcome::Installed && done.stripped) {
        switch (putBackLocked(p, w)) {
            case PutBack::Renamed:
                done.putBack = true;
                break;
            case PutBack::CardChanged:
                done.cardChanged = true;
                w.putBackFailed  = true;
                break;
            case PutBack::Refused:
                w.putBackFailed = true;
                break;
        }
    }
    return out;
}

void syncAfter(const Ports& p, Work& w, const Locked& done) {
    if (!done.stripped || done.cardChanged) {
        return;
    }
    // w.spec.path is the bare name; the marked one is rebuilt with the stripped kind (it fit before
    // the strip). done.kind, not w.spec.removed: an in-lock put-back cleared that.
    if (!markedName(w.spec.path, done.kind, w.other, sizeof w.other)) {
        return;
    }
    p.renamed(p.ctx, w.other, w.spec.path);
    if (done.putBack) {
        p.renamed(p.ctx, w.spec.path, w.other);
    }
}

}  // namespace detail

}  // namespace StartPrep
