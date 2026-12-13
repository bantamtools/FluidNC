// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "StartFw.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <sys/stat.h>

#include "CompletionMark.h"
#include "Driver/localfs.h"  // canonicalPath
#include "Logging.h"
#include "MediaGen.h"

namespace StartFw {

StartPrep::Work& scratch() {
    static StartPrep::Work w {};
    return w;
}

StartPrep::Work& loopWork() {
    static StartPrep::Work w {};
    return w;
}

namespace {

bool portMount(void* ctx) {
    PortCtx* c = static_cast<PortCtx*>(ctx);
    if (c == nullptr) {
        return false;  // no caller frame to hold the reference: never mount under the lock without one
    }
    if (c->sdRef) {
        return true;
    }
    // The throwing form inside a try: the pointer constructor is private, and the error_code&
    // overload is noexcept, so its bad_alloc (canonicalPath) would end in terminate. A failed
    // mount or bad_alloc leaves sdRef empty: no reference was taken.
    try {
        c->sdRef.emplace("/sd", "sd");
    } catch (...) {}
    return c->sdRef.has_value();
}

uint32_t portGen(void*) {
    return MediaGen::current();
}

bool portBlind(void*) {
    return MediaGen::blind();
}

bool portMarking(void*) {
    return CompletionMark::completion_marking_enabled();
}

bool portExists(void*, const char* canonical) {
    struct stat st;
    return canonical != nullptr && ::stat(canonical, &st) == 0;
}

bool portRename(void*, const char* from, const char* to) {
    return CompletionMark::rename_no_clobber(from, to);
}

StartPrep::Stat portStat(void*, const char* canonical, uint32_t* size) {
    struct stat st;
    if (canonical == nullptr) {
        return StartPrep::Stat::Missing;
    }
    if (::stat(canonical, &st) != 0) {
        return errno == ENOENT ? StartPrep::Stat::Missing : StartPrep::Stat::Error;
    }
    if (!S_ISREG(st.st_mode)) {
        return StartPrep::Stat::Missing;
    }
    if (size != nullptr) {
        *size = st.st_size < 0 ? 0 : (static_cast<uint64_t>(st.st_size) > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(st.st_size));
    }
    return StartPrep::Stat::Found;
}

void portRenamed(void*, const char* from, const char* to) {
    // After the lock. The arena update allocates; out of memory the menu is left as it was (the
    // next scan corrects it), and nothing escapes the port.
    try {
        CompletionMark::sync_menu_after_rename(from, to);
    } catch (...) {}
}

bool portRemove(void*, const char* canonical) {
    return CompletionMark::remove_no_sync(canonical);
}

void portRemoved(void*, const char* canonical) {
    // After the lock, as portRenamed: out of memory the menu is left as it was.
    try {
        CompletionMark::sync_menu_after_remove(canonical);
    } catch (...) {}
}

const StartPrep::Ports kPorts { nullptr,    portMount,   portGen,    portBlind,  portMarking, portExists,
                                portRename, portStat,    portRenamed, portRemove, portRemoved };

}  // namespace

const StartPrep::Ports& ports() {
    return kPorts;
}

Canon canonical(const char* fsName, const char* request, char* out, size_t cap) noexcept {
    if (out == nullptr || cap == 0) {
        return Canon::TooLong;
    }
    out[0] = '\0';
    if (request == nullptr || request[0] == '\0') {
        return Canon::Ok;  // StartPrep::begin refuses an empty request as Invalid
    }
    try {
        std::string slashed;
        if (request[0] != '/') {
            slashed = "/";
        }
        slashed += request;
        std::string full = canonicalPath(slashed.c_str(), fsName != nullptr ? fsName : "");
        if (full.size() + 1 > cap) {
            return Canon::TooLong;
        }
        std::memcpy(out, full.c_str(), full.size() + 1);
        if (StartPrep::detail::isSd(out)) {
            StartPrep::normaliseSeparators(out);  // FatFs reads a backslash as '/' (codex-verify #1)
        }
        return Canon::Ok;
    } catch (...) {  // std::bad_alloc: retryable, not a path too long
        out[0] = '\0';
        return Canon::NoMemory;
    }
}

namespace {

// The SD-relative form of a canonical SD path ("/sd/a.nc" -> "/a.nc"); any other path as is.
const char* sdRelative(const char* path) {
    if (path == nullptr) {
        return "";
    }
    return std::strncmp(path, "/sd/", 4) == 0 ? path + 3 : path;
}

// The SD-relative form of a launch path; a LocalFs path as is.
const char* sdRelative(const JobRec::LaunchSpec& spec) {
    return spec.fs == JobRec::LaunchFs::Sd ? sdRelative(spec.path) : spec.path;
}

}  // namespace

StartPrep::MarkStep mark(StartPrep::Work& w, MarkKind kind, StartPrep::Overwrite ow) noexcept {
    try {
        PortCtx          ctx;  // before the lock (taken inside applyMark): any SD reference outlives it
        StartPrep::Ports p = ports();
        p.ctx              = &ctx;
        return StartPrep::applyMark(w, kind, ow, MediaLock::mutex(), p);
    } catch (...) {
        return StartPrep::MarkStep::Refused;
    }
}

void logMarkStep(const JobRec::LaunchSpec& spec, const char* produced, StartPrep::MarkStep step) noexcept {
    const char* shown = sdRelative(spec);
    try {
        switch (step) {
            case StartPrep::MarkStep::CardChanged:
                log_warn("CompletionMark: could not mark " << shown << ": the card changed");
                break;
            case StartPrep::MarkStep::Refused:
                log_warn("CompletionMark: could not mark " << shown << ": the rename failed");
                break;
            case StartPrep::MarkStep::Exists:
                log_warn("CompletionMark: could not mark " << shown << ": " << sdRelative(produced) << " already exists");
                break;
            case StartPrep::MarkStep::OlderRemoved:
                log_warn("CompletionMark: could not mark " << shown << ": the older marked copy was removed but the rename failed");
                break;
            case StartPrep::MarkStep::Replaced:
                // The marked name the mark produced (and renamed over the older copy).
                log_info("CompletionMark: replaced the older " << sdRelative(produced));
                break;
            case StartPrep::MarkStep::Renamed:
            case StartPrep::MarkStep::NoName:
                break;
        }
    } catch (...) {}  // the log allocates; out of memory it must not escape
}

void logPutBackFailed(const JobRec::LaunchSpec& spec) noexcept {
    const char* shown = sdRelative(spec);
    try {
        log_warn("CompletionMark: could not restore the mark on " << shown);
    } catch (...) {}  // the log allocates; out of memory it must not escape
}

}  // namespace StartFw
