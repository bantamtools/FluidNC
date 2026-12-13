// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// What to do with upload state that no request handler will clean up (
// review, F4 and F5). Pure; host-tested in tests/UploadCleanupRulesTest.cpp.
//
// The core WebServer parses a whole request, body included, and runs its
// handler inside one handleClient() call (one task, nothing nested). So once
// that call has returned, no upload is in flight, and anything an upload left
// behind belongs to a request that ended without the usual cleanup:
//   - the core gave up on the request without sending UPLOAD_FILE_ABORTED and
//     without running the handler (the multipart parser's guard exits, a
//     client that went quiet, a part after the file part was malformed);
//   - an allocation failed and Web_Server::recoverFromOutOfMemory() dropped it.
// Left alone, a v2 upload's state (ApiV2 s_up.started) made the next valid
// POST /api/v2/files a "second file part" 400, an open upload file was
// overwritten (and leaked) by the next upload.
//
// An upload file left open is closed and removed at once, SD or LocalFS (spec
// 2.8): the upload holds the operation slot, so no job or motion can be running
// while it writes flash, and nothing is parked.
#include "../MediaGen.h"    // blind
#include "../MediaGuard.h"  // underSameCard: the one copy of the same-card rule

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace UploadCleanup {

enum class OpenFile : uint8_t {
    None,     // no upload file open
    StopNow,  // close and remove it now (Web_Server::uploadStop)
};

constexpr OpenFile openFileAction(bool fileOpen) {
    return fileOpen ? OpenFile::StopNow : OpenFile::None;
}

// Once a handleClient() call has returned.
//
// refusedWithReply: a v1 upload was refused as busy or for low
// memory (s_upload_busy, s_upload_low_memory). Its handler replies 409 or 503
// and clears both flags, so if one is still set here the handler never ran:
// the core failed a later part of the request (UPLOAD_FILE_ABORTED after END,
// "no request callback follows") or gave up on the client. Left set, the next
// POST to /files or /upload got that stale 409 or 503 ( R3
// review).
struct AfterRequest {
    bool     resetV2;   // ApiV2::abandonUpload(): a v2 upload that started and was never handled
    OpenFile file;      // an upload file still open
    bool     clearStatus;  // _upload_status = NONE: no handler is left to report it
    bool     clearRefusal;  // s_upload_busy = s_upload_low_memory = false
};

constexpr AfterRequest afterRequest(bool v2Started, bool fileOpen, bool refusedWithReply) {
    AfterRequest a { v2Started, openFileAction(fileOpen), false, refusedWithReply };
    a.clearStatus = a.resetV2 || a.file != OpenFile::None || a.clearRefusal;
    return a;
}

// ---------------------------------------------------------------- the upload's end (spec 2.8, K7)

// The open upload file, recorded at open so its end needs no allocation: the
// canonical path (e.g. "/sd/a.nc"), whether it is on the SD card, and the
// media generation (MediaGen::current()) it was opened under. RAM only.
constexpr size_t kPathMax = 255;
struct OpenRecord {
    char     path[kPathMax + 1];
    bool     active;
    bool     sd;
    uint32_t gen;
};

// At open: copy canonical, sd and gen. False, with the record inactive, when
// the path does not fit.
inline bool recordOpen(OpenRecord& r, const char* canonical, bool sd, uint32_t gen) noexcept {
    size_t n = canonical ? strnlen(canonical, kPathMax + 1) : kPathMax + 1;
    if (n > kPathMax) {
        r.active  = false;
        r.path[0] = '\0';
        return false;
    }
    memcpy(r.path, canonical, n);
    r.path[n] = '\0';
    r.sd      = sd;
    r.gen     = gen;
    r.active  = true;
    return true;
}

enum class CardStep : uint8_t { Ran, SkippedCardChanged, NothingOpen };

// The one guarded step of an upload's end: the cleanup removal, or the signed
// commit's renames. fn(const char*) -> bool.
//   !r.active: NothingOpen, without locking and without calling fn.
//   LocalFS:   fn(r.path), no lock.
//   SD:        MediaGuard::underSameCard: under `lock` (MediaLock::mutex()),
//              compare currentGen() with r.gen; a change or
//              MediaGen::blind() gives SkippedCardChanged without calling fn
//              (the same name may now be another card's file); otherwise
//              fn(r.path).
// Only the comparison and fn run under the lock: log, rehash and
// sd_files_removed after it returns. `ok` gets fn's result when fn ran. fn
// gets r.path itself, never a copy.
template <class Lock, class Gen, class Fn>
CardStep withCardUnchanged(const OpenRecord& r, Lock& lock, Gen&& currentGen, Fn&& fn, bool& ok) {
    if (!r.active) {
        return CardStep::NothingOpen;
    }
    if (!r.sd) {
        ok = fn(static_cast<const char*>(r.path));
        return CardStep::Ran;
    }
    const MediaGuard::Step s = MediaGuard::underSameCard(
        lock, r.gen, currentGen, [] { return MediaGen::blind(); }, [&] { ok = fn(static_cast<const char*>(r.path)); });
    return s == MediaGuard::Step::Ran ? CardStep::Ran : CardStep::SkippedCardChanged;
}

}  // namespace UploadCleanup
