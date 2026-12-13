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
// LocalFS is SoC flash: closing a LittleFS file writes it, and removing one
// writes it again. An out-of-memory unwind must not allocate, so recovery does
// not touch a LocalFS file: it parks it, still open, and the file is closed
// and removed later, once background writes are allowed (Idle, Alarm or
// ConfigAlarm, no job). An SD file is removed at once.
#include <cstdint>

namespace UploadCleanup {

enum class OpenFile : uint8_t {
    None,     // no upload file open
    StopNow,  // an SD file: close and remove it now (Web_Server::uploadStop)
    Park,     // a LocalFS file: keep it open, untouched, until background writes are allowed
};

constexpr OpenFile openFileAction(bool fileOpen, bool toLocalFs) {
    return !fileOpen ? OpenFile::None : toLocalFs ? OpenFile::Park : OpenFile::StopNow;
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

constexpr AfterRequest afterRequest(bool v2Started, bool fileOpen, bool toLocalFs, bool refusedWithReply) {
    AfterRequest a { v2Started, openFileAction(fileOpen, toLocalFs), false, refusedWithReply };
    a.clearStatus = a.resetV2 || a.file != OpenFile::None || a.clearRefusal;
    return a;
}

// One attempt to close and remove a parked LocalFS file. allowedNow is
// whether background writes are allowed now (no job running). remove()
// closes and removes the file; it may throw std::bad_alloc, in which case the
// file stays parked for the next attempt. True when nothing is parked
// afterwards.
template <class Remove>
bool removeParked(bool parked, bool allowedNow, Remove&& remove) {
    if (!parked) {
        return true;
    }
    if (!allowedNow) {
        return false;
    }
    remove();
    return true;
}

}  // namespace UploadCleanup
