// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The step of FileStream::setup between a successful open and the end of the
// constructor, host-tested in tests/FileOpenSizeTest.cpp. A constructor that
// throws after the open never runs its destructor, so a failed size query
// must close the handle here: otherwise each failure leaks the FILE* and one
// of the volume's max_files slots until the card is unmounted (T13 review).
#include <cstddef>
#include <system_error>

// Stores sizeOf(ec)'s result in out and returns true. When it sets ec,
// calls close(h), clears h, leaves out untouched and returns false.
template <class Handle, class SizeFn, class CloseFn>
bool sizeOpenedOrClose(Handle*& h, size_t& out, SizeFn&& sizeOf, CloseFn&& close) {
    std::error_code ec;
    size_t          n = sizeOf(ec);
    if (ec) {
        close(h);
        h = nullptr;
        return false;
    }
    out = n;
    return true;
}
