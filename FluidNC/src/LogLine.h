// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The string work behind LogStream, made unable to throw (, R1d). Pure;
// host-tested in tests/LogLineTest.cpp with a string whose allocator fails on
// demand.
//
// LogStream built each line in a heap std::string grown one character at a
// time. Out of memory, the growth threw std::bad_alloc from inside a log
// call; nothing catches it on the main loop or the web task, so the board
// aborted (pass-B investigation, run 22 hwm0: the "Low memory" warning
// itself). Now:
//   - the string is created with new (std::nothrow); no string, no line;
//   - 80 bytes are reserved up front, so a typical line is one allocation;
//     a failed reserve is ignored (the string stays usable, just unreserved);
//   - a character that cannot be appended marks the line truncated, and no
//     later character is appended;
//   - finishing appends "..." to a truncated line and the closing ']' to a
//     "[MSG..." line when there is room, and never throws.
#include <cstddef>
#include <new>

namespace LogLine {

constexpr size_t kReserve = 80;

template <class Str>
Str* make() noexcept {
    Str* s = new (std::nothrow) Str();
    if (s == nullptr) {
        return nullptr;
    }
    try {
        s->reserve(kReserve);
    } catch (...) {}
    return s;
}

// False when the character was not appended (no string, already truncated,
// or out of memory now).
template <class Str>
bool put(Str* s, char c, bool& truncated) noexcept {
    if (s == nullptr || truncated) {
        return false;
    }
    try {
        s->push_back(c);
        return true;
    } catch (...) {
        truncated = true;
        return false;
    }
}

template <class Str>
void finish(Str* s, bool truncated) noexcept {
    if (s == nullptr) {
        return;
    }
    try {
        if (truncated) {
            s->append("...");
        }
        if (s->length() && (*s)[0] == '[') {
            s->push_back(']');
        }
    } catch (...) {}
}

}  // namespace LogLine
