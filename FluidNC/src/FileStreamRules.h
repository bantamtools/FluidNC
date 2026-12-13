// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// FileStream's stdio-level rules , pure and host-tested in
// tests/FileStreamRulesTest.cpp.
#include "FileReadResult.h"

#include <cstddef>
#include <cstring>

namespace FileStreamRules {

// The suffix of the v1 signed upload's scratch file
// (Pairing::UploadContract::partPath). It is reserved: no user write names a
// path ending in it (the v1 and v2 uploads, $CD=<file>, XModem receive), so
// the scratch file the firmware truncates and removes is never a user's file.
// Compared without case, as FAT compares names, and after dropping trailing
// dots and spaces, which FatFs drops too ("x.part." names "x.part").
constexpr char kScratchSuffix[] = ".part";

inline bool isReservedScratchName(const char* path) {
    if (path == nullptr) {
        return false;
    }
    size_t       n = std::strlen(path);
    const size_t k = sizeof(kScratchSuffix) - 1;
    while (n > 0 && (path[n - 1] == '.' || path[n - 1] == ' ')) {
        --n;
    }
    if (n < k) {
        return false;
    }
    for (size_t i = 0; i < k; ++i) {
        char c = path[n - k + i];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        if (c != kScratchSuffix[i]) {
            return false;
        }
    }
    return true;
}

// A canonical VFS path on the SD mount ("/sd" or "/sd/...").
inline bool isSdPath(const char* canonical) {
    return canonical != nullptr && std::strncmp(canonical, "/sd", 3) == 0 && (canonical[3] == '\0' || canonical[3] == '/');
}

// "/" or a VFS mount root such as "/sd" or "/localfs" (canonical form, an
// optional trailing '/'). A file created directly in one needs no mkdir -p:
// the root exists while the volume is mounted, and fopen fails anyway when it
// is not. Skipping it saves the heap that std::filesystem::create_directories
// takes for its work stack even when there is nothing to create; on the bench
// that allocation was where a v2 upload ran out of memory (, R3.1).
inline bool isVolumeRoot(const char* canonical) {
    if (canonical == nullptr || canonical[0] != '/') {
        return false;
    }
    const char* slash = std::strchr(canonical + 1, '/');
    return slash == nullptr || slash[1] == '\0';
}

// Any mode but a plain read. A null mode counts as a write, so an unknown
// mode is checked rather than waved through.
inline bool isWriteMode(const char* mode) {
    return mode == nullptr || fopen_mode_writable(mode);
}

// The write gate : only a stream opened writable reaches fwrite. An
// fwrite on a read-only stream sets stdio's sticky error flag.
inline bool writeAllowed(bool writable) {
    return writable;
}

// No stdio buffer (, R3.4) only for a writable stream whose opener asked
// for one: Web_Server's upload, which writes whole chunks. Every other writer
// keeps newlib's buffer; unbuffered, the $CD config dump would make one VFS
// call per token. A read-only stream always keeps its buffer.
inline bool unbufferedStdio(bool writable, bool askedUnbuffered) {
    return writable && askedUnbuffered;
}

enum class CloseAction { None, Close };

// An open stream is closed; a stream with no handle does nothing.
inline CloseAction closeAction(bool open) {
    return open ? CloseAction::Close : CloseAction::None;
}

// A bulk read. `failed` is sticky: it is set by a source that reports an
// error (src(err) sets err), so a caller that stops on 0 can tell a read
// error from the end of the file.
template <class BlockSource>
size_t guardedBlock(bool& failed, BlockSource&& src) {
    bool   err = false;
    size_t n   = src(err);
    if (err) {
        failed = true;
    }
    return n;
}

}  // namespace FileStreamRules
