// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
//
// The one mark kind (spec 9.2-9.3, plan ruling 2): a file's name carries at most one mark as its
// leading bytes, ✓ (U+2713, plotted) or ✗ (U+2717, skipped). The marks are exact byte sequences,
// never Unicode-equivalent glyphs. Header-only, no allocation; JobRec::RemovedMark aliases
// MarkKind, and every layer uses this header directly.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

enum class MarkKind : uint8_t { None = 0, Done = 1, Skipped = 2 };

inline constexpr char   kDoneMark[] = "\xE2\x9C\x93";  // ✓ U+2713
inline constexpr char   kSkipMark[] = "\xE2\x9C\x97";  // ✗ U+2717
inline constexpr size_t kMarkLen    = 3;

static_assert(sizeof(kDoneMark) == kMarkLen + 1 && sizeof(kSkipMark) == kMarkLen + 1, "a mark is three bytes");

// The mark's bytes: kDoneMark, kSkipMark; "" for None.
inline const char* markPrefix(MarkKind k) {
    switch (k) {
        case MarkKind::Done:
            return kDoneMark;
        case MarkKind::Skipped:
            return kSkipMark;
        case MarkKind::None:
            break;
    }
    return "";
}

// The mark `basename` begins with, by its exact leading bytes; None for null, empty or anything
// else.
inline MarkKind markOf(const char* basename) {
    if (basename == nullptr) {
        return MarkKind::None;
    }
    if (std::strncmp(basename, kDoneMark, kMarkLen) == 0) {
        return MarkKind::Done;
    }
    if (std::strncmp(basename, kSkipMark, kMarkLen) == 0) {
        return MarkKind::Skipped;
    }
    return MarkKind::None;
}
