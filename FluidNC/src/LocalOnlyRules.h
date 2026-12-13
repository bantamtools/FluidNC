// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

#include "FileStreamRules.h"  // isSdPath

#include <cstring>
#include <string>
#include <strings.h>  // strncasecmp

// Which channels may change local-only settings and run local-only commands.
// Pure and host-tested in tests/LocalOnlyRulesTest.cpp. A channel is local
// only if it is USB or UART (Channel::isLocal()).
namespace LocalOnlyRules {

// True when the request must be refused: a non-local channel that writes a
// local-only setting (hasValue) or runs a local-only command (isCommand,
// with or without a value). Reading a local-only setting stays allowed.
inline bool refuseWrite(bool channelIsLocal, bool wordIsLocalOnly, bool isCommand, bool hasValue) {
    return !channelIsLocal && wordIsLocalOnly && (isCommand || hasValue);
}

// True when the path has a ".." segment (bounded by the start, the end or '/').
// A canonical path keeps ".." as written, so "/localfs/../sd/x" reaches the
// card while looking like flash.
inline bool hasDotDotSegment(const char* path) {
    if (path == nullptr) {
        return false;
    }
    for (const char* p = path; (p = std::strstr(p, "..")) != nullptr; ++p) {
        bool startOk = (p == path) || p[-1] == '/';
        bool endOk   = p[2] == '\0' || p[2] == '/';
        if (startOk && endOk) {
            return true;
        }
    }
    return false;
}

// True when a non-local channel would read a card file (or a path that could
// be one). `canonical` is the path as canonicalPath() resolves it.
inline bool refuseCardRead(bool channelIsLocal, const char* canonical) {
    return !channelIsLocal && (FileStreamRules::isSdPath(canonical) || hasDotDotSegment(canonical));
}

// True when a non-local channel sets Config/Filename to a card path. The
// argument is canonicalPath(DECODED value, localfs): the string that is
// stored, not the raw request text (%2Fsd%2Fx must be seen as /sd/x).
inline bool refuseConfigFilename(bool channelIsLocal, const char* canonicalOfDecoded) {
    return refuseCardRead(channelIsLocal, canonicalOfDecoded);
}

// Collapses repeated '/' and drops "." segments, so "/sd/./localfs/x" and
// "/sd//localfs/x" compare as "/sd/localfs/x" (the same FAT directory). ".."
// is not resolved here; callers refuse it first.
inline std::string collapsePathSpelling(const char* path) {
    std::string out;
    if (path == nullptr) {
        return out;
    }
    const char* p = path;
    while (*p != '\0') {
        if (*p == '/') {
            ++p;
            continue;
        }
        const char* end = std::strchr(p, '/');
        size_t      len = end ? size_t(end - p) : std::strlen(p);
        if (!(len == 1 && p[0] == '.')) {
            out += '/';
            out.append(p, len);
        }
        p += len;
    }
    if (out.empty() && path[0] == '/') {
        out = "/";
    }
    return out;
}

// True when a non-local channel's rename would move a file between the card
// and flash, or put one where Restore reads from (/sd/localfs; FAT names
// ignore case, so the comparison does too). Spellings that reach the same
// directory ("." segments, doubled '/') are collapsed first.
inline bool refuseRename(bool channelIsLocal, const char* canonicalFrom, const char* canonicalTo) {
    if (channelIsLocal) {
        return false;
    }
    if (hasDotDotSegment(canonicalFrom) || hasDotDotSegment(canonicalTo)) {
        return true;
    }
    std::string from = collapsePathSpelling(canonicalFrom);
    std::string to   = collapsePathSpelling(canonicalTo);
    if (FileStreamRules::isSdPath(from.c_str()) != FileStreamRules::isSdPath(to.c_str())) {
        return true;
    }
    return strncasecmp(to.c_str(), "/sd/localfs", 11) == 0 && (to[11] == '\0' || to[11] == '/');
}

}  // namespace LocalOnlyRules
