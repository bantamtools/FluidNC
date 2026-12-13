// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).

#include "UsbJobRules.h"

#include <cstdio>
#include <cstring>

namespace UsbJobRules {

namespace {

    int lowerHex(char c) {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        return -1;
    }

    constexpr size_t kBootHex = 16;
    constexpr size_t kUuidLen = 36;
    constexpr size_t kSeqMaxDigits = 10;  // UINT32_MAX

    bool uuidDash(size_t i) {
        return i == 8 || i == 13 || i == 18 || i == 23;
    }

}  // namespace

bool parseJobStart(const char* value, size_t len, JobStartArgs& out) {
    if (value == nullptr) {
        return false;
    }
    const char* const end = value + len;
    const char*       p   = value;

    // The baseline's boot: 16 lowercase hex, then '-'.
    if (len < kBootHex + 1) {
        return false;
    }
    uint64_t boot = 0;
    for (size_t i = 0; i < kBootHex; ++i) {
        const int v = lowerHex(p[i]);
        if (v < 0) {
            return false;
        }
        boot = boot << 4 | static_cast<uint64_t>(v);
    }
    if (p[kBootHex] != '-') {
        return false;
    }
    p += kBootHex + 1;

    // The baseline's seq: canonical decimal (0, or no leading zero), at most UINT32_MAX, then ','.
    const char* comma = static_cast<const char*>(std::memchr(p, ',', static_cast<size_t>(end - p)));
    if (comma == nullptr) {
        return false;
    }
    const size_t digits = static_cast<size_t>(comma - p);
    if (digits == 0 || digits > kSeqMaxDigits || (digits > 1 && p[0] == '0')) {
        return false;
    }
    uint64_t seq = 0;
    for (const char* d = p; d < comma; ++d) {
        if (*d < '0' || *d > '9') {
            return false;
        }
        seq = seq * 10 + static_cast<uint64_t>(*d - '0');
    }
    if (seq > UINT32_MAX) {
        return false;
    }
    p = comma + 1;

    // The id: 36 bytes of lowercase canonical 8-4-4-4-12 hex, not nil, then ','.
    if (static_cast<size_t>(end - p) < kUuidLen + 1 || p[kUuidLen] != ',') {
        return false;
    }
    bool nonZero = false;
    for (size_t i = 0; i < kUuidLen; ++i) {
        if (uuidDash(i)) {
            if (p[i] != '-') {
                return false;
            }
            continue;
        }
        const int v = lowerHex(p[i]);
        if (v < 0) {
            return false;
        }
        nonZero = nonZero || v != 0;
    }
    if (!nonZero) {
        return false;
    }

    // The path: everything after the second comma, commas included; never empty.
    const char* path = p + kUuidLen + 1;
    if (path == end) {
        return false;
    }
    out.boot_id = boot;
    out.seq     = static_cast<uint32_t>(seq);
    std::memcpy(out.client_job_id, p, kUuidLen);
    out.client_job_id[kUuidLen] = '\0';
    out.path                    = path;
    out.path_len                = static_cast<size_t>(end - path);
    return true;
}

void pathDigest(const char* path, size_t len, uint8_t out[8]) {
    Sha256Ctx ctx;
    sha256_init(ctx);
    sha256_update(ctx, reinterpret_cast<const uint8_t*>(path), len);
    uint8_t full[32];
    sha256_final(ctx, full);
    std::memcpy(out, full, 8);
}

Error rowError(JobRec::UsbRow r) {
    switch (r) {
        case JobRec::UsbRow::Malformed:
        case JobRec::UsbRow::BaselineAhead:
            return Error::InvalidValue;
        case JobRec::UsbRow::BootChanged:
            return Error::BootChanged;
        case JobRec::UsbRow::Replay:
        case JobRec::UsbRow::Claimed:
            return Error::Ok;
        case JobRec::UsbRow::IdConflict:
            return Error::JobIdConflict;
        case JobRec::UsbRow::HistoryUnavailable:
            return Error::HistoryUnavailable;
        case JobRec::UsbRow::Busy:
            return Error::IdleError;
    }
    return Error::IdleError;
}

const char* busyText(::State state) {
    if (state == ::State::Alarm || state == ::State::ConfigAlarm) {
        return "Alarm";
    }
    if (state != ::State::Idle) {
        return "Busy";
    }
    return nullptr;
}

ApiV2Rules::JobQuery statusQuery(const char* value, size_t len) {
    if (value == nullptr) {
        return ApiV2Rules::JobQuery::Current;
    }
    uint8_t u[16];
    return ApiV2Rules::wholeQueryArg(value, len) && ApiV2Rules::parseUuid(value, u) ? ApiV2Rules::JobQuery::ById
                                                                                    : ApiV2Rules::JobQuery::ByToken;
}

bool formatJobLine(char* out, size_t cap, int http, const char* body, size_t len) {
    if (cap == 0) {
        return false;
    }
    out[0] = '\0';
    char      head[24];
    const int n = std::snprintf(head, sizeof(head), "[JOB:%d ", http);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(head)) {
        return false;
    }
    const size_t h = static_cast<size_t>(n);
    if (len > cap || h + len + 2 > cap) {  // the head, the body, ']' and the NUL
        return false;
    }
    std::memcpy(out, head, h);
    std::memcpy(out + h, body, len);
    out[h + len]     = ']';
    out[h + len + 1] = '\0';
    return true;
}

bool formatInfoLine(char* out, size_t cap, const char* body, size_t len) {
    if (cap == 0) {
        return false;
    }
    out[0] = '\0';
    static const char head[] = "[INFO:";
    constexpr size_t  h      = sizeof(head) - 1;
    if (len > cap || h + len + 2 > cap) {  // the head, the body, ']' and the NUL
        return false;
    }
    std::memcpy(out, head, h);
    std::memcpy(out + h, body, len);
    out[h + len]     = ']';
    out[h + len + 1] = '\0';
    return true;
}

bool formatStartLine(char* out, size_t cap, const char* token) {
    if (cap == 0) {
        return false;
    }
    out[0] = '\0';
    static const char head[] = "[JOBSTART:";
    constexpr size_t  h      = sizeof(head) - 1;
    const size_t      len    = token == nullptr ? 0 : std::strlen(token);
    if (len == 0 || len > cap || h + len + 2 > cap) {  // the head, the token, ']' and the NUL
        return false;
    }
    std::memcpy(out, head, h);
    std::memcpy(out + h, token, len);
    out[h + len]     = ']';
    out[h + len + 1] = '\0';
    return true;
}

}  // namespace UsbJobRules
