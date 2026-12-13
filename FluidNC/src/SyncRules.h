// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// $Sync=<nonce> (design 2), a fence for any line channel: the nonce grammar and the [SYNC:<nonce>]
// line's bytes. Pure and host-tested in tests/SyncRulesTest.cpp; the firmware handler is
// sync_command in ProcessSettings.cpp.
#pragma once

#include <cstddef>
#include <cstring>

#include "Error.h"

namespace SyncRules {

constexpr size_t kNonceMax = 32;
constexpr size_t kLineCap  = 6 + kNonceMax + 1 + 1;  // "[SYNC:" + nonce + "]" + NUL = 40

// 1..32 bytes, each in [A-Za-z0-9_-]. value null -> false. `len` is strlen(value).
inline bool validNonce(const char* value, size_t len) {
    if (value == nullptr || len == 0 || len > kNonceMax) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const char c = value[i];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

// Ok with out = "[SYNC:<value>]" when validNonce; else InvalidValue with out[0] = '\0' (when
// cap > 0). Also InvalidValue for a null out or a cap too small for the line and its NUL.
// Never depends on verbose errors.
inline Error reply(const char* value, char* out, size_t cap) {
    if (out != nullptr && cap > 0) {
        out[0] = '\0';
    }
    const size_t len = value == nullptr ? 0 : std::strlen(value);
    if (!validNonce(value, len) || out == nullptr || cap < 6 + len + 1 + 1) {
        return Error::InvalidValue;
    }
    std::memcpy(out, "[SYNC:", 6);
    std::memcpy(out + 6, value, len);
    out[6 + len]     = ']';
    out[6 + len + 1] = '\0';
    return Error::Ok;
}

}  // namespace SyncRules
